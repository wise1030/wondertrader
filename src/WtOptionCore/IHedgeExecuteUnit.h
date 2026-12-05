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

class IHedgeExecuteUnit {
public:
    virtual ~IHedgeExecuteUnit() = default;
    virtual const std::string& getName() const = 0;

    /// Pure decision: given the config, the current portfolio delta and the
    /// last fire time, decide whether/what hedge order to fire.  `nowSec`
    /// and `lastFireTime` come from the caller's clock; the unit is pure
    /// (no side effects, no clock of its own).
    virtual HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                                 double portfolioDelta, double nowSec,
                                 double lastFireTime) const = 0;
};

using HedgeExecuteUnitPtr = std::shared_ptr<IHedgeExecuteUnit>;

/// DeltaHedgeExecutor as the first IHedgeExecuteUnit (threshold-based
/// single-shot, the production default).
class DeltaHedgeExecuteUnit : public IHedgeExecuteUnit {
public:
    const std::string& getName() const override { return m_name; }
    HedgeDecision decide(const DeltaHedgeExecutor::Config& cfg,
                         double portfolioDelta, double nowSec,
                         double lastFireTime) const override {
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
                         double lastFireTime) const override {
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

/// Factory: "delta_threshold" (default) | "twap".  Returns nullptr for
/// unknown types — the caller falls back to the default unit.
HedgeExecuteUnitPtr createHedgeExecuteUnit(const std::string& type);

} // namespace wt_option
