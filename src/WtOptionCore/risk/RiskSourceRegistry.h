/*!
 * \file RiskSourceRegistry.h
 * \brief Unified risk-source registry (§1.3, framework-alignment-upgrade-plan-
 *        20261204; §2.5 factory-ized risk signal chain).
 *
 * Design (per the 2026-12-05 user ruling — 限位行动语义 = 告警-only):
 *  - Every risk source is a READER of existing state.  The registry NEVER
 *    writes the TradingStateArbiter (single-writer/one-way-latch invariant
 *    preserved) and NEVER gates trading on its own: limit breaches (Greeks /
 *    daily-loss RiskLimitsEx) ALERT loudly — log + UI alert with an episode
 *    onset push plus a cooldown-gated re-alert — but the trading action, as
 *    of the 12-04 night-session evidence, remains whatever the existing
 *    paths already do (margin latch / quote-tier disposal), NOT a registry
 *    panic.  Panic families (fill-price / stress / hotcmd / risk-signal)
 *    keep their direct setState(Panic) paths; the registry only reflects
 *    them in the aggregate severity so the UI panel shows the true worst.
 *  - Adding a new source = implement IRiskSource + register (§2.5 acceptance:
 *    zero strategy edits beyond one register call).
 *
 * Threading: registry lives on the batch worker (add/evaluate are
 * single-threaded); the aggregate is handed back to the strategy's atomic.
 */
#pragma once

#include "trading/TradingState.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace wt_option {

class IRiskSource {
public:
    virtual ~IRiskSource() = default;
    virtual const std::string& name() const = 0;
    /// 0 = OK; the registry reports the MAX across sources.  Limits sources
    /// use |exposure|/limit; latch sources floor the aggregate at 1.0 while
    /// active (panic IS the warning threshold).
    virtual double severity() const = 0;
    /// One-line state for the snapshot panel ("" = nothing interesting).
    virtual std::string stateLine() const { return {}; }
};

/// Alarm-only latched source state — fed by the owner (e.g. the limits
/// checker each compute cycle), read by the registry.
struct RiskSourceState {
    double severity = 0.0;
    bool   breached = false;
    std::string line;
};

/// Concrete source whose state is set externally each cycle (the common
/// case: the strategy computes the value where the data lives).
class StateFedRiskSource : public IRiskSource {
public:
    explicit StateFedRiskSource(std::string n) : m_name(std::move(n)) {}
    const std::string& name() const override { return m_name; }
    double severity() const override { return m_state.severity; }
    std::string stateLine() const override { return m_state.line; }
    void setState(const RiskSourceState& s) { m_state = s; }
    const RiskSourceState& state() const { return m_state; }
private:
    std::string m_name;
    RiskSourceState m_state;
};

/// Read-only view over the trading-state latch (panic families).
class PanicLatchRiskSource : public IRiskSource {
public:
    using GetStateFn = std::function<const TradingState*()>;
    PanicLatchRiskSource(GetStateFn fn) : m_get(std::move(fn)) {}
    const std::string& name() const override { return m_name; }
    double severity() const override {
        const TradingState* ts = m_get ? m_get() : nullptr;
        return (ts && ts->panickedFlag()) ? 1.0 : 0.0;   // floors the aggregate at warn
    }
    std::string stateLine() const override {
        const TradingState* ts = m_get ? m_get() : nullptr;
        return (ts && ts->panickedFlag()) ? ("panic: " + ts->reason) : "";
    }
private:
    GetStateFn m_get;
    std::string m_name = "panic_latch";
};

class RiskSourceRegistry {
public:
    /// Fires on an alarm-worthy transition (breach episode onset or a
    /// re-alert after realertSec while still breached).  level: 1 = warn,
    /// 2 = error.
    using AlertFn = std::function<void(uint8_t level, const std::string& msg)>;

    void add(std::shared_ptr<IRiskSource> src) { m_sources.push_back(std::move(src)); }
    size_t size() const { return m_sources.size(); }

    void setAlertFn(AlertFn fn) { m_alert = std::move(fn); }
    void setRealertSec(double sec) { m_realertSec = sec > 0 ? sec : 300.0; }

    /// Aggregate the severities, run the alarm-only bookkeeping for breached
    /// sources and return the aggregate (max over sources).  Call once per
    /// compute cycle after the fed sources have been updated.
    double evaluate(double nowSec) {
        double agg = 0.0;
        for (const auto& src : m_sources) {
            if (!src) continue;
            agg = std::max(agg, src->severity());
        }
        runAlarms(nowSec, agg);
        m_lastEvalSec = nowSec;
        m_aggregate = agg;
        return agg;
    }

    double aggregate() const { return m_aggregate; }
    double lastEvalSec() const { return m_lastEvalSec; }

    // ---- snapshot panel ----
    struct SourceInfo {
        std::string name;
        double severity = 0;
        std::string line;
    };
    std::vector<SourceInfo> sources() const {
        std::vector<SourceInfo> out;
        out.reserve(m_sources.size());
        for (const auto& src : m_sources) {
            if (!src) continue;
            out.push_back({src->name(), src->severity(), src->stateLine()});
        }
        return out;
    }

private:
    /// Alarm-only semantics: for every StateFedRiskSource in breach, alert
    /// on episode onset and re-alert at most once per realertSec while the
    /// breach persists.  NO trading action of any kind (user ruling
    /// 2026-12-05: 告警-only).
    void runAlarms(double nowSec, double agg) {
        for (const auto& src : m_sources) {
            auto* fed = dynamic_cast<StateFedRiskSource*>(src.get());
            if (!fed) continue;
            const bool breached = fed->state().breached;
            auto& bk = m_alarmBook[fed->name()];
            if (breached && !bk.active) {
                bk.active = true;
                bk.lastAlertSec = nowSec;
                alarm(2, fmtAlert(fed, agg));
            } else if (breached && bk.active &&
                       nowSec - bk.lastAlertSec >= m_realertSec) {
                bk.lastAlertSec = nowSec;
                alarm(2, fmtAlert(fed, agg));
            } else if (!breached && bk.active) {
                bk.active = false;
                alarm(1, fed->name() + " breach cleared");
            }
        }
    }

    std::string fmtAlert(const StateFedRiskSource* fed, double agg) const {
        std::string s = "RiskSource " + fed->name() + " BREACH (alarm-only, "
                        "trading continues per existing gates)";
        if (!fed->state().line.empty()) s += ": " + fed->state().line;
        return s;
    }

    void alarm(uint8_t level, const std::string& msg) {
        if (m_alert) m_alert(level, msg);
    }

    struct AlarmBook { bool active = false; double lastAlertSec = -1e18; };

    std::vector<std::shared_ptr<IRiskSource>> m_sources;
    AlertFn m_alert;
    double m_realertSec = 300.0;
    double m_lastEvalSec = 0;
    double m_aggregate = 0;
    std::map<std::string, AlarmBook> m_alarmBook;
};

} // namespace wt_option
