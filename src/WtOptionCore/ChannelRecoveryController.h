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
        // channel_lost branch
        std::function<void()> otgDisableAll;              // _otg->disableAll()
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
        if (H.currentState() != TradingStateType::SessionStopped)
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
};

} // namespace wt_option
