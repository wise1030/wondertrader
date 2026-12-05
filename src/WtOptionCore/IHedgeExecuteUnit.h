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

/// Factory: "delta_threshold" (default).  Returns nullptr for unknown types —
/// the caller falls back to the default unit.
HedgeExecuteUnitPtr createHedgeExecuteUnit(const std::string& type);

} // namespace wt_option
