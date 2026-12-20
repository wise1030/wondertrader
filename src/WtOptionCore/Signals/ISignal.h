#pragma once

#include "data/OptionValues.h"
#include "WTSMarcos.h"
#include <string>
#include <memory>
#include <vector>
#include <cstdint>

NS_WTP_BEGIN
class WTSVariant;
NS_WTP_END

namespace wt_option {

class OptionData;
class OptionGrid;

struct SignalContext {
    double time = 0;
    double underlyingPrice = 0;
    double frontForward = NAN;
    double frontAtmVol = 0;
    OptionGrid* grid = nullptr;
};

/// Output dependency scope for alpha signals (batch-cache key).
///   Global    — output depends only on SignalContext (never reads `od`).
///   PerExpiry — output reads only `od->getExpiry()` / `od->getExpiryData()`
///               (e.g. maturity scaling or per-expiry forward-spread EMA),
///               never strike/right/book/greeks of the contract.
///   PerOption — output may depend on the individual contract (safe default).
enum class SignalScope : uint8_t {
    PerOption = 0,
    PerExpiry = 1,
    Global    = 2,
};

/// Runtime health of a signal (quantbox ISignal::isOK / checkSignalsOK analog).
///   WarmingUp — not enough samples/span yet (normal after start).
///   Ok        — warmed up and fresh.
///   Stale     — no fresh input within stale_sec (output already gated to 0).
///   Fault     — repeated non-finite evaluations; excluded from alpha.
enum class SignalHealth : uint8_t {
    WarmingUp = 0,
    Ok        = 1,
    Stale     = 2,
    Fault     = 3,
};

inline const char* signalHealthName(SignalHealth h) {
    switch (h) {
        case SignalHealth::WarmingUp: return "warmup";
        case SignalHealth::Ok:        return "ok";
        case SignalHealth::Stale:     return "stale";
        case SignalHealth::Fault:     return "fault";
    }
    return "unknown";
}

class ISignal {
public:
    static constexpr int32_t kMaxConsecutiveFaults = 3;

    virtual ~ISignal() = default;
    virtual const std::string& getName() const = 0;
    virtual bool init(wtp::WTSVariant* cfg) = 0;
    virtual bool isEnabled() const { return m_enabled; }
    virtual void setEnabled(bool b) { m_enabled = b; }

    // Health gate (single-writer: AEP worker thread only).
    virtual bool isOK() const { return m_health != SignalHealth::Fault; }
    SignalHealth health() const { return m_health; }
    int32_t consecutiveFaults() const { return m_consecutiveFaults; }
    double lastValidTime() const { return m_lastValidTime; }
    void setHealth(SignalHealth h) { m_health = h; }
    void resetHealth() {
        m_health = SignalHealth::WarmingUp;
        m_consecutiveFaults = 0;
        m_lastValidTime = -1.0;
    }
    void noteSignalValid(double nowSec) {
        m_consecutiveFaults = 0;
        if (nowSec > 0) m_lastValidTime = nowSec;
        if (m_health == SignalHealth::Fault) m_health = SignalHealth::Ok;
    }
    /// Returns true on the transition into Fault (so callers log once).
    bool noteSignalFault() {
        if (m_consecutiveFaults < kMaxConsecutiveFaults)
            ++m_consecutiveFaults;
        if (m_consecutiveFaults >= kMaxConsecutiveFaults) {
            const bool entered = m_health != SignalHealth::Fault;
            m_health = SignalHealth::Fault;
            return entered;
        }
        return false;
    }

    /// N1 (2026-12-12, signal-coupling-review §8.2.2): warmup readiness for
    /// the health state machine.  true = the signal has enough samples/span
    /// to produce a meaningful output.  Risk signals have no warmup phase
    /// (default true).  The health gate promotes WarmingUp -> Ok ONLY when
    /// this is true, so "still warming up" stays distinguishable from
    /// "healthy" instead of every healthy signal being pinned at warmup.
    virtual bool isWarmedUp() const { return true; }

    virtual void onTradeTick(const std::string& code, double price, double size,
                             const OptionData* od) { (void)code; (void)price; (void)size; (void)od; }
    /// Context-aware overload (alpha-dimension-design-revision-20261204.md).
    /// The strategy dispatches this one; signals needing grid/forward context
    /// (e.g. the flow signals' reference-vega normalisation) override it.
    /// Default delegates to the 4-arg form so legacy signals are unaffected.
    virtual void onTradeTick(const std::string& code, double price, double size,
                             const OptionData* od, const SignalContext& ctx) {
        onTradeTick(code, price, size, od); (void)ctx;
    }
    virtual void onFill(const std::string& code, bool isBuy, double qty, double price) {
        (void)code; (void)isBuy; (void)qty; (void)price; }
    virtual void onBatchStart(SignalContext& ctx) { (void)ctx; }
    virtual void onBatchEnd() {}

    // Host-driven clock (seconds-of-day). Must be refreshed by the strategy
    // before each batch / before dispatching fills, so that time-based logic
    // inside signals (EMA decay, window expiry, recovery timers) works.
    // B05 fix: previously signals had no time source and degenerated.
    void setSignalTime(double t) { m_signalTime = t; }
    double getSignalTime() const { return m_signalTime; }

protected:
    bool m_enabled = true;
    double m_signalTime = 0;
    SignalHealth m_health = SignalHealth::WarmingUp;
    int32_t m_consecutiveFaults = 0;
    double m_lastValidTime = -1.0;
};

class IAlphaSignal : public ISignal {
public:
    using Ptr = std::shared_ptr<IAlphaSignal>;
    virtual double getWeight() const = 0;
    virtual void setWeight(double w) = 0;
    virtual double getVegaAdjust(const OptionData* od, const SignalContext& ctx) const { (void)od; (void)ctx; return 0; }
    virtual double getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const { (void)od; (void)ctx; return 0; }

    /// Batch-cache scope (default PerOption = evaluated per contract).
    virtual SignalScope outputScope() const { return SignalScope::PerOption; }
    /// Freshness budget in seconds (0 = no stale check).
    virtual double staleSec() const { return 0.0; }
    /// Last market-data ingestion timestamp (-1 = unknown / not tracked).
    virtual double lastInputTime() const { return -1.0; }
};

enum class RiskAction { None, Widen, StopQuoting, Panic };

class IRiskSignal : public ISignal {
public:
    using Ptr = std::shared_ptr<IRiskSignal>;
    virtual RiskAction getAction() const { return RiskAction::None; }
    virtual double getWidenFactor() const { return 1.0; }
    virtual RiskAction getActionByCode(const std::string& code) const { (void)code; return RiskAction::None; }
    virtual double getWidenFactorByCode(const std::string& code) const { (void)code; return 1.0; }
    /// 2026-12-15: optional market-mid sample for markout-based risk signals
    /// (Toxicity). Default no-op; callers feed only trackedCodes().
    virtual void onMarket(const std::string& code, double mid, double nowSec) {
        (void)code; (void)mid; (void)nowSec;
    }
    virtual std::vector<std::string> trackedCodes() const { return {}; }
    /// B20: clear latched state (session begin)
    virtual void reset() {}
};

} // namespace wt_option
