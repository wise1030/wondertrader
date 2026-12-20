/*!
 * \file QuotePipelineHost.h
 * \brief Quote-pipeline batch orchestration (§3.1 decomposition step 5,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * The on_batch_complete pipeline is the strategy's core (~500 lines, ~40
 * operations).  It is decomposed INCREMENTALLY: self-contained sub-blocks are
 * extracted here one at a time (each behavior-preserving, ctest+golden
 * verified), rather than a wholesale high-risk rewrite of the quote path.
 *
 * Increment 5a: combo-order timeout/lifecycle management.
 */
#pragma once

#include "risk/AnalysisRecorder.h"
#include "pricing/IPricerCapabilities.h"
#include "risk/FillPriceChecker.h"
#include "pricing/IOptionPricer.h"
#include "trading/TradingState.h"
#include "Signals/RiskSignals.h"

#include "WTSLogger.h"
#include "trading/ComboOrders.h"
#include "pricing/IOptionPricer.h"
#include "data/OptionData.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include "data/OptionTradingData.h"
#include "AttributePublisher.h"
#include "vol/GarchLiteEstimator.h"
#include "pricing/OptionPricer2.h"
#include "core/OptionScanCoordinator.h"
#include "trading/OptionTradingGrid.h"
#include "trading/PositionBook.h"
#include "data/UnderlyingTradingData.h"

#include <unordered_set>

#include <memory>
#include <vector>

namespace wt_option {

class QuotePipelineHost {
public:
    /// Combo-order timeout sweep + lifecycle pruning (extracted verbatim from
    /// on_batch_complete).  Spread/Syn/Simul combos that time out are
    /// cancelled with an explicit reason; combos stay in the active list
    /// until every leg/top-up/unwind id reaches a terminal state.
    static void manageComboTimeouts(std::vector<ComboOrderPtr>& activeCombos) {
        if (activeCombos.empty()) return;
        std::vector<ComboOrderPtr> stillActive;
        for (auto& combo : activeCombos) {
            // Check timeout for spread combos
            auto spread = std::dynamic_pointer_cast<SpreadComboOrder>(combo);
            if (spread && spread->isActive() && spread->checkTimeout()) {
                spread->cancelReason = "own timeout (leg never traded — check entrust rejects / replay random-cancel)";
                spread->cancelAll();
            }
            auto syn = std::dynamic_pointer_cast<SynComboOrder>(combo);
            if (syn && syn->isActive() && syn->checkTimeout()) {
                syn->cancelReason = "own timeout";
                syn->cancelAll();
            }
            auto sim = std::dynamic_pointer_cast<SimulComboOrder>(combo);
            if (sim && sim->isActive() && sim->checkTimeout()) {
                sim->cancelReason = "own timeout";
                sim->cancelAll();
            }
            // 2026-12-13 S0-4 hardening: a failed combo whose flatten order
            // is resting unfilled gets a bounded cancel + re-price cycle.
            if (spread && !spread->isActive() && spread->hasOpenOrders())
                spread->checkUnwindTimeout();
            if (sim && !sim->isActive() && sim->hasOpenOrders())
                sim->checkUnwindTimeout();
            // Keep active combos AND recently failed/timed-out combos
            // until every leg/top-up/unwind id reaches terminal state.
            bool active = (spread && (spread->isActive() || spread->hasOpenOrders()))
                       || (syn && (syn->isActive() || syn->hasOpenOrders()))
                       || (sim && (sim->isActive() || sim->hasOpenOrders()));
            if (active) stillActive.push_back(combo);
        }
        activeCombos = std::move(stillActive);
    }

    // ------------------------------------------------------------------
    // Increment 5b: analysis sidecar recording (vol series + portfolio
    // greeks/pnl), extracted verbatim from on_batch_complete.
    // ------------------------------------------------------------------
    struct AnalysisCtx {
        bool enable = false;
        OptionGrid* grid = nullptr;
        IOptionPricer* pricer = nullptr;
        OptionRisk* risk = nullptr;
        AnalysisRecorder* recorder = nullptr;
        uint32_t curSessionDate = 0;
    };

    /// P1 batch-6.0: analysis sidecars (self-throttled to 1 row/min).
    static void recordAnalysis(double now, AnalysisCtx& c) {
        if (!c.enable || !c.grid || !c.recorder) return;
        for (const auto& kv : c.grid->expiries()) {
            const auto atmVol = c.pricer ? c.pricer->getATMVol(kv.first) : 0.0;
            if (atmVol > 0 && kv.second)
                c.recorder->recordVol(kv.first, atmVol,
                    kv.second->getForward(), kv.second->daysToExpiry(),
                    kv.second->bdaysToExpiry());
        }
        if (c.risk) {
            if (auto pg = c.risk->getPositionGreeks()) {
                double atmFront = 0;
                for (const auto& kv : c.grid->expiries()) {
                    if (!c.pricer) break;
                    const auto atmVol = c.pricer->getATMVol(kv.first);
                    if (atmVol > 0) { atmFront = atmVol; break; }
                }
                // PnL mirrors the compute loop / buildUiSnapshot sum
                double pnl = 0;
                for (const auto& od : c.grid->getAllOptions()) {
                    if (!od) continue;
                    auto otd = od->getTradingData();
                    if (!otd) continue;
                    auto pt = otd->getPnlTracker();
                    if (pt) pnl += pt->getCurPnl();
                }
                const double spot = c.grid->getUnderlyingPrice();
                c.recorder->recordPf(pg->delta(), pg->gamma(),
                    pg->vega(), pg->theta(), pnl, spot, atmFront);
            }
        }
        c.recorder->maybeFlush(now, c.curSessionDate);
    }

    // ------------------------------------------------------------------
    // Increment 5c: quote-stream capture (option books + futures books),
    // extracted verbatim from on_batch_complete.
    // ------------------------------------------------------------------
    struct QstreamCtx {
        OptionGrid* grid = nullptr;
        OptionTradingGrid* otg = nullptr;
        QstreamRecorder* recorder = nullptr;
        uint32_t curSessionDate = 0;
    };

    /// P1 batch-6.5: quote stream capture (default off; own cadence).  Records
    /// EVERY book-carrying tick seen this batch: option books (for the chain)
    /// and futures books (hedge + per-expiry underlyings).
    static void recordQstream(double now, QstreamCtx& c) {
        if (!c.recorder || !c.recorder->enabled() || !c.grid) return;
        for (const auto& od : c.grid->getAllOptions()) {
            if (!od) continue;
            const auto& m = od->getMarket();
            const double iv = od->getImpliedVol();
            c.recorder->record(od->getCode(), m.bid, m.ask, m.last,
                               iv > 0 ? iv : 0.0);
        }
        if (c.otg) {
            for (const auto& pair : c.otg->getAllUnderlyingTradingData()) {
                const auto& utd = pair.second;
                if (!utd) continue;
                const double b = utd->getBid(), a = utd->getAsk();
                if (b > 0 && a > 0)
                    c.recorder->record(pair.first, b, a, utd->getMid(), 0.0);
            }
        }
        c.recorder->maybeFlush(now, c.curSessionDate);
    }

    // ------------------------------------------------------------------
    // Increment 5d: fused PnL/marking pass (underlying + option loops),
    // extracted verbatim from on_batch_complete.  Returns the portfolio PnL.
    // ------------------------------------------------------------------
    struct PnlMarkCtx {
        OptionGrid* grid = nullptr;
        OptionTradingGrid* otg = nullptr;
        PositionBook* positionBook = nullptr;
        std::unordered_set<std::string>* dirtyOptions = nullptr;  // read + cleared
        // D2 (2026-12-07): stray-quote mark guard for the futures legs.  A
        // carried position on an illiquid contract gets marked at whatever
        // the book shows; on SimNow cu2612 quoted 100,075 vs an option-
        // implied fwd of ~91k and a -19 short booked a -264k phantom loss
        // straight into the PnlLimit panic gate.  When the futures mid
        // deviates from the contract's own (option-implied) forward by more
        // than maxDev the update is SKIPPED (last sane mark kept) and a
        // rate-limited WARN is emitted.  fwd<=0 falls back to the tracker's
        // seeded basis (preSettle/checkpoint); with NO reference at all the
        // mark is fail-closed (skipped) — unmarkable beats unguarded.
        bool markGuardEnable = false;
        double markGuardMaxDev = 0.02;
        uint32_t* markGuardSkips = nullptr;      // cumulative skip counter
        double* markGuardWarnSec = nullptr;      // last WARN time (60s limit)
        double nowSec = 0;
        OptionScanCoordinator* scanCoord = nullptr;
        AttributePublisher* attrPub = nullptr;
        bool collectAttrs = false;
        // 2026-12-17 P0: fallback PnL for timed-out seed contracts whose
        // tracker is not restored yet (broker-checked checkpoint realized).
        std::function<double()> extraPnl;
    };

    /// P5 fused pass: mark PnL trackers (position-aware, not just active) and
    /// accumulate the portfolio PnL; dirty-gated scanner dispatch + attribute
    /// collection ride the same single pass.  Returns the portfolio PnL.
    static double markAndComputePnl(PnlMarkCtx& c) {
        double portfolioPnl = 0;

        // Single pass over underlyings: PnlTracker update + portfolio PnL
        if (c.otg) {
            for (const auto& pair : c.otg->getAllUnderlyingTradingData()) {
                auto utd = pair.second;
                if (!utd) continue;
                // ⑤ (live-pressure-test): mark whenever the hedge leg holds a
                // position — the isActive() gate froze carried futures PnL.
                if ((utd->isActive() || c.positionBook->net(pair.first) != 0) &&
                    utd->getBid() > 0 && utd->getAsk() > 0) {
                    bool skipMark = false;
                    if (c.markGuardEnable) {
                        const double mid = (utd->getBid() + utd->getAsk()) * 0.5;
                        // Reference: option-implied fwd; when fwd is not yet
                        // computed (restart warm-up) fall back to the tracker's
                        // seeded basis (preSettle/checkpoint) so the guard is
                        // never blind — a fwd=0 window used to mark cu2612 at
                        // the stray SimNow price unguarded (-356K reading at
                        // the 14:00 restart).  No reference at all → fail
                        // closed (skip): unmarkable is safer than unguarded.
                        double ref = utd->getFwd();
                        const char* refSrc = "fwd";
                        if (ref <= 0) {
                            ref = utd->getPnlTracker()->getLastFillPrice();
                            refSrc = "basis";
                        }
                        const bool noRef = ref <= 0;
                        const double dev = (noRef || mid <= 0)
                            ? 0.0 : std::fabs(mid - ref) / ref;
                        if (mid > 0 && (noRef || dev > c.markGuardMaxDev)) {
                            skipMark = true;
                            if (c.markGuardSkips) ++(*c.markGuardSkips);
                            if (c.markGuardWarnSec &&
                                c.nowSec - *c.markGuardWarnSec >= 60.0) {
                                *c.markGuardWarnSec = c.nowSec;
                                if (noRef)
                                    WTSLogger::log_by_cat("om_risk", LL_WARN,
                                        "PnL mark guard: {} mid {:.1f} has NO reference (fwd=0, basis=0) — mark frozen fail-closed",
                                        pair.first, mid);
                                else
                                    WTSLogger::log_by_cat("om_risk", LL_WARN,
                                        "PnL mark guard: {} mid {:.1f} deviates {:.1f}% from {} {:.1f} — mark frozen (last sane kept, {} skips)",
                                        pair.first, mid, dev * 100.0, refSrc,
                                        ref, c.markGuardSkips ? *c.markGuardSkips : 0);
                            }
                        }
                    }
                    if (!skipMark)
                        utd->getPnlTracker()->onPriceUpdate(utd->getBid(), utd->getAsk());
                }
                portfolioPnl += utd->getPnlTracker()->getCurPnl();
            }
        }

        // Option loop: full portfolio PnL still needs every tracker's last
        // value, but expensive mark/scanner/attribute work is dirty-gated.
        const auto& allOpts = c.grid->getAllOptions();
        for (const auto& od : allOpts) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (!otd) continue;
            const bool dirty = c.dirtyOptions->count(od->getCode()) > 0;

            // 2026-11-27 (pnl fix): mark whenever the contract holds a
            // position; keep the dirty optimization for flat quoting contracts.
            if ((dirty || otd->getPosition() != 0) && od->getBid() > 0 && od->getAsk() > 0)
                otd->getPnlTracker()->onPriceUpdate(od->getBid(), od->getAsk());
            portfolioPnl += otd->getPnlTracker()->getCurPnl();

            if (dirty && od->isActive() && c.scanCoord)
                c.scanCoord->dispatchOption(od.get());
            if (c.collectAttrs && c.attrPub)
                c.attrPub->collectOption(od->getCode(), otd.get(), od.get());
        }
        c.dirtyOptions->clear();
        if (c.extraPnl) portfolioPnl += c.extraPnl();
        return portfolioPnl;
    }

    // ------------------------------------------------------------------
    // Increment 5e: post-PnL risk telemetry — PnL-chain divergence diagnostic
    // + PnlLimitSignal feed, extracted verbatim from on_batch_complete.
    // ------------------------------------------------------------------
    struct RiskTelemetryCtx {
        OptionGrid* grid = nullptr;
        OptionTradingGrid* otg = nullptr;
        double maxLossPerDay = 0;
        double* pnlDiagLastSec = nullptr;   // read + write (60s rate limit)
    };

    /// ⑤ diag (live-pressure-test): PnL chain reconciliation, 60s rate
    /// limited.  Surfaces stale-mark divergence components so the source is
    /// visible without a UI.
    static void pnlChainDiag(double now, double portfolioPnl, RiskTelemetryCtx& c) {
        if (!c.otg || !c.pnlDiagLastSec) return;
        if (!(now - *c.pnlDiagLastSec >= 60.0
              && std::fabs(portfolioPnl) > c.maxLossPerDay * 0.8)) return;
        *c.pnlDiagLastSec = now;
        size_t staleUtd = 0, staleOpt = 0;
        for (const auto& kv : c.otg->getAllUnderlyingTradingData()) {
            if (!kv.second) continue;
            if (kv.second->getPnlTracker()->getPosition() != 0 &&
                !(kv.second->getBid() > 0 && kv.second->getAsk() > 0))
                ++staleUtd;
        }
        for (const auto& od2 : c.grid->getAllOptions()) {
            if (!od2 || !od2->getTradingData()) continue;
            const auto& pt = od2->getTradingData()->getPnlTracker();
            if (pt && pt->getPosition() != 0 &&
                !(od2->getBid() > 0 && od2->getAsk() > 0))
                ++staleOpt;
        }
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "PnL chain diag: portfolioPnl={:.0f} (PnlLimit gate {:.0f}) staleUnderlyingPos={} staleOptionPos={}",
            portfolioPnl, c.maxLossPerDay, staleUtd, staleOpt);
    }

    /// Feed PnlLimitSignal with portfolio PnL. L3 (live-pressure-test-review
    /// 12-01): evaluated every gated batch (not only inside the debounced
    /// computeValues); onBatchEnd is an idempotent Panic latch.
    static void feedPnlLimitSignal(IStrategyPricer* pricer, double portfolioPnl) {
        if (!pricer) return;
        for (auto& sig : pricer->getRiskSignals()) {
            auto pnlSig = std::dynamic_pointer_cast<PnlLimitSignal>(sig);
            if (pnlSig) {
                pnlSig->setPortfolioPnl(portfolioPnl);
                if (pnlSig->isEnabled())
                    pnlSig->onBatchEnd();
            }
        }
    }

    // ------------------------------------------------------------------
    // Increment 5f: panic propagation (v4.1), extracted verbatim from
    // on_batch_complete.  Panic is for MARKET shocks (toxicity/PnL signals,
    // fill-price deviation), level-triggered and auto-recovering; position
    // risk NEVER panics.
    // ------------------------------------------------------------------
    struct PanicCtx {
        bool traderCtxValid = false;          // _traderCtx != nullptr
        bool panicCheckerEnable = false;
        FillPriceChecker* fillPriceChecker = nullptr;
        IOptionPricer* pricer = nullptr;
        std::function<TradingStateType()> currentState;
        std::function<bool()> traderPanicked;   // read pre+post setState
        std::function<void(TradingStateType, const std::string&)> setState;
        std::function<void()> scannersStop;
        std::function<void()> scannersStart;
        std::function<void(uint8_t, const std::string&)> uiAlert;
    };

    // ------------------------------------------------------------------
    // Increment 5k: GARCH-lite second ATM-vol anchor refresh, extracted
    // verbatim from on_batch_complete (v3-GARCH-lite, borrow plan §1).
    // ------------------------------------------------------------------
    struct GarchCtx {
        OptionPricer2* blackPricer = nullptr;   // OptionPricer2::setGarchBlend
        GarchLiteEstimator* estimator = nullptr;
        double garchWeight = 0;      // 0 = keep the fitted atmVol
        double underlyingPrice = 0;
    };

    /// Refresh the second ATM-vol anchor (O(1) per batch, worker-owned
    /// estimator); garch_weight=0 keeps the fitted atmVol.
    static void runGarchBlend(double nowSec, GarchCtx& c) {
        if (c.blackPricer && c.estimator)
            c.blackPricer->setGarchBlend(c.garchWeight,
                c.estimator->update(nowSec, c.underlyingPrice));
    }

    // ------------------------------------------------------------------
    // Increment 5l: misc pipeline tasks — attribute publish, prediction
    // evaluator, value writer, trigger engine, CTG drain.  Thin extractions
    // (each 1-5 lines) completing the on_batch_complete decomposition; the
    // subsystem calls are injected so the host stays type-light.
    // ------------------------------------------------------------------
    // T8.1 (remediation): the six pass-through lambda wrappers
    // (publishAttributes/runPredEvaluatorReport/resolvePredScannerMid/
    // runValueWriter/runTriggerEngine/drainCtgQuotes — each was just
    // `if (f) f()`) were DELETED; the strategy invokes its lambdas directly.
    // Semantics-carrying members below (freshness gate, position sync, risk
    // checks, markAndComputePnl, combo timeouts, analysis/qstream recorders)
    // are retained unchanged.

    // ------------------------------------------------------------------
    // Increment 5j: periodic risk checks orchestration, extracted verbatim
    // from on_batch_complete.  The risk checks run UNGATED (a breach must be
    // caught exactly when the channel/session is down); the hedge ORDER path
    // is gated on the trading state (the P0 2026-11-24 fix).
    // ------------------------------------------------------------------
    struct RiskCheckCtx {
        std::function<void()> markCarriedPositions;
        std::function<void()> checkRiskLimitsEx;
        std::function<void(double)> checkMarginLimits;
        std::function<void(double)> checkDeltaHedge;
        bool hedgeGateOpen = false;   // channelReady && !channelDown && enabled && !sessionStopped
    };

    static void runRiskChecks(double nowUngated, RiskCheckCtx& c) {
        // 12-03 (live-pressure-test): mark carried positions BEFORE the risk
        // checks read getCurPnl() — an approximate mark on the last quote is
        // strictly better than 0 for risk visibility.
        c.markCarriedPositions();
        c.checkRiskLimitsEx();
        c.checkMarginLimits(nowUngated);
        // P0 fix (2026-11-24): the hedge ORDER path runs only while the state
        // machine says trading is on; the risk checks stay ungated on purpose.
        if (c.hedgeGateOpen)
            c.checkDeltaHedge(nowUngated);
    }

    // ------------------------------------------------------------------
    // Increment 5i: broker-position sync to OptionData/OQM, extracted
    // verbatim from on_batch_complete.  Position truth is not market-state
    // dependent — runs unconditionally (the P1 UI-pos fix).
    // ------------------------------------------------------------------
    struct PositionSyncCtx {
        bool traderCtxValid = false;
        PositionBook* positionBook = nullptr;
        OptionGrid* grid = nullptr;
        OptionTradingGrid* otg = nullptr;
        OptionRisk* risk = nullptr;   // 2026-12-17: sync OptionRiskData positions too
    };

    /// Sync broker-restored positions to OptionData and the option/future
    /// OQMs unconditionally (the P1 UI-pos fix: gating this left the UI
    /// showing pos=0 for real holdings while trading was off).
    static void syncPositions(PositionSyncCtx& c) {
        if (!c.traderCtxValid || !c.positionBook || !c.grid) return;
        for (const auto& [code, instrumentPos] : c.positionBook->view()) {
            const double pos = instrumentPos.net();
            auto od = c.grid->get(code);
            if (od) {
                od->setPosition(pos);
                // Sync option OQM position from broker position.
                if (c.otg) {
                    auto otd = c.otg->getTradingData(code);
                    if (otd && otd->getQuoteManager())
                        otd->getQuoteManager()->setPosition(static_cast<int32_t>(pos));
                    // 2026-12-17 P0: keep OptionRiskData position in lockstep
                    // with the authoritative position book.  Previously only
                    // on_position() set it (and only if RiskData already
                    // existed); lazy OTD/RiskData creation after the first
                    // broker snapshot left Greeks at 0 until the next 30s
                    // snapshot (observed 12-17 10:44 restart and 00:58:04).
                    if (otd) {
                        auto rd = otd->getOptionRiskData();
                        if (!rd && c.risk) rd = c.risk->get(code);
                        if (rd) {
                            const int32_t ipos = static_cast<int32_t>(pos);
                            if (rd->getPosition() != ipos)
                                rd->setPosition(ipos);
                        }
                    }
                }
            } else if (c.otg) {
                // Broker snapshots may describe hedge/future instruments that
                // are not OptionData entries; keep their OQM position live too.
                auto utd = c.otg->getUnderlyingTradingData(code);
                if (utd && utd->getQuoteManager())
                    utd->getQuoteManager()->setPosition(static_cast<int32_t>(pos));
                if (utd && c.risk)
                    c.risk->setHedgePosition(code, static_cast<int32_t>(pos));
            }
        }
    }

    // ------------------------------------------------------------------
    // Increment 5h: market freshness gate, extracted verbatim from
    // on_batch_complete.  Stale quotes are pulled once and no new quote is
    // generated until the underlying and option feeds are both fresh.
    // ------------------------------------------------------------------
    struct FreshnessCtx {
        bool traderEnabled = false;
        bool* marketStaleActive = nullptr;   // read + write
        double marketStaleTimeoutMs = 0;
        std::function<bool(uint64_t)> isMarketFresh;
        std::function<std::string()> describeStale;   // per-leg age diagnostics on stale entry
        std::function<void()> ctgRefreshDrain;   // refresh (stages CANCEL) + drain
        std::function<void()> markNeedsRefresh;  // _needsRefresh=_underlyingChanged=true
    };

    /// Returns marketFresh (consumed by the gated quote section below).
    static bool applyMarketFreshnessGate(uint64_t nowMs, FreshnessCtx& c) {
        const bool marketFresh = c.isMarketFresh(nowMs);
        if (!marketFresh && c.traderEnabled && !*c.marketStaleActive) {
            *c.marketStaleActive = true;
            const std::string detail = c.describeStale ? c.describeStale() : "";
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                // 2026-12-10: wording fixed — the old "cancelling desired
                // quotes and suspending refresh" was misleading: this drain
                // ran a PLAIN refresh (desired still filled from stale
                // ourMarket → it staged nothing unless prices differed).
                // The actual cancel mechanism is now CTG purge mode (desired
                // cleared -> UT_CANCEL only) entered via ctgRefreshDrain.
                "Market data stale (>{} ms){}{}{}; entering CTG purge mode (cancel-only maintenance, quote generation suspended)",
                c.marketStaleTimeoutMs,
                detail.empty() ? "" : " [", detail, detail.empty() ? "" : "]");
            c.ctgRefreshDrain();
        } else if (marketFresh && *c.marketStaleActive) {
            *c.marketStaleActive = false;
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Market data fresh again; resuming quote refresh");
            c.markNeedsRefresh();
        }
        return marketFresh;
    }

    // ------------------------------------------------------------------
    // Increment 5g: underlying-driven compute scheduling (quantbox design),
    // extracted verbatim from on_batch_complete.
    // ------------------------------------------------------------------
    struct ComputeCtx {
        bool* underlyingChanged = nullptr;   // read + write
        bool* needsRefresh = nullptr;        // read + write
        double* lastComputeTime = nullptr;   // read + write
        double minComputeInterval = 0;
        std::function<void()> submitAsyncStress;
        std::function<void()> setMarketTime;
        std::function<void()> pushIntensityMultipliers;
        std::function<void()> computeValues;
    };

    /// Reprice only when the underlying book changed AND the debounce elapsed
    /// (or a trade/position/order event marked needsRefresh).  Returns true
    /// when a compute pass ran.  drainPendingQuotes runs every batch regardless.
    static bool runComputeValues(double now, ComputeCtx& c) {
        bool shouldCompute = *c.underlyingChanged
            && (now - *c.lastComputeTime) >= c.minComputeInterval;
        if (*c.needsRefresh && !shouldCompute
            && (now - *c.lastComputeTime) >= c.minComputeInterval)
            shouldCompute = true;
        if (!shouldCompute) return false;
        *c.lastComputeTime = now;
        *c.underlyingChanged = false;
        *c.needsRefresh = false;
        // B13: worker only captures a small value snapshot; scenario
        // evaluation runs on the independent AsyncStress thread.
        c.submitAsyncStress();
        c.setMarketTime();
        c.pushIntensityMultipliers();
        c.computeValues();
        return true;
    }

    /// v4.1 panic propagation — UNGATED.  Trigger sources: pricerPanic
    /// (toxicity/PnL signals) and checkerPanic (fill-price deviation).  The
    /// reducing-channel failure is NOT a panic source (account/ops state).
    static void propagatePanic(PanicCtx& c) {
        const bool checkerPanic = c.panicCheckerEnable && c.fillPriceChecker
            && c.fillPriceChecker->isPanicked();
        const bool pricerPanic = c.pricer ? c.pricer->isPanicked() : false;
        const bool wantPanic = pricerPanic || checkerPanic;
        if (!c.traderCtxValid) return;
        const bool wasPanicked = c.traderPanicked();
        if (wantPanic && c.currentState() != TradingStateType::Disabled) {
            c.setState(TradingStateType::Panic,
                       checkerPanic ? "fill_price_deviation" : "risk_signal");
            // v4 P1d: scanners fall silent for the blackout.
            c.scannersStop();
        } else if (!wantPanic && c.currentState() == TradingStateType::Panic
                   && !pricerPanic && !checkerPanic) {
            c.setState(TradingStateType::Normal, "blackout_expired");
            c.scannersStart();
        }
        if (c.traderPanicked() && !wasPanicked) {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "Auto-panic triggered by market risk signal{}",
                checkerPanic ? " (fill price deviation)" : "");
            c.uiAlert(2, "PANIC: quoting suspended — market risk signal"
                " (blackout, auto-recovery)");
        } else if (!c.traderPanicked() && wasPanicked) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Panic blackout expired, resuming");
            c.uiAlert(1, "Panic cleared — quoting resumed");
        }
    }
};

} // namespace wt_option
