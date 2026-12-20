/*!
 * \file HedgeController.h
 * \brief Delta-hedge orchestration (§3.1 decomposition step 3,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * Extracted from HftOptionStrategy (checkDeltaHedge / resolveDeltaPerLot /
 * disarmCloseFlatten / computeCloseSectionEnds).  The controller orchestrates
 * the OptionHedgeCoordinator (injected) and the v3 risk-tier / close-flatten
 * pricing; all strategy-state and market/risk data are injected via Ctx so
 * the component is strategy-agnostic.  Logic is verbatim the pre-extraction
 * functions (behavior-preserving).
 *
 * The reducing-channel failure gate (reducingChannelFailed/noteReducing*) is
 * a RISK gate, not hedge execution — it stays with the strategy (IRiskSource
 * domain), not this controller.
 */
#pragma once

#include "DeltaHedgeExecutor.h"
#include "OptionHedgeCoordinator.h"

#include "WTSLogger.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wt_option {

class HedgeController {
public:
    struct UnderlyingData {
        double bid = 0, ask = 0, mid = 0, tick = 0, contractSize = 0;
    };

    /// Everything the hedge orchestration needs from the strategy.  Config and
    /// mutable state are passed by value where the component only reads them;
    /// writebacks (resolved deltaPerLot, close-flatten arm/disarm, computed
    /// close-section ends) go through the setter callbacks.
    struct Ctx {
        // ---- config / state (read) ----
        bool deltaHedgeEnable = false;
        DeltaHedgeExecutor::Config hedgeCfg;
        std::string primaryHedgeCode;
        std::vector<OptionHedgeCoordinator::Leg> hedgeLegs;
        std::string sharedHedgeCode;
        double hedgeBailPgn = 0.0;
        double hedgeBailThreshold = 0.0;
        bool closeFlattenActive = false;
        double flattenAggrTicks = 2.0;
        // ---- data callbacks ----
        std::function<double()> portfolioDelta;            // _risk->getPortfolioDelta()
        std::function<double(uint32_t)> expiryNetDelta;    // totalDelta(exp) - targDelta(exp)
        std::function<double()> portfolioTargDelta;        // Σ hotTargDelta over enabled expiries
        std::function<double()> riskTolDelta;              // _compositePricer->riskTolDelta()
        std::function<UnderlyingData(const std::string&)> underlying;   // bid/ask/mid/tick/contractSize
        std::function<double(const std::string&)> comminfoVolScale;     // ctx comminfo volScale (0=unknown)
        OptionHedgeCoordinator* coord = nullptr;           // the coordinator to orchestrate
        // ---- writebacks ----
        std::function<void(double)> setDeltaPerLot;        // persist resolved deltaPerLot
        std::function<void(bool)> setCloseFlattenActive;
        std::function<void(const std::set<uint32_t>&)> setCloseSectionEnds;
        std::function<bool(uint32_t)> executeCancel;       // cancel one inflight hedge order
        std::function<bool()> lotWarned;                   // one-time resolve-fail latch
        std::function<void()> markLotWarned;
    };

    /// Resolve delta-per-lot for the primary hedge code (contract size from
    /// OTG, else commodity volScale).  0 = unresolvable (hedge disabled);
    /// the one-time error is logged via the lotWarned latch.
    double resolveDeltaPerLot(Ctx& c) {
        if (!c.primaryHedgeCode.empty()) {
            const UnderlyingData ud = c.underlying ? c.underlying(c.primaryHedgeCode) : UnderlyingData{};
            if (ud.contractSize > 0) return ud.contractSize;
        }
        if (!c.primaryHedgeCode.empty() && c.comminfoVolScale) {
            const double vs = c.comminfoVolScale(c.primaryHedgeCode);
            if (vs > 0) return vs;
        }
        if (c.lotWarned && !c.lotWarned()) {
            if (c.markLotWarned) c.markLotWarned();
            WTSLogger::log_by_cat("om_hedge", LL_ERROR,
                "DeltaHedger: cannot resolve delta_per_lot for hedge code '{}'; hedge disabled until configured",
                c.primaryHedgeCode);
        }
        return 0.0;
    }

    /// Main per-tick hedge orchestration: configure the coordinator, apply the
    /// v3 risk-tier (bail-out arms only above bail_pgn), then either run the
    /// close-flatten aggressive pass (when armed) or the multi-leg rebalance.
    void checkDeltaHedge(double nowSec, Ctx& c) {
        if (!c.deltaHedgeEnable || !c.portfolioDelta) return;

        if (c.hedgeCfg.deltaPerLot <= 0) {
            c.hedgeCfg.deltaPerLot = resolveDeltaPerLot(c);
            if (c.hedgeCfg.deltaPerLot <= 0) return;
            if (c.setDeltaPerLot) c.setDeltaPerLot(c.hedgeCfg.deltaPerLot);
        }
        c.coord->setHedgeCode(c.primaryHedgeCode);
        c.coord->setDeltaPerLot(c.hedgeCfg.deltaPerLot);
        // P1 (2026-11-18): multi-leg rebalancing — one exclusive leg per
        // enabled expiry hedging totalDelta(exp), plus the shared residual leg.
        c.coord->setLegs(c.hedgeLegs);
        c.coord->setSharedLeg(c.sharedHedgeCode);

        // v3 risk-tier (quote-shift-design-proposal-v3.md §4): futures hedge is
        // the bail-out tier. Below bail_pgn the quote-shift channel owns delta.
        const double portfolioTarg = c.portfolioTargDelta ? c.portfolioTargDelta() : 0.0;
        c.coord->setPortfolioTargetDelta(portfolioTarg);
        const double riskTolD = c.riskTolDelta ? c.riskTolDelta() : 10.0;
        const double pgnD = (riskTolD > 0)
            ? (c.portfolioDelta() - portfolioTarg) / riskTolD : 0.0;
        if (c.hedgeBailPgn > 0) {
            const double effTh = (std::fabs(pgnD) >= c.hedgeBailPgn)
                ? c.hedgeBailThreshold
                : 1e12;   // disarm — quote-shift owns delta inside the band
            c.coord->setEffectiveThreshold(effTh);
        } else {
            c.coord->setEffectiveThreshold(0);   // legacy (no tiering)
        }

        if (c.closeFlattenActive) {
            // Close-phase flatten: half-lot deadband, target 0, fast cooldown,
            // pricing CROSSES the spread with flatten_aggr_ticks of aggression.
            DeltaHedgeExecutor::Config fcfg = c.hedgeCfg;
            fcfg.thresholdDelta = 0.5 * c.hedgeCfg.deltaPerLot;
            fcfg.targetDelta = 0;
            fcfg.cooldownSec = std::min(c.hedgeCfg.cooldownSec, 1.0);
            const double pd = c.portfolioDelta();
            const double excess = pd - fcfg.targetDelta;
            double px = 0;
            if (std::fabs(excess) >= fcfg.thresholdDelta && c.underlying) {
                const UnderlyingData ud = c.underlying(c.primaryHedgeCode);
                const double tick = ud.tick > 0 ? ud.tick : 0;
                const double aggr = c.flattenAggrTicks * tick;
                px = (excess < 0)
                    ? (ud.ask > 0 ? ud.ask + aggr : ud.mid)
                    : (ud.bid > 0 ? ud.bid - aggr : ud.mid);
            }
            c.coord->check(fcfg, nowSec, pd, px);
            return;
        }
        c.coord->checkMulti(nowSec,
            [this, &c](uint32_t exp) {
                return c.expiryNetDelta ? c.expiryNetDelta(exp) : 0.0;
            },
            [this, &c, portfolioTarg](uint32_t) {
                return c.portfolioDelta ? c.portfolioDelta() - portfolioTarg : 0.0;
            });
    }

    /// Disarm the close-flatten and cancel any unfilled hedge order resting
    /// through the break (it would fill later at a stale level).
    void disarmCloseFlatten(Ctx& c) {
        if (c.setCloseFlattenActive) c.setCloseFlattenActive(false);
        if (c.coord && c.executeCancel)
            for (uint32_t id : c.coord->inflightIds())
                c.executeCancel(id);
    }

    /// Close-section detection: a section end that starts an inter-section
    /// gap >= the median gap is a daily close (SHFE 15:00 / 01:00; CFFEX only
    /// 15:00; a single-section market treats its only end as the close).
    /// `sections` are (startSec, endSec) seconds-of-day pairs.
    void computeCloseSectionEnds(
        const std::vector<std::pair<uint32_t, uint32_t>>& sections, Ctx& c) {
        std::set<uint32_t> ends;
        std::vector<std::pair<uint32_t, uint32_t>> secs = sections;   // (start, endNorm)
        for (auto& s : secs)
            if (s.second <= s.first) s.second += 86400;   // cross-midnight
        if (secs.empty()) { if (c.setCloseSectionEnds) c.setCloseSectionEnds(ends); return; }
        std::sort(secs.begin(), secs.end());

        if (secs.size() == 1) {
            ends.insert(secs[0].second % 86400);
            if (c.setCloseSectionEnds) c.setCloseSectionEnds(ends);
            return;
        }

        std::vector<uint32_t> gaps;
        gaps.reserve(secs.size());
        for (size_t i = 0; i + 1 < secs.size(); ++i)
            gaps.push_back(secs[i + 1].first - secs[i].second);
        gaps.push_back(secs.front().first + 86400 - secs.back().second);   // wrap

        std::vector<uint32_t> sorted = gaps;
        std::sort(sorted.begin(), sorted.end());
        const uint32_t median = sorted[sorted.size() / 2];

        for (size_t i = 0; i < secs.size(); ++i)
            if (gaps[i] >= median)
                ends.insert(secs[i].second % 86400);
        WTSLogger::log_by_cat("om_hedge", LL_INFO,
            "Close flatten: {} daily close(s) from session sections (median gap {}s)",
            ends.size(), median);
        if (c.setCloseSectionEnds) c.setCloseSectionEnds(ends);
    }
};

} // namespace wt_option
