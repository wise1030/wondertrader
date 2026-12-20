#include "AlphaSignals.h"
#include "SignalFactory.h"
#include "WTSVariant.hpp"
#include "data/OptionData.h"
#include "data/ExpiryData.h"
#include "data/OptionGrid.h"
#include "data/StrikeData.h"
#include <cmath>

USING_NS_WTP;

namespace wt_option {

static inline double mat_adjusted(const OptionData* od) {
    if (!od) return 1.0;
    auto ed = od->getExpiryData();
    double mat = ed ? ed->getMaturity() : 0.25;
    return std::max(0.01, mat) / 0.25;
}

/// Shared warmup gate (alpha-dimension-design-revision-20261204.md §6.4).
/// A fresh restart (or a first-ever fix of an upstream data bug) must not
/// translate a handful of prints into a full-strength alpha signal.
bool alphaEmaReady(const EMAFilter& ema, double nowSec, int32_t minSamples,
                   double warmupSec, double staleSec) {
    if (!ema.isOK()) return false;
    if (minSamples > 0 && ema.getCount() < minSamples) return false;
    if (warmupSec > 0 && ema.getSpanSec() < warmupSec) return false;
    // P0-1a: freshness.  nowSec is the continuous strategy clock (same source
    // as the update timestamps); a negative difference (test fixtures with an
    // unset ctx.time) is NOT stale.  0 disables the gate.
    if (staleSec > 0 && nowSec - ema.getLastTv() > staleSec) return false;
    return true;
}

static inline double clampSym(double x, double cap) {
    if (!(cap > 0)) return x;
    return std::min(std::max(x, -cap), cap);
}

/// Direction sign of a print vs our (clamped-to-market) theo.
static inline double tradeSign(double price, double theo) {
    if (price > theo + 1e-9) return 1.0;
    if (price < theo - 1e-9) return -1.0;
    return 0.0;
}

/// Common per-print guards for the flow signals; returns false to skip.
/// source sign convention: buy above theo = +1 (demand), sell below = -1.
static inline bool flowGuard(bool enabled, const OptionData* od, double price,
                             double size, double& sOut, double& theoOut) {
    sOut = 0; theoOut = 0;
    if (!enabled || !od || price <= 0 || size <= 0) return false;
    const OptionValues& v = od->values(0);
    if (!v.isPriced()) return false;
    double best_bid = od->getBid(), best_ask = od->getAsk();
    if (best_bid <= 0 || best_ask <= 0) return false;
    double theo = std::min(std::max(v.theo(), best_bid), best_ask);
    double s = tradeSign(price, theo);
    if (s == 0.0) return false;
    double delta_val = std::fabs(v.greeks().delta());
    if (delta_val < 0.2 || delta_val > 0.8) return false;   // liquid zone only
    sOut = s; theoOut = theo;
    return true;
}

/// Reference vega for flow normalisation: the expiry's ATM vega when the
/// grid can provide it, otherwise the trading option's own vega.  Dividing
/// the trade vega by this reference removes the source-vega dimension and
/// makes the accumulated flow dimensionless (the target option's own vega
/// is applied exactly once, by the pricer's vega channel).
static inline double vegaRef(const SignalContext& ctx, const OptionData* od,
                             double ownVega) {
    double ref = 0.0;
    if (ctx.grid && od) {
        auto sd = ctx.grid->getAtmStrike(od->getExpiry());
        if (sd) {
            double sum = 0; int n = 0;
            auto collect = [&sum, &n](const OptionDataPtr& o) {
                if (!o) return;
                const OptionValues& v = o->values(0);
                if (!v.isPriced()) return;
                sum += std::fabs(v.greeks().vega());
                n++;
            };
            collect(sd->call());
            collect(sd->put());
            if (n > 0) ref = sum / n;
        }
    }
    if (!(ref > 0)) ref = ownVega;
    return ref;
}

// ============================================================================
// VegaFlowSignal — vega / implied-vol demand channel (unit: vol points)
// ============================================================================
bool VegaFlowSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_window = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 120.0;
    m_kappa = cfg->has("kappa") ? cfg->getDouble("kappa") : 0.001;
    m_perTimeNorm = cfg->has("per_time_norm") ? cfg->getBoolean("per_time_norm") : false;
    m_maxVolShift = cfg->has("max_vol_shift") ? cfg->getDouble("max_vol_shift") : 0.02;
    m_minSamples = cfg->has("min_samples") ? cfg->getInt32("min_samples") : 20;
    m_warmupSec = cfg->has("warmup_sec") ? cfg->getDouble("warmup_sec") : 300.0;
    m_staleSec = cfg->has("stale_sec") ? cfg->getDouble("stale_sec") : 300.0;
    m_ema.setWindow(m_window);
    return true;
}

void VegaFlowSignal::onTradeTick(const std::string& code, double price, double size,
                                 const OptionData* od) {
    onTradeTick(code, price, size, od, SignalContext{});
}

void VegaFlowSignal::onTradeTick(const std::string& code, double price, double size,
                                 const OptionData* od, const SignalContext& ctx) {
    (void)code;
    double s = 0, theo = 0;
    if (!flowGuard(m_enabled, od, price, size, s, theo)) return;
    const OptionValues& v = od->values(0);
    double vega = std::fabs(v.greeks().vega());
    if (!(vega > 0)) return;
    double ref = vegaRef(ctx, od, vega);
    if (!(ref > 0)) return;
    // Dimensionless flow: sign * size * relative vega participation.
    double raw = s * size * (vega / ref);
    m_ema.update(m_signalTime, raw);
}

double VegaFlowSignal::getVegaAdjust(const OptionData* od, const SignalContext& ctx) const {
    (void)od;
    if (!m_enabled) return 0;
    if (!alphaEmaReady(m_ema, ctx.time, m_minSamples, m_warmupSec, m_staleSec)) return 0;
    // P1/§2.4: per-time norm uses the decayed-sum flow RATE (split-invariant);
    // default uses the per-print EMA-mean (legacy calibration).
    const double flow = m_perTimeNorm ? m_ema.getSum() * m_ema.getDecayRate()
                                      : m_ema.getMean();
    m_lastVolShift = clampSym(m_kappa * flow, m_maxVolShift);
    return m_lastVolShift;   // NOT divided by sqrt(maturity): maturity belongs
                             // to the target contract and is applied via its vega.
}

// ============================================================================
// DeltaFlowSignal — option-market delta-flow pressure (unit: underlying ΔF)
// ============================================================================
bool DeltaFlowSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_window = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 120.0;
    m_kappa = cfg->has("kappa") ? cfg->getDouble("kappa") : 0.5;
    m_perTimeNorm = cfg->has("per_time_norm") ? cfg->getBoolean("per_time_norm") : false;
    m_maxPressureBps = cfg->has("max_pressure_bps") ? cfg->getDouble("max_pressure_bps") : 5.0;
    m_deltaRef = cfg->has("delta_ref") ? cfg->getDouble("delta_ref") : 0.5;
    m_minSamples = cfg->has("min_samples") ? cfg->getInt32("min_samples") : 20;
    m_warmupSec = cfg->has("warmup_sec") ? cfg->getDouble("warmup_sec") : 300.0;
    m_staleSec = cfg->has("stale_sec") ? cfg->getDouble("stale_sec") : 300.0;
    if (!(m_deltaRef > 0)) m_deltaRef = 0.5;
    m_ema.setWindow(m_window);
    return true;
}

void DeltaFlowSignal::onTradeTick(const std::string& code, double price, double size,
                                  const OptionData* od) {
    onTradeTick(code, price, size, od, SignalContext{});
}

void DeltaFlowSignal::onTradeTick(const std::string& code, double price, double size,
                                  const OptionData* od, const SignalContext& ctx) {
    (void)code; (void)ctx;
    double s = 0, theo = 0;
    if (!flowGuard(m_enabled, od, price, size, s, theo)) return;
    const OptionValues& v = od->values(0);
    // Dimensionless flow: sign * size * relative delta participation.
    double raw = s * size * (std::fabs(v.greeks().delta()) / m_deltaRef);
    m_ema.update(m_signalTime, raw);
}

double DeltaFlowSignal::getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const {
    (void)od;
    if (!m_enabled) return 0;
    if (!alphaEmaReady(m_ema, ctx.time, m_minSamples, m_warmupSec, m_staleSec)) return 0;
    // P1/§2.4: per-time norm uses the decayed-sum flow RATE (split-invariant).
    const double flow = m_perTimeNorm ? m_ema.getSum() * m_ema.getDecayRate()
                                      : m_ema.getMean();
    m_lastPressureBps = clampSym(m_kappa * flow, m_maxPressureBps);
    double F = ctx.frontForward;
    if (!std::isfinite(F) || F <= 0) return 0;
    return F * m_lastPressureBps * 1e-4;   // underlying ΔF in price units
}

// ============================================================================
// AtmSigSignal — underlying direction forecast (predictor P3, unit: ΔF)
// ============================================================================
bool AtmSigSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_maxPredBps = cfg->has("max_pred_bps") ? cfg->getDouble("max_pred_bps") : 10.0;
    return true;
}

double AtmSigSignal::getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const {
    (void)od;
    if (!m_enabled || !ctx.grid) return 0;
    // P3: consume the strategy-owned DirectionPredictor's forecast slot
    // (bounded bps, horizon-expiring — see OptionGrid::setAtmSigForecast).
    // Without a predictor the slot is empty and this signal contributes
    // nothing, exactly like before P3.
    double atmsigBps = clampSym(ctx.grid->getAtmSigForecast(ctx.time), m_maxPredBps);
    if (atmsigBps == 0) return 0;
    if (!std::isfinite(ctx.frontForward) || ctx.frontForward <= 0) return 0;
    return atmsigBps * ctx.frontForward * 1e-4;   // ΔF price units
}

// ============================================================================
// RollEmaSignal
// ============================================================================
bool RollEmaSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_window = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 120.0;
    m_maxUnderlyingMove = cfg->has("max_underlying_move") ? cfg->getDouble("max_underlying_move") : 10.0;
    m_minSamples = cfg->has("min_samples") ? cfg->getInt32("min_samples") : 20;
    m_warmupSec = cfg->has("warmup_sec") ? cfg->getDouble("warmup_sec") : 300.0;
    m_staleSec = cfg->has("stale_sec") ? cfg->getDouble("stale_sec") : 300.0;
    m_ema.setWindow(m_window);
    return true;
}

void RollEmaSignal::onBatchStart(SignalContext& ctx) {
    if (!m_enabled) return;
    if (ctx.underlyingPrice > 0 && !std::isnan(ctx.frontForward) && ctx.frontForward > 0) {
        double roll = ctx.underlyingPrice - ctx.frontForward;
        m_ema.update(ctx.time, roll);
        m_rollema = m_ema.isOK() ? (roll - m_ema.getMean()) : 0.0;
    }
}

double RollEmaSignal::getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const {
    (void)od;
    if (!m_enabled) return 0;
    if (!alphaEmaReady(m_ema, ctx.time, m_minSamples, m_warmupSec, m_staleSec)) return 0;
    return clampSym(m_rollema, m_maxUnderlyingMove);   // underlying price units
}

// ============================================================================
// FrontFutSkewSignal
// ============================================================================
bool FrontFutSkewSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_window = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 120.0;
    m_maxSkewBps = cfg->has("max_skew_bps") ? cfg->getDouble("max_skew_bps") : 2.0;
    m_minSamples = cfg->has("min_samples") ? cfg->getInt32("min_samples") : 20;
    m_warmupSec = cfg->has("warmup_sec") ? cfg->getDouble("warmup_sec") : 300.0;
    m_staleSec = cfg->has("stale_sec") ? cfg->getDouble("stale_sec") : 300.0;
    m_ema.setWindow(m_window);
    return true;
}

void FrontFutSkewSignal::onBatchStart(SignalContext& ctx) {
    if (!m_enabled || ctx.underlyingPrice <= 0) return;
    m_ema.update(ctx.time, ctx.underlyingPrice);
    m_skew = (m_ema.isOK() && ctx.underlyingPrice > 0)
        ? (ctx.underlyingPrice - m_ema.getMean()) / ctx.underlyingPrice * 1e4
        : 0.0;
}

double FrontFutSkewSignal::getVegaAdjust(const OptionData* od, const SignalContext& ctx) const {
    if (!m_enabled) return 0;
    if (!alphaEmaReady(m_ema, ctx.time, m_minSamples, m_warmupSec, m_staleSec)) return 0;
    // Legacy dimension: bps-of-underlying consumed by the vega channel.
    // Bounded pending a clean re-derivation; do not raise without replay.
    return clampSym(m_skew, m_maxSkewBps) / std::sqrt(mat_adjusted(od));
}

// ============================================================================
// FrontAtmvFlowSignal
// ============================================================================
bool FrontAtmvFlowSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    m_window = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 120.0;
    m_maxVolPts = cfg->has("max_vol_pts") ? cfg->getDouble("max_vol_pts") : 1.0;
    m_minSamples = cfg->has("min_samples") ? cfg->getInt32("min_samples") : 20;
    m_warmupSec = cfg->has("warmup_sec") ? cfg->getDouble("warmup_sec") : 300.0;
    m_staleSec = cfg->has("stale_sec") ? cfg->getDouble("stale_sec") : 300.0;
    m_ema.setWindow(m_window);
    return true;
}

void FrontAtmvFlowSignal::onBatchStart(SignalContext& ctx) {
    if (!m_enabled || ctx.frontAtmVol <= 0) return;
    m_ema.update(ctx.time, ctx.frontAtmVol);
    m_flow = m_ema.isOK() ? (ctx.frontAtmVol - m_ema.getMean()) * 100.0 : 0.0;
}

double FrontAtmvFlowSignal::getVegaAdjust(const OptionData* od, const SignalContext& ctx) const {
    if (!m_enabled) return 0;
    if (!alphaEmaReady(m_ema, ctx.time, m_minSamples, m_warmupSec, m_staleSec)) return 0;
    return clampSym(m_flow, m_maxVolPts) / std::sqrt(mat_adjusted(od));
}

// ============================================================================
// ForwardSpreadSignal - syntheticForward vs underlyingPrice spread signal
// ============================================================================
bool ForwardSpreadSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_weight = cfg->getDouble("weight");
    return true;
}

double ForwardSpreadSignal::getDeltaAdjust(const OptionData* od, const SignalContext& ctx) const {
    (void)ctx;
    if (!m_enabled || !od) return 0;
    auto ed = od->getExpiryData();
    if (!ed || !ed->isForwardReady()) return 0;
    auto& ema = ed->emaForwardSpread();
    if (!ema.isOK()) return 0;
    // signal = forwardSpread - EMA(forwardSpread)
    // forwardSpread = syntheticForward - underlyingPrice
    // Positive: option market implies forward above mean -> bullish -> delta positive
    // Negative: option market implies forward below mean -> bearish -> delta negative
    return ed->getForwardSpread() - ema.getMean();
}

// ============================================================================
// Registration
// ============================================================================
REGISTER_ALPHA_SIGNAL("VegaFlow", VegaFlowSignal)
REGISTER_ALPHA_SIGNAL("DeltaFlow", DeltaFlowSignal)
REGISTER_ALPHA_SIGNAL("AtmSig", AtmSigSignal)
REGISTER_ALPHA_SIGNAL("RollEma", RollEmaSignal)
REGISTER_ALPHA_SIGNAL("FrontFutSkew", FrontFutSkewSignal)
REGISTER_ALPHA_SIGNAL("FrontAtmvFlow", FrontAtmvFlowSignal)
REGISTER_ALPHA_SIGNAL("ForwardSpread", ForwardSpreadSignal)

} // namespace wt_option
