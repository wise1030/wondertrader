#include "DirectionPredictor.h"
#include "LinearComboDirectionPredictor.h"
#include "LinearModelDirectionPredictor.h"
#include "WTSVariant.hpp"
#include "data/OptionValues.h"
#include <cmath>
#include <map>

namespace wt_option {

// ============================================================================
// EmaSlopeDirectionPredictor — "ema_slope"
// ============================================================================
// Signal: drift = (EMA_fast - EMA_slow) / EMA_slow, in bps of the underlying.
// The instantaneous drift is itself EMA-smoothed (driftEma); its noise scale
// is the mean absolute deviation of the drift series.  Forecast magnitude is
// the smoothed drift, hard-bounded by max_abs_bps; confidence is the ratio of
// signal to noise, gated by min_confidence and min_signal_bps so quiet /
// choppy markets produce a zero forecast instead of a coin-flip.
//
// All inputs are underlying prices only — no option theo, no quote center,
// no own orders (anti-feedback §8.3).
class EmaSlopeDirectionPredictor : public DirectionPredictor {
public:
    const std::string& getName() const override { return m_name; }

    bool init(wtp::WTSVariant* cfg) override {
        if (!cfg) return true;
        m_fastSec     = cfg->has("fast_sec")        ? cfg->getDouble("fast_sec")        : 20.0;
        m_warmupSec   = cfg->has("warmup_sec")      ? cfg->getDouble("warmup_sec")      : 300.0;
        m_minSamples  = cfg->has("min_samples")     ? cfg->getInt32("min_samples")      : 50;
        m_maxAbsBps   = cfg->has("max_abs_bps")     ? cfg->getDouble("max_abs_bps")     : 5.0;
        m_minConf     = cfg->has("min_confidence")  ? cfg->getDouble("min_confidence")  : 0.6;
        m_minSigBps   = cfg->has("min_signal_bps")  ? cfg->getDouble("min_signal_bps")  : 1.0;
        m_noiseFloor  = cfg->has("noise_floor_bps") ? cfg->getDouble("noise_floor_bps") : 1.0;
        m_staleSec    = cfg->has("stale_sec")       ? cfg->getDouble("stale_sec")       : 10.0;
        m_horizonSec  = cfg->has("horizon_sec")     ? cfg->getDouble("horizon_sec")     : 30.0;
        if (!(m_fastSec > 0.01)) m_fastSec = 20.0;
        if (!(m_noiseFloor > 0))  m_noiseFloor = 1.0;
        m_priceFast.setWindow(m_fastSec);
        m_priceSlow.setWindow(m_fastSec * 4.0);   // slow = 4x fast by default
        m_driftEma.setWindow(m_fastSec);
        // Trend-efficiency companion: EMA of |drift|.  confidence =
        // |EMA(drift)| / EMA(|drift|) — ≈1 in a sustained trend, ≈0 in
        // zero-mean noise.  Unlike a deviation-from-EMA estimator this has
        // no rate-of-change bias that would cap a clean trend at ~0.5.
        m_driftAbs.setWindow(m_fastSec);
        return true;
    }

    void onUnderlyingTick(double nowSec, double price) override {
        if (!(price > 0)) return;
        m_priceFast.update(nowSec, price);
        m_priceSlow.update(nowSec, price);

        const double fastMean = m_priceFast.getMean();
        const double slowMean = m_priceSlow.getMean();
        if (m_priceSlow.isOK() && slowMean > 0 && m_priceFast.isOK()) {
            const double drift = (fastMean - slowMean) / slowMean * 1e4;   // bps
            m_driftEma.update(nowSec, drift);
            m_driftAbs.update(nowSec, std::fabs(drift));
        }
        m_lastTickSec = nowSec;
        m_ticks++;
    }

    DirectionForecast forecast(double nowSec) const override {
        DirectionForecast fc;
        fc.horizon_sec = m_horizonSec;
        fc.ready = isReady(nowSec);
        if (!fc.ready) return fc;   // expected_move_bps stays 0

        const double driftMean = m_driftEma.getMean();   // smoothed drift, bps
        // Trend efficiency: |mean(drift)| / mean(|drift|) in [0,1].
        double conf = std::fabs(driftMean)
            / std::max(m_driftAbs.getMean(), m_noiseFloor);
        conf = std::min(std::max(conf, 0.0), 1.0);
        // Magnitude gate: a sub-min_signal drift is not a tradable forecast
        // regardless of its efficiency ratio (quiet market).
        if (std::fabs(driftMean) < m_minSigBps) conf = 0.0;
        fc.confidence = conf;
        if (conf < m_minConf) { fc.expected_move_bps = 0.0; return fc; }

        fc.expected_move_bps =
            std::min(std::max(driftMean, -m_maxAbsBps), m_maxAbsBps);
        return fc;
    }

private:
    bool isReady(double nowSec) const {
        if (!m_driftEma.isOK()) return false;
        if (m_minSamples > 0 && m_ticks < static_cast<int32_t>(m_minSamples)) return false;
        if (m_warmupSec > 0 && m_priceFast.getSpanSec() < m_warmupSec) return false;
        if (m_staleSec > 0) {
            double dt = nowSec - m_lastTickSec;
            if (dt < -43200.0) dt += 86400.0;   // midnight rollover
            if (dt > m_staleSec) return false;
        }
        return true;
    }

public:
    /// Ops/diag: smoothed drift and noise scale (EMA of |drift|), bps.
    double diagSignalBps() const override { return m_driftEma.isOK() ? m_driftEma.getMean() : 0.0; }
    double diagNoiseBps()  const override { return m_driftAbs.isOK() ? m_driftAbs.getMean() : 0.0; }

    std::string m_name = "ema_slope";
    EMAFilter m_priceFast;
    EMAFilter m_priceSlow;
    EMAFilter m_driftEma;
    EMAFilter m_driftAbs;
    double m_fastSec = 20.0;
    double m_warmupSec = 300.0;
    int32_t m_minSamples = 50;
    double m_maxAbsBps = 5.0;
    double m_minConf = 0.6;
    double m_minSigBps = 1.0;
    double m_noiseFloor = 1.0;
    double m_staleSec = 10.0;
    double m_horizonSec = 30.0;
    double m_lastTickSec = 0.0;
    int32_t m_ticks = 0;
};

// ============================================================================
// Extensible predictor registry (2026-12-10)
// ============================================================================
static std::map<std::string, DirectionPredictor::Creator>& predictorRegistry() {
    static std::map<std::string, DirectionPredictor::Creator> reg;
    return reg;
}

void DirectionPredictor::registerType(const std::string& type, Creator creator) {
    predictorRegistry()[type] = std::move(creator);
}

std::shared_ptr<DirectionPredictor> DirectionPredictor::create(const std::string& type) {
    auto& reg = predictorRegistry();
    auto it = reg.find(type);
    if (it != reg.end()) return it->second();
    if (type == "ema_slope") return std::make_shared<EmaSlopeDirectionPredictor>();
    if (type == "linear_combo") return std::make_shared<LinearComboDirectionPredictor>();
    if (type == "linear_model") return std::make_shared<LinearModelDirectionPredictor>();
    return nullptr;
}

DirectionPredictorPtr createDirectionPredictor(const std::string& type) {
    return DirectionPredictor::create(type);
}

} // namespace wt_option
