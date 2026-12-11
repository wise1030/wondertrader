/*!
 * \file ChannelRecoveryController.h
 * \brief Channel/session recovery orchestration (§3.1 decomposition step 2,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * Extracted from HftOptionStrategy::setupAsyncCallbacks' cbs.on_channel
 * (increment 2a: the channel_ready/channel_lost recovery orchestration —
 * state transitions, exchange sweep, OQM counter restore, position-guard
 * reset).  All strategy-state operations are injected via Hooks so the
 * component is strategy-agnostic; the orchestration order and log lines are
 * verbatim the pre-extraction callback (behavior-preserving).
 */
#pragma once

#include "TradingState.h"

#include "WTSLogger.h"

#include <cstddef>
#include <functional>
#include <string>

namespace wt_option {

class ChannelRecoveryController {
public:
    /// Independent fix (2026-12-12 production observation): on a mid-session
    /// restart with restored checkpoint positions, the first underlying tick
    /// can arrive BEFORE the broker position burst finishes (SimNow midnight
    /// settlement lag: first tick at +2s, snapshots at +21..29s).  Sweeping
    /// unconfirmed trackers at that point wipes their checkpoint cost basis
    /// before the snapshot lands.  Wait until the snapshot burst has gone
    /// quiet for `quietSec` — bounded by `maxWaitSec` so a silent/flat broker
    /// can never block activation.  Nothing restored => nothing to sweep.
    static bool snapshotSweepReady(bool restoredPending, bool snapshotSeen,
                                   double nowSec, double sweepTimeSec,
                                   double lastPosCbSec, double quietSec,
                                   double maxWaitSec) {
        if (!restoredPending) return true;
        if (maxWaitSec > 0.0 && nowSec - sweepTimeSec >= maxWaitSec)
            return true;
        if (!snapshotSeen) return false;
        if (lastPosCbSec > 0.0 && nowSec - lastPosCbSec < quietSec)
            return false;
        return true;
    }

    /// Strategy-side dependencies of the recovery orchestration.  Every
    /// callback maps 1:1 to a pre-extraction operation; logging that does not
    /// touch strategy state stays in the component (verbatim log lines).
    struct Hooks {
        std::function<void(bool)> setChannelReady;        // _tstate.channelReady
        std::function<void(bool)> setUnderlyingReady;     // _tstate.underlyingReady
        std::function<void()> clearPositionBook;          // _positionBook.clearAll()
        std::function<TradingStateType()> currentState;   // _tstate.type
        std::function<void(TradingStateType, const std::string&)> setState;
        std::function<void()> sweepExchangeOrders;        // stra_cancel_all("") + WARN log
        std::function<void(bool)> setChannelDown;         // _channelDown fence
        std::function<void()> otgOnChannelReady;          // _otg->onChannelReady() (no-op if none)
        std::function<size_t()> resetPositionGuards;      // guard->reset() loop, returns count
        std::function<void()> clearForbiddenBackoff;      // _forbiddenBackoff.clear()
        std::function<void()> restoreOqmCounters;         // restoreCountersFrom block (own logging)
        // 2026-12-07 (session-stop display fix): true when the session
        // scheduler owns the stopped state (current wall-clock outside the
        // quotable zone, or an earlier reconcile already reconciled) —
        // channel_ready must land SessionStopped instead of Recovering so a
        // closed-session reconnect does not display "Recovering" for hours.
        std::function<bool()> sessionStopOwns;
        // channel_lost branch
        std::function<void()> otgDisableAll;              // _otg->suspendActive() (2026-12-10 P0: QuoteMode untouched)
        std::function<void()> ctgRefreshDrain;            // _ctg->refresh() + drainPendingQuotes()
    };

    /// channel_ready: enter Recovering (unless SessionStopped owns the state),
    /// sweep exchange survivors, lift the fail-safe fence, reset OQM counters
    /// and position guards, restore persisted OQM counters (once per process).
    void onChannelReady(const Hooks& H) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO, "channel_ready (worker)");
        // Restart/reconnect recovery: do not quote immediately.  Wait for
        // broker position snapshots and a fresh underlying tick, and sweep
        // any orders that survived the restart before enabling trading.
        H.setChannelReady(true);
        H.setUnderlyingReady(false);
        H.clearPositionBook();
        // P1 (2026-11-19): a mid-break startup reconciles to SessionStopped
        // BEFORE the trading channel finishes logging in. channel_ready must
        // NOT downgrade that back to Recovering — session scheduling owns the
        // state while stopped; session_resume hands it to Recovering.
        // 2026-12-07 (session-stop display fix): the same ownership applies
        // when a channel_lost Disabled precedes the stop — consult the
        // strategy's quotable-zone clock so a closed-session reconnect lands
        // SessionStopped (previously it parked in Recovering for the whole
        // break: 15:01-21:00 on 2026-12-07).
        if (H.sessionStopOwns && H.sessionStopOwns())
            H.setState(TradingStateType::SessionStopped, "channel_ready");
        else if (H.currentState() != TradingStateType::SessionStopped)
            H.setState(TradingStateType::Recovering, "channel_ready");
        H.sweepExchangeOrders();
        // D: recovery sweep issued — lift the fail-safe fence so quoting may
        // resume once the state machine returns to Normal.
        H.setChannelDown(false);
        H.otgOnChannelReady();
        const size_t guards = H.resetPositionGuards();
        H.clearForbiddenBackoff();   // recovery re-probes every code
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "channel_ready: OQM counters reset, {} position guards reset", guards);
        H.restoreOqmCounters();
    }

    /// channel_lost: disable trading, tear down quotes.
    void onChannelLost(const Hooks& H) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN, "channel_lost (worker)");
        H.setChannelReady(false);
        H.setUnderlyingReady(false);
        H.setState(TradingStateType::Disabled, "channel_lost");
        H.otgDisableAll();
        H.ctgRefreshDrain();
    }

    // ------------------------------------------------------------------
    // Session lifecycle orchestration (§3.1 step 2b).  The session begin/end
    // handlers touch ~25 subsystems; they are grouped into high-level hooks
    // (each maps to a pre-extraction operation block, verbatim).  The
    // component owns the orchestration order and the session log lines.
    // ------------------------------------------------------------------
    struct SessionHooks {
        // ---- begin ----
        std::function<void()> resetClock;                 // timeService.reset + underlyingReady=false
        std::function<void(uint32_t)> openOrderJournal;   // P0-3 journal open + reconcile + logs
        std::function<void()> enterSessionState;          // setState(channelReady?Recovering:Disabled, "session_begin")
        std::function<void(uint32_t)> gridSessionBegin;   // grid setCurrentDate + ExpiryLifecycle::onSessionBegin
        std::function<void()> otgSessionBegin;            // otg->onSessionBegin + guard reset + backoff clear
        std::function<void(uint32_t)> analysisLoadDay;    // analysisRecorder.loadDay + log
        std::function<void()> restoreOqmCounters;         // otg->restoreCountersFrom + log
        std::function<void()> resetPnlTrackers;           // B20b/P1-5 resetSession loops + pendingInit
        std::function<void()> archiveOrderAnomalies;      // orderRegistry anomaly log + resetCounters + purgeDone
        std::function<void(uint32_t)> setSessionDate;     // _curSessionDate = tdate
        std::function<void()> persistHotParamsForSession;
        std::function<void()> resetDutyWindow;            // duty resets + aepDropsSessionStart
        std::function<void()> resetMarketReadiness;       // expFitPublishT.clear + disarm + fitReady=false loop + log
        std::function<void()> resetRiskSignals;           // risk-signal latches reset
        std::function<void()> scannersStart;              // scanCoord.startAll
        std::function<void(uint32_t)> sessionBeginMisc;   // expSim/attrPub clear + valWriter.init + quoteStats + dailyOpen clear
        // ---- end ----
        std::function<void()> enterDisabledState;         // setState(Disabled, "session_end")
        std::function<void()> expiryLifecycleSessionEnd;  // position net + ExpiryLifecycle::onSessionEnd + alert
        std::function<void()> scannersStop;               // scanCoord.stopAll
        std::function<void(uint32_t)> runExpirationSim;   // expSim checkExpiration + printSummary
        std::function<void(uint32_t)> exportAttribution;  // exportFillAttribution
        std::function<void()> closeValueWriter;           // valWriter->close
        std::function<void()> quoteStatsSessionEnd;       // quoteStats.onSessionEnd
        std::function<void()> analysisFlush;              // analysisRecorder.flush
        std::function<void(uint32_t)> logQuoteDuty;       // QuoteDuty log + duty resets
        std::function<void(uint32_t)> dumpAepMetrics;     // AEP metrics log + CSV sidecar
        std::function<void(uint32_t)> dumpOqmCounters;    // otg->dumpCountersCsv
        std::function<void()> hedgeSessionEnd;            // 2026-12-09: netDelta/hedge-live closeout audit
        std::function<void()> forceCheckpoint;            // 2026-12-09: session-end PnL checkpoint (300s blind spot)
    };

    /// session_begin orchestration (verbatim order from the pre-extraction
    /// handler): clock rebase, journal reconcile, state entry, grid/OTG
    /// session-begin, guard/backoff reset, analysis reload, OQM counter
    /// restore, PnL reset, anomaly archive, hot-param normalize, duty reset,
    /// readiness clear, risk-signal reset, scanner start, misc init.
    void onSessionBegin(uint32_t tdate, const SessionHooks& H) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy session begin: {}", tdate);
        H.resetClock();
        H.openOrderJournal(tdate);
        H.enterSessionState();
        H.gridSessionBegin(tdate);
        H.otgSessionBegin();
        H.analysisLoadDay(tdate);
        // FIX (2026-12-09): restoreOqmCounters reads the CSV for the CURRENT
        // session date — before setSessionDate the date is still 0 on a cold
        // start, so this silently no-op'd (D1-class bug); move it below.
        // The channel_ready path keeps its own reset→restore pair.
        H.archiveOrderAnomalies();
        H.setSessionDate(tdate);
        H.restoreOqmCounters();
        H.resetPnlTrackers();
        H.persistHotParamsForSession();
        H.resetDutyWindow();
        H.resetMarketReadiness();
        H.resetRiskSignals();
        H.scannersStart();
        H.sessionBeginMisc(tdate);
    }

    /// session_end orchestration (verbatim order): state entry, expiry
    /// lifecycle hard stop, scanner stop, expiration sim, attribution export,
    /// value-writer close, quote-stats summary, analysis flush, QuoteDuty +
    /// AEP metrics, OQM counter dump.
    void onSessionEnd(uint32_t tdate, const SessionHooks& H) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy session end: {}", tdate);
        H.setSessionDate(tdate);
        H.enterDisabledState();
        H.expiryLifecycleSessionEnd();
        H.scannersStop();
        H.runExpirationSim(tdate);
        H.exportAttribution(tdate);
        H.closeValueWriter();
        H.quoteStatsSessionEnd();
        H.analysisFlush();
        H.logQuoteDuty(tdate);
        H.dumpAepMetrics(tdate);
        H.dumpOqmCounters(tdate);
        H.hedgeSessionEnd();
        H.forceCheckpoint();
    }
};

} // namespace wt_option
