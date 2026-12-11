#include "LinearComboDirectionPredictor.h"
#include "WTSVariant.hpp"
#include "WTSLogger.h"
#include <cmath>

USING_NS_WTP;

namespace wt_option {

bool LinearComboDirectionPredictor::init(wtp::WTSVariant* cfg)
{
    return initImpl(cfg, /*strict=*/false);
}

bool LinearComboDirectionPredictor::initStrict(wtp::WTSVariant* cfg)
{
    return initImpl(cfg, /*strict=*/true);
}

bool LinearComboDirectionPredictor::initImpl(wtp::WTSVariant* cfg, bool strict)
{
    auto fail = [strict](const std::string& msg) -> bool {
        if (strict)
            WTSLogger::log_by_cat("om_signal", LL_ERROR, "linear_model strict: {}", msg);
        else
            WTSLogger::log_by_cat("om_signal", LL_WARN, "linear_combo: {}", msg);
        return false;
    };
    auto finite = [](double v) { return std::isfinite(v); };

    if (cfg) {
        m_biasBps      = cfg->has("bias_bps")        ? cfg->getDouble("bias_bps")        : 0.0;
        m_outputEmaSec = cfg->has("output_ema_sec")  ? cfg->getDouble("output_ema_sec")  : 20.0;
        m_noiseFloorBps= cfg->has("noise_floor_bps") ? cfg->getDouble("noise_floor_bps") : 1.0;
        m_minConf      = cfg->has("min_confidence")  ? cfg->getDouble("min_confidence")  : 0.6;
        m_minSigBps    = cfg->has("min_signal_bps")  ? cfg->getDouble("min_signal_bps")  : 1.0;
        m_maxAbsBps    = cfg->has("max_abs_bps")     ? cfg->getDouble("max_abs_bps")     : 5.0;
        m_warmupSec    = cfg->has("warmup_sec")      ? cfg->getDouble("warmup_sec")      : 300.0;
        m_minSamples   = cfg->has("min_samples")     ? cfg->getInt32("min_samples")      : 50;
        m_staleSec     = cfg->has("stale_sec")       ? cfg->getDouble("stale_sec")       : 10.0;
        m_horizonSec   = cfg->has("horizon_sec")     ? cfg->getDouble("horizon_sec")     : 30.0;

        // T4.4: runtime gates must be finite and in range when present.
        if (cfg->has("bias_bps") && !finite(m_biasBps))
            return fail("bias_bps is not finite");
        if (cfg->has("min_confidence")
            && (!finite(m_minConf) || m_minConf < 0.0 || m_minConf > 1.0))
            return fail("min_confidence must be finite within [0,1]");
        if (cfg->has("max_abs_bps") && (!finite(m_maxAbsBps) || m_maxAbsBps <= 0.0))
            return fail("max_abs_bps must be finite > 0");
        if (cfg->has("min_signal_bps") && (!finite(m_minSigBps) || m_minSigBps < 0.0))
            return fail("min_signal_bps must be finite >= 0");
        if (cfg->has("noise_floor_bps") && (!finite(m_noiseFloorBps) || m_noiseFloorBps < 0.0))
            return fail("noise_floor_bps must be finite >= 0");
        if (cfg->has("output_ema_sec") && (!finite(m_outputEmaSec) || m_outputEmaSec <= 0.0))
            return fail("output_ema_sec must be finite > 0");
        if (cfg->has("stale_sec") && (!finite(m_staleSec) || m_staleSec <= 0.0))
            return fail("stale_sec must be finite > 0");
        if (cfg->has("horizon_sec") && (!finite(m_horizonSec) || m_horizonSec <= 0.0))
            return fail("horizon_sec must be finite > 0");
        if (cfg->has("warmup_sec") && (!finite(m_warmupSec) || m_warmupSec < 0.0))
            return fail("warmup_sec must be finite >= 0");

        if (WTSVariant* arr = cfg->get("factors")) {
            if (arr->isArray()) {
                for (uint32_t i = 0; i < arr->size(); ++i) {
                    WTSVariant* f = arr->get(i);
                    if (!f) continue;
                    Factor fac;
                    fac.type     = f->has("type")       ? f->getCString("type")    : "ema_slope_bps";
                    fac.weight   = f->has("weight")     ? f->getDouble("weight")   : 1.0;
                    fac.scaleBps = f->has("scale_bps")  ? f->getDouble("scale_bps"): 5.0;
                    fac.clipAbs  = f->has("clip_abs")   ? f->getDouble("clip_abs") : 3.0;
                    const double fastSec = f->has("fast_sec") ? f->getDouble("fast_sec") : 20.0;
                    if (strict) {
                        // T4.4: no silent substitution of invalid numerics,
                        // no skipped factors — a bad model file must FAIL.
                        if (!finite(fac.weight))
                            return fail("factor " + std::to_string(i) + " weight not finite");
                        if (!f->has("scale_bps") || !finite(fac.scaleBps) || fac.scaleBps <= 0.0)
                            return fail("factor " + std::to_string(i)
                                + " (" + fac.type + ") scale_bps missing/non-finite/<=0");
                        if (!f->has("clip_abs") || !finite(fac.clipAbs) || fac.clipAbs <= 0.0)
                            return fail("factor " + std::to_string(i)
                                + " (" + fac.type + ") clip_abs missing/non-finite/<=0");
                        if (!f->has("fast_sec") || !finite(fastSec) || fastSec <= 0.01)
                            return fail("factor " + std::to_string(i)
                                + " (" + fac.type + ") fast_sec missing/non-finite/<=0.01");
                        if (fac.type != "ema_slope_bps" && fac.type != "vol_change_bps")
                            return fail("factor " + std::to_string(i)
                                + " unknown type '" + fac.type + "' (no silent skip)");
                    } else {
                        if (fac.scaleBps <= 0) fac.scaleBps = 5.0;
                        if (fac.clipAbs <= 0) fac.clipAbs = 3.0;
                        if (fastSec <= 0.01) { WTSLogger::log_by_cat("om_signal", LL_WARN,
                            "linear_combo factor {} invalid fast_sec — skipped", fac.type); continue; }
                        if (fac.type != "ema_slope_bps" && fac.type != "vol_change_bps") {
                            WTSLogger::log_by_cat("om_signal", LL_WARN,
                                "linear_combo unknown factor type '{}' — skipped", fac.type); continue; }
                    }
                    fac.fast.setWindow(fastSec);
                    fac.slow.setWindow(fastSec * 4.0);
                    m_factors.push_back(std::move(fac));
                }
            } else if (strict) {
                return fail("params.factors must be an array");
            }
        } else if (strict) {
            return fail("params.factors missing — refusing to auto-fill a default factor");
        }
    }
    if (m_factors.empty()) {
        if (strict)
            return fail("no valid factors — refusing to auto-fill a default factor");
        Factor def;
        def.fast.setWindow(20.0);
        def.slow.setWindow(80.0);
        m_factors.push_back(std::move(def));
    }
    if (m_outputEmaSec <= 0) m_outputEmaSec = 20.0;
    if (m_noiseFloorBps <= 0) m_noiseFloorBps = 1.0;
    m_predEma.setWindow(m_outputEmaSec);
    m_absEma.setWindow(m_outputEmaSec);
    return true;
}

void LinearComboDirectionPredictor::onUnderlyingTick(double nowSec, double price)
{
    if (!(price > 0)) return;
    for (auto& fac : m_factors) {
        fac.fast.update(nowSec, price);
        fac.slow.update(nowSec, price);
        fac.lastSec = nowSec;
    }
    m_lastTickSec = nowSec;
    ++m_ticks;

    // Compute normalized dot-product prediction (BaseModel::predict analog).
    double raw = m_biasBps;
    bool anyReady = false;
    for (const auto& fac : m_factors) {
        if (!fac.fast.isOK() || !fac.slow.isOK()) continue;
        const double fastMean = fac.fast.getMean();
        const double slowMean = fac.slow.getMean();
        if (!(slowMean > 0)) continue;
        double feat = 0.0;
        if (fac.type == "ema_slope_bps") {
            feat = (fastMean - slowMean) / slowMean * 1e4;
        } else {   // vol_change_bps: fast-vs-slow return dispersion shift
            const double r = (fastMean - slowMean) / slowMean * 1e4;
            feat = std::fabs(r) * 0.5;   // bounded magnitude feature
        }
        double x = std::min(std::max(feat, -fac.clipAbs), fac.clipAbs) / fac.scaleBps;
        raw += fac.weight * x;
        anyReady = true;
    }
    if (anyReady) {
        m_predEma.update(nowSec, raw);
        m_absEma.update(nowSec, std::fabs(raw));
    }
}

DirectionForecast LinearComboDirectionPredictor::forecast(double nowSec) const
{
    DirectionForecast fc;
    fc.horizon_sec = m_horizonSec;
    if (!m_predEma.isOK()) return fc;
    if (m_minSamples > 0 && m_ticks < m_minSamples) return fc;
    if (m_warmupSec > 0 && m_factors[0].fast.getSpanSec() < m_warmupSec) return fc;
    if (m_staleSec > 0) {
        double dt = nowSec - m_lastTickSec;
        if (dt < -43200.0) dt += 86400.0;
        if (dt > m_staleSec) return fc;
    }
    fc.ready = true;

    const double pred = m_predEma.getMean();
    double conf = std::fabs(pred) / std::max(m_absEma.getMean(), m_noiseFloorBps);
    conf = std::min(std::max(conf, 0.0), 1.0);
    if (std::fabs(pred) < m_minSigBps) conf = 0.0;
    fc.confidence = conf;
    if (conf < m_minConf) return fc;

    fc.expected_move_bps = std::min(std::max(pred, -m_maxAbsBps), m_maxAbsBps);
    return fc;
}

} // namespace wt_option
