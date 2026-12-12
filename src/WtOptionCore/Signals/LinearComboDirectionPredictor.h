/*!
 * \file LinearComboDirectionPredictor.h
 * \brief Config-driven multi-factor linear direction model ("linear_combo").
 *
 * Borrows the good part of quantbox's BaseModel::predict(SigNormal_t)
 * (TargetWeights.h:42) — normalized factor vector → dot-product model →
 * bounded prediction — WITHOUT Lua/script reflection or static globals.
 *
 * Config (predictor.underlying_direction: { type: "linear_combo", params: {...} }):
 *   factors: [
 *     { type: "ema_slope_bps", fast_sec: 20, weight: 1.0, scale_bps: 5.0, clip_abs: 3.0 },
 *     { type: "vol_change_bps", fast_sec: 20, weight: 0.0, scale_bps: 10.0, clip_abs: 5.0 }
 *   ]
 *
 * Factor semantics (Ch.19 #6, finalized 2026-12-11):
 *   - ema_slope_bps:  (EMA_fast - EMA_slow) / EMA_slow * 1e4  (signed trend)
 *   - vol_change_bps: std(r_1s, fast) - std(r_1s, slow), in bps of 1-second
 *     log-return std.  r_1s is sampled once per 1-second bucket (last price
 *     in bucket; multi-second gaps use r / sqrt(dt) and reset history when
 *     dt > slow window).  Slow window = 4 × fast_sec.  Positive = volatility
 *     expanding vs recent norm; steady drift has std ≈ 0 (no collinearity
 *     with ema_slope_bps).
 *   bias_bps: 0.0
 *   output_ema_sec: 20.0       // smooths the dot-product prediction
 *   noise_floor_bps: 1.0
 *   min_confidence: 0.6        // |pred| / max(mean|pred|, floor) gate
 *   min_signal_bps: 1.0
 *   max_abs_bps: 5.0
 *   warmup_sec / min_samples / stale_sec / horizon_sec: same semantics as ema_slope
 *
 * Anti-feedback (§8.3): consumes underlying prices only — never option theo,
 * our quote center, or own orders.
 */
#pragma once

#include "DirectionPredictor.h"
#include <cstdint>
#include <string>
#include <vector>

namespace wt_option {

class LinearComboDirectionPredictor : public DirectionPredictor {
public:
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant* cfg) override;
    /// T4.4 (remediation): strict validation path used by `linear_model` —
    /// unknown factor types, missing/invalid scale_bps|clip_abs|weight,
    /// non-finite gates and an empty factor list are hard ERRORS (no silent
    /// clamping to defaults, no auto-added default factor, no skipped
    /// factors). `init()` keeps the tolerant legacy behavior for the direct
    /// `linear_combo` config path.
    bool initStrict(wtp::WTSVariant* cfg);
    void onUnderlyingTick(double nowSec, double price) override;
    DirectionForecast forecast(double nowSec) const override;
    double diagSignalBps() const override { return m_predEma.isOK() ? m_predEma.getMean() : 0.0; }
    double diagNoiseBps() const override { return m_absEma.isOK() ? m_absEma.getMean() : 0.0; }

private:
    bool initImpl(wtp::WTSVariant* cfg, bool strict);

    struct Factor {
        std::string type = "ema_slope_bps";
        double weight = 1.0;
        double scaleBps = 5.0;
        double clipAbs = 3.0;
        EMAFilter fast;
        EMAFilter slow;
        double lastSec = 0.0;
        // Ch.19 #6: 1s-bucket log-return ring (capacity = slowRetCap) with
        // chronological prefix sums.  Prefix sums are rebuilt once per 1s
        // bucket push so fast/slow windowStd queries are O(1) per tick.
        std::vector<double> retBuf;
        std::vector<long double> retPrefix;
        std::vector<long double> retPrefixSq;
        size_t retHead = 0;
        int retCount = 0;
        uint64_t retBucket = 0;
        double retLogPx = 0.0;
        int fastRetCap = 5;
        int slowRetCap = 20;
    };

    static void updateReturnVol(Factor& fac, double nowSec, double price);
    static bool windowStd(const Factor& fac, int n, double& sd);

    std::vector<Factor> m_factors;
    EMAFilter m_predEma;
    EMAFilter m_absEma;

    std::string m_name = "linear_combo";
    double m_biasBps = 0.0;
    double m_outputEmaSec = 20.0;
    double m_noiseFloorBps = 1.0;
    double m_minConf = 0.6;
    double m_minSigBps = 1.0;
    double m_maxAbsBps = 5.0;
    double m_warmupSec = 300.0;
    int32_t m_minSamples = 50;
    double m_staleSec = 10.0;
    double m_horizonSec = 30.0;
    double m_lastTickSec = 0.0;
    int32_t m_ticks = 0;
};

} // namespace wt_option
