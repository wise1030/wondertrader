/*!
 * \file IHedgeExecuteUnit.h
 * \brief Pluggable hedge-execution algorithm interface (§1.2,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * The OptionHedgeCoordinator orchestrates WHEN to hedge (thresholds,
 * cooldowns, backoff, inflight); the IHedgeExecuteUnit decides WHAT order to
 * fire for a given portfolio delta.  DeltaHedgeExecutor is the first
 * implementation (threshold-based single-shot); future units (TWAP,
 * min-impact, expiry-flatten, inventory/vega reduction) register through the
 * same factory so execution algorithms are replaceable without touching the
 * coordinator.
 */
#pragma once

#include "DeltaHedgeExecutor.h"

#include <memory>
#include <string>

namespace wt_option {

/// Optional market-state context for units that adapt to liquidity or the
/// option expiry (§1.2 follow-up).  A field < 0 means "unknown" — units that
/// need it must degrade gracefully to their base behaviour.  The coordinator
/// populates it from the strategy-provided spread/expiry callbacks; the
/// context stays a pure value (no callbacks), keeping decide() side-effect
/// free and unit-testable.
struct HedgeContext {
    double hedgeSpreadBps = -1;     // hedge instrument relative spread (bps)
    double secondsToExpiry = -1;    // front option month seconds to expiry
};

class IHedgeExecuteUnit {
public:
    virtual ~IHedgeExecuteUnit() = default;
    virtual const std::string& getName() const = 0;

    /// Pure decision: given the config, the current portfolio delta and the
    /// last fire time, decide whether/what hedge order to fire.  `nowSec`
    /// and `lastFireTime` come from the caller's clock; the unit is pure
    /// (no side effects, no clock of its own).  `hctx` may be nullptr
    /// (market state unknown) — units must degrade to their base behaviour.
    virtual HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                                 double portfolioDelta, double nowSec,
                                 double lastFireTime,
                                 const HedgeContext* hctx = nullptr) const = 0;
};

using HedgeExecuteUnitPtr = std::shared_ptr<IHedgeExecuteUnit>;

/// DeltaHedgeExecutor as the first IHedgeExecuteUnit (threshold-based
/// single-shot, the production default).
class DeltaHedgeExecuteUnit : public IHedgeExecuteUnit {
public:
    const std::string& getName() const override { return m_name; }
    HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                         double portfolioDelta, double nowSec,
                         double lastFireTime,
                         const HedgeContext* /*hctx*/) const override {
        return DeltaHedgeExecutor::decide(cfg, portfolioDelta, nowSec, lastFireTime);
    }
private:
    std::string m_name = "delta_threshold";
};

/// TWAP hedge unit (§1.2 follow-up): fires only a FRACTION of the excess
/// delta per decision — the full hedge is built up over repeated coordinator
/// calls (time-sliced by the coordinator's cooldown), reducing market impact
/// vs a single full-excess order.  Stateless: the fraction is applied to the
/// CURRENT excess each call, so slices shrink as earlier slices fill.
class TwapHedgeExecuteUnit : public IHedgeExecuteUnit {
public:
    explicit TwapHedgeExecuteUnit(double sliceFraction = 0.25)
        : m_sliceFraction(sliceFraction > 0 && sliceFraction <= 1.0 ? sliceFraction : 0.25) {}
    const std::string& getName() const override { return m_name; }
    void setSliceFraction(double f) { if (f > 0 && f <= 1.0) m_sliceFraction = f; }
    double sliceFraction() const { return m_sliceFraction; }

    HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                         double portfolioDelta, double nowSec,
                         double lastFireTime,
                         const HedgeContext* /*hctx*/) const override {
        HedgeDecision d;
        if (cfg.thresholdDelta <= 0) return d;
        const double excess = portfolioDelta - cfg.targetDelta;
        if (std::fabs(excess) < cfg.thresholdDelta) return d;
        if ((nowSec - lastFireTime) < cfg.cooldownSec) {
            d.reason = "cooldown";
            return d;
        }
        // Fire only a fraction of the excess this call (time-sliced).
        const double sliceExcess = excess * m_sliceFraction;
        d.isBuy = sliceExcess < 0;
        const double lotsRaw = std::fabs(sliceExcess) / std::max(cfg.deltaPerLot, 1e-9);
        uint32_t lots = static_cast<uint32_t>(std::ceil(lotsRaw - 1e-9));
        if (lots == 0) return d;
        if (lots > cfg.maxOrderSize) lots = cfg.maxOrderSize;
        d.qty = lots;
        d.fire = true;
        d.reason = "twap slice frac=" + std::to_string(m_sliceFraction);
        return d;
    }

private:
    double m_sliceFraction;
    std::string m_name = "twap";
};

/// Min-impact unit (§1.2 follow-up): adapts the fired quantity to the hedge
/// instrument's spread — poor liquidity means smaller (or no) slices.
///   spread >= maxSpreadBps  -> do not fire (wait for liquidity);
///   spread >= wideSpreadBps -> fire base qty * sliceFactor (reduced footprint);
///   otherwise               -> base decision unchanged.
/// Unknown spread (hctx null / field < 0) degrades to the base decision.
class MinImpactHedgeExecuteUnit : public IHedgeExecuteUnit {
public:
    MinImpactHedgeExecuteUnit(double wideSpreadBps = 5.0, double maxSpreadBps = 15.0,
                              double sliceFactor = 0.5,
                              HedgeExecuteUnitPtr base = nullptr)
        : m_wideSpreadBps(wideSpreadBps > 0 ? wideSpreadBps : 5.0),
          m_maxSpreadBps(maxSpreadBps > wideSpreadBps ? maxSpreadBps : 15.0),
          m_sliceFactor(sliceFactor > 0 && sliceFactor < 1.0 ? sliceFactor : 0.5),
          m_base(base ? std::move(base) : std::make_shared<DeltaHedgeExecuteUnit>()) {}
    const std::string& getName() const override { return m_name; }

    HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                         double portfolioDelta, double nowSec,
                         double lastFireTime,
                         const HedgeContext* hctx) const override {
        HedgeDecision d = m_base->decide(cfg, portfolioDelta, nowSec, lastFireTime, hctx);
        if (!d.fire || hctx == nullptr || hctx->hedgeSpreadBps < 0) return d;
        if (hctx->hedgeSpreadBps >= m_maxSpreadBps) {
            HedgeDecision hold;
            hold.reason = "min-impact: spread too wide";
            return hold;
        }
        if (hctx->hedgeSpreadBps >= m_wideSpreadBps) {
            d.qty = static_cast<uint32_t>(d.qty * m_sliceFactor);
            if (d.qty == 0) {
                HedgeDecision hold;
                hold.reason = "min-impact: slice rounds to 0";
                return hold;
            }
            d.reason = "min-impact slice factor=" + std::to_string(m_sliceFactor);
        }
        return d;
    }

private:
    double m_wideSpreadBps, m_maxSpreadBps, m_sliceFactor;
    HedgeExecuteUnitPtr m_base;
    std::string m_name = "min_impact";
};

/// Expiry-flatten unit (§1.2 follow-up): inside the flatten window before
/// the front option month expires, bypass the threshold and fire the FULL
/// excess delta (cooldown and maxOrderSize still apply) so the book does not
/// carry delta through the expiry pin.  Outside the window (or unknown
/// expiry) degrades to the base decision.
class ExpiryFlattenHedgeExecuteUnit : public IHedgeExecuteUnit {
public:
    explicit ExpiryFlattenHedgeExecuteUnit(double flattenWindowSec = 300.0,
                                           HedgeExecuteUnitPtr base = nullptr)
        : m_flattenWindowSec(flattenWindowSec > 0 ? flattenWindowSec : 300.0),
          m_base(base ? std::move(base) : std::make_shared<DeltaHedgeExecuteUnit>()) {}
    const std::string& getName() const override { return m_name; }
    double flattenWindowSec() const { return m_flattenWindowSec; }

    HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                         double portfolioDelta, double nowSec,
                         double lastFireTime,
                         const HedgeContext* hctx) const override {
        if (hctx != nullptr && hctx->secondsToExpiry >= 0 &&
            hctx->secondsToExpiry <= m_flattenWindowSec) {
            HedgeDecision d;
            const double excess = portfolioDelta - cfg.targetDelta;
            if (excess == 0.0) { d.reason = "expiry-flatten: flat"; return d; }
            if ((nowSec - lastFireTime) < cfg.cooldownSec) {
                d.reason = "cooldown";
                return d;
            }
            d.isBuy = excess < 0;
            const double lotsRaw = std::fabs(excess) / std::max(cfg.deltaPerLot, 1e-9);
            uint32_t lots = static_cast<uint32_t>(std::ceil(lotsRaw - 1e-9));
            if (lots == 0) { d.reason = "expiry-flatten: sub-lot"; return d; }
            if (lots > cfg.maxOrderSize) lots = cfg.maxOrderSize;
            d.qty = lots;
            d.fire = true;
            d.reason = "expiry-flatten window=" + std::to_string(m_flattenWindowSec);
            return d;
        }
        return m_base->decide(cfg, portfolioDelta, nowSec, lastFireTime, hctx);
    }

private:
    double m_flattenWindowSec;
    HedgeExecuteUnitPtr m_base;
    std::string m_name = "expiry_flatten";
};

/// Factory: "delta_threshold" (default) | "twap" | "min_impact" |
/// "expiry_flatten".  Returns nullptr for unknown types — the caller falls
/// back to the default unit.
HedgeExecuteUnitPtr createHedgeExecuteUnit(const std::string& type);

} // namespace wt_option
