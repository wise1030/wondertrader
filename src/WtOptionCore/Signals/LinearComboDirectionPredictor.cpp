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
                    fac.fastRetCap = std::max(2, static_cast<int>(std::lround(fastSec)));
                    fac.slowRetCap = std::max(fac.fastRetCap + 1,
                                              static_cast<int>(std::lround(fastSec * 4.0)));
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
        if (fac.type == "vol_change_bps")
            updateReturnVol(fac, nowSec, price);   // Ch.19 #6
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
        } else {   // Ch.19 #6: vol_change_bps = std(r_1s, fast) - std(r_1s, slow) [bps]
            double sdFast = 0.0, sdSlow = 0.0;
            const int needFast = std::min<int>(m_minSamples, fac.fastRetCap);
            const int needSlow = std::max(needFast + 1,
                                          std::min<int>(m_minSamples, fac.slowRetCap));
            if (!windowStd(fac, needFast, sdFast) ||
                !windowStd(fac, needSlow, sdSlow))
                continue;   // not enough 1s returns yet — no fabricated feature
            feat = (sdFast - sdSlow) * 1e4;   // per-1s log-return std diff, bps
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

// Ch.19 #6: 1-second bucket log-return sampler. Last price in each bucket is
// kept; consecutive buckets produce r / sqrt(dt); a gap longer than the slow
// window clears stale return history.
void LinearComboDirectionPredictor::updateReturnVol(Factor& fac, double nowSec, double price)
{
    if (!std::isfinite(nowSec) || !(price > 0)) return;
    const size_t cap = static_cast<size_t>(std::max(1, fac.slowRetCap));
    if (fac.retBuf.size() != cap) {
        fac.retBuf.assign(cap, 0.0);
        fac.retPrefix.assign(cap + 1, 0.0L);
        fac.retPrefixSq.assign(cap + 1, 0.0L);
        fac.retHead = 0;
        fac.retCount = 0;
    }

    const uint64_t bucket = static_cast<uint64_t>(std::floor(nowSec));
    const double lp = std::log(price);
    if (fac.retBucket == 0) {
        fac.retBucket = bucket;
        fac.retLogPx = lp;
        return;
    }
    if (bucket <= fac.retBucket) {
        fac.retLogPx = lp;   // same 1s bucket: last price wins
        return;
    }
    const double dt = static_cast<double>(bucket - fac.retBucket);
    if (dt > static_cast<double>(fac.slowRetCap)) {
        fac.retCount = 0;    // stale history — restart window
        fac.retHead = 0;
    }
    const double r = (lp - fac.retLogPx) / std::sqrt(dt);
    fac.retBuf[fac.retHead] = r;
    fac.retHead = (fac.retHead + 1) % cap;
    if (fac.retCount < static_cast<int>(cap))
        ++fac.retCount;

    // Rebuild chronological prefix sums once per 1s bucket push (amortized
    // once/second/factor) so every tick's fast+slow std queries are O(1).
    const size_t oldest = (fac.retCount == static_cast<int>(cap)) ? fac.retHead : 0;
    long double sum = 0.0L, sumSq = 0.0L;
    fac.retPrefix[0] = 0.0L;
    fac.retPrefixSq[0] = 0.0L;
    for (int i = 0; i < fac.retCount; ++i) {
        const long double v = static_cast<long double>(fac.retBuf[(oldest + i) % cap]);
        sum += v;
        sumSq += v * v;
        fac.retPrefix[i + 1] = sum;
        fac.retPrefixSq[i + 1] = sumSq;
    }
    fac.retBucket = bucket;
    fac.retLogPx = lp;
}

bool LinearComboDirectionPredictor::windowStd(const Factor& fac, int n, double& sd)
{
    if (n < 2 || fac.retCount < n) return false;
    // Most recent n samples correspond to prefix range [retCount - n, retCount).
    const size_t hi = static_cast<size_t>(fac.retCount);
    const size_t lo = hi - static_cast<size_t>(n);
    const long double sum = fac.retPrefix[hi] - fac.retPrefix[lo];
    const long double sumSq = fac.retPrefixSq[hi] - fac.retPrefixSq[lo];
    const long double mean = sum / n;
    long double var = (sumSq - static_cast<long double>(n) * mean * mean)
                    / static_cast<long double>(n - 1);
    if (var < 0.0L) var = 0.0L;   // cancellation floor for near-constant series
    const double out = static_cast<double>(std::sqrt(var));
    if (!std::isfinite(out)) return false;
    sd = out;
    return true;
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
