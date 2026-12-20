#pragma once

#include "ISignal.h"
#include "data/OptionValues.h"
#include <string>
#include <cmath>

// ----------------------------------------------------------------------------
// Alpha signal dimension contract (alpha-dimension-design-revision-20261204.md)
// ----------------------------------------------------------------------------
// Channel mapping enforced by CompositeOptionPricer::alpha_adjustment:
//
//   vega channel : alpha_price += option_vega  * getVegaAdjust()
//   delta channel: alpha_price += option_delta * getDeltaAdjust()
//
// Therefore:
//   getVegaAdjust()  MUST return implied-vol points  (Δσ).
//   getDeltaAdjust() MUST return underlying price units (ΔF), i.e. the
//                    predicted move of the underlying/forward itself.
//
// Every flow/direction signal output is bounded by an explicit cap and gated
// by a warmup (min samples + covered time span) so a restart or a data fix
// (e.g. the ParserCTP volume fix) can never slam the quote center.
// P0-1a (framework-alignment-upgrade-plan-20261204.md §3.4): flow signals are
// ADDITIONALLY gated on staleness — `now - last EMA update <= stale_sec`.
// EMAFilter decay only happens ON updates, so a stalled trade feed would
// otherwise keep emitting the frozen warmup-passed value forever.
// ----------------------------------------------------------------------------

namespace wt_option {

/// Shared readiness gate: EMA isOK + minimum sample count + minimum covered
/// span + freshness (nowSec - last update <= staleSec; 0 disables).  nowSec
/// must come from the SAME continuous clock the updates were fed with
/// (SignalContext.time / setSignalTime — both driven by OptionTimeService).
bool alphaEmaReady(const EMAFilter& ema, double nowSec, int32_t minSamples,
                   double warmupSec, double staleSec);

class VegaFlowSignal : public IAlphaSignal {
public:
    VegaFlowSignal() : m_name("VegaFlow") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    void onTradeTick(const std::string& code, double price, double size,
                     const OptionData* od) override;
    void onTradeTick(const std::string& code, double price, double size,
                     const OptionData* od, const SignalContext& ctx) override;
    double getVegaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::Global; }
    double staleSec() const override { return m_staleSec; }
    double lastInputTime() const override { return m_ema.getLastTv(); }
    /// N1: warmup readiness (samples + covered span; staleness is a SEPARATE
    /// state and must not be folded in here).
    bool isWarmedUp() const override {
        if (!m_ema.isOK()) return false;
        if (m_minSamples > 0 && m_ema.getCount() < m_minSamples) return false;
        if (m_warmupSec > 0 && m_ema.getSpanSec() < m_warmupSec) return false;
        return true;
    }

    /// Output unit: implied-vol points (bounded by max_vol_shift).
    double lastVolShift() const { return m_lastVolShift; }

private:
    std::string m_name;
    double m_weight = 0.0;
    EMAFilter m_ema;
    double m_window = 120.0;
    /// raw flow is dimensionless: sign * size * (trade_vega / atm_vega_ref).
    /// kappa converts the dimensionless EMA-mean flow into vol points.
    double m_kappa = 0.001;
    /// P1/§2.4: per-time normalisation.  false (default) = kappa * EMA-mean
    /// (per-PRINT mean — couples to print splitting); true = kappa * decayed
    /// sum * decay-rate (per-SECOND flow rate — split-invariant).  Enable only
    /// after replay calibration (the kappa meaning changes).
    bool m_perTimeNorm = false;
    /// Hard bound on the output, in vol points.  0 = no cap (not recommended).
    double m_maxVolShift = 0.02;
    int32_t m_minSamples = 20;
    double m_warmupSec = 300.0;
    /// P0-1a: output is zero when `now - last EMA update` exceeds this (seconds).
    double m_staleSec = 300.0;
    /// Diagnostic cache of the last bounded output (mutable: set from the
    /// const getters; same worker thread as onTradeTick, test/diag only).
    mutable double m_lastVolShift = 0.0;
};

class DeltaFlowSignal : public IAlphaSignal {
public:
    DeltaFlowSignal() : m_name("DeltaFlow") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    void onTradeTick(const std::string& code, double price, double size,
                     const OptionData* od) override;
    void onTradeTick(const std::string& code, double price, double size,
                     const OptionData* od, const SignalContext& ctx) override;
    double getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::Global; }
    double staleSec() const override { return m_staleSec; }
    double lastInputTime() const override { return m_ema.getLastTv(); }
    /// N1: warmup readiness (samples + covered span; staleness is a SEPARATE
    /// state and must not be folded in here).
    bool isWarmedUp() const override {
        if (!m_ema.isOK()) return false;
        if (m_minSamples > 0 && m_ema.getCount() < m_minSamples) return false;
        if (m_warmupSec > 0 && m_ema.getSpanSec() < m_warmupSec) return false;
        return true;
    }

    /// Diagnostic: bounded pressure in bps (for AlphaDiag).
    double lastPressureBps() const { return m_lastPressureBps; }

private:
    std::string m_name;
    double m_weight = 0.0;
    EMAFilter m_ema;
    double m_window = 120.0;
    /// raw flow is dimensionless: sign * size * (|trade_delta| / delta_ref).
    /// kappa converts the EMA-mean flow into bps of underlying pressure.
    double m_kappa = 0.5;
    /// P1/§2.4: per-time normalisation (see VegaFlowSignal::m_perTimeNorm).
    bool m_perTimeNorm = false;
    /// Hard bound on the pressure, in bps of the underlying.  0 = no cap.
    double m_maxPressureBps = 5.0;
    /// Reference delta for normalisation (ATM ≈ 0.5) -> dimensionless flow.
    double m_deltaRef = 0.5;
    int32_t m_minSamples = 20;
    double m_warmupSec = 300.0;
    /// P0-1a: output is zero when `now - last EMA update` exceeds this (seconds).
    double m_staleSec = 300.0;
    /// Diagnostic cache (see VegaFlowSignal::m_lastVolShift).
    mutable double m_lastPressureBps = 0.0;
};

class AtmSigSignal : public IAlphaSignal {
public:
    AtmSigSignal() : m_name("AtmSig") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    double getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::Global; }

private:
    std::string m_name;
    double m_weight = 0.0;
    /// AtmSig is a directional forecast of the underlying in bps; the signal
    /// clamps the predictor output before converting to ΔF = F * bps * 1e-4.
    double m_maxPredBps = 10.0;
};

class RollEmaSignal : public IAlphaSignal {
public:
    RollEmaSignal() : m_name("RollEma") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    void onBatchStart(SignalContext& ctx) override;
    double getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::Global; }
    double staleSec() const override { return m_staleSec; }
    double lastInputTime() const override { return m_ema.getLastTv(); }
    /// N1: warmup readiness (samples + covered span; staleness is a SEPARATE
    /// state and must not be folded in here).
    bool isWarmedUp() const override {
        if (!m_ema.isOK()) return false;
        if (m_minSamples > 0 && m_ema.getCount() < m_minSamples) return false;
        if (m_warmupSec > 0 && m_ema.getSpanSec() < m_warmupSec) return false;
        return true;
    }

private:
    std::string m_name;
    double m_weight = 0.0;
    EMAFilter m_ema;
    double m_window = 120.0;
    double m_rollema = 0.0;
    /// Output is in underlying price units (roll - EMA(roll)); bound it.
    double m_maxUnderlyingMove = 10.0;
    int32_t m_minSamples = 20;
    double m_warmupSec = 300.0;
    /// P0-1a: output is zero when `now - last EMA update` exceeds this (seconds).
    double m_staleSec = 300.0;
};

class FrontFutSkewSignal : public IAlphaSignal {
public:
    FrontFutSkewSignal() : m_name("FrontFutSkew") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    void onBatchStart(SignalContext& ctx) override;
    double getVegaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::PerExpiry; }
    double staleSec() const override { return m_staleSec; }
    double lastInputTime() const override { return m_ema.getLastTv(); }
    /// N1: warmup readiness (samples + covered span; staleness is a SEPARATE
    /// state and must not be folded in here).
    bool isWarmedUp() const override {
        if (!m_ema.isOK()) return false;
        if (m_minSamples > 0 && m_ema.getCount() < m_minSamples) return false;
        if (m_warmupSec > 0 && m_ema.getSpanSec() < m_warmupSec) return false;
        return true;
    }

private:
    std::string m_name;
    double m_weight = 0.0;
    EMAFilter m_ema;
    double m_window = 120.0;
    double m_skew = 0.0;
    /// Output is legacy-dimension (bps-of-underlying consumed by the vega
    /// channel); bounded until it is re-derived on a clean dimension.
    double m_maxSkewBps = 2.0;
    int32_t m_minSamples = 20;
    double m_warmupSec = 300.0;
    /// P0-1a: output is zero when `now - last EMA update` exceeds this (seconds).
    double m_staleSec = 300.0;
};

class FrontAtmvFlowSignal : public IAlphaSignal {
public:
    FrontAtmvFlowSignal() : m_name("FrontAtmvFlow") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    void onBatchStart(SignalContext& ctx) override;
    double getVegaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::PerExpiry; }
    double staleSec() const override { return m_staleSec; }
    double lastInputTime() const override { return m_ema.getLastTv(); }
    /// N1: warmup readiness (samples + covered span; staleness is a SEPARATE
    /// state and must not be folded in here).
    bool isWarmedUp() const override {
        if (!m_ema.isOK()) return false;
        if (m_minSamples > 0 && m_ema.getCount() < m_minSamples) return false;
        if (m_warmupSec > 0 && m_ema.getSpanSec() < m_warmupSec) return false;
        return true;
    }

private:
    std::string m_name;
    double m_weight = 0.0;
    EMAFilter m_ema;
    double m_window = 120.0;
    double m_flow = 0.0;
    /// Output is vol points (ATM vol dev from its EMA, ×100); bound it.
    double m_maxVolPts = 1.0;
    int32_t m_minSamples = 20;
    double m_warmupSec = 300.0;
    /// P0-1a: output is zero when `now - last EMA update` exceeds this (seconds).
    double m_staleSec = 300.0;
};

class ForwardSpreadSignal : public IAlphaSignal {
public:
    ForwardSpreadSignal() : m_name("ForwardSpread") {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    double getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const override;
    SignalScope outputScope() const override { return SignalScope::PerExpiry; }
private:
    std::string m_name;
    double m_weight = 0.0;
};

} // namespace wt_option
