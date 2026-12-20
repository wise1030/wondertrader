#include "LinearModelDirectionPredictor.h"
#include "config/ComponentSchemas.h"
#include "core/Sha256.h"
#include "WTSVariant.hpp"
#include "WTSCfgLoader.h"
#include "WTSLogger.h"

#include <filesystem>

USING_NS_WTP;

namespace wt_option {

bool LinearModelDirectionPredictor::init(wtp::WTSVariant* cfg)
{
    if (!cfg || !cfg->has("model_file")) {
        WTSLogger::log_by_cat("om_signal", LL_ERROR,
            "linear_model requires params.model_file — refusing to load");
        return false;
    }
    const std::string path = cfg->getCString("model_file");
    WTSVariant* mf = WTSCfgLoader::load_from_file(path);
    if (!mf || !mf->isObject()) {
        WTSLogger::log_by_cat("om_signal", LL_ERROR,
            "linear_model failed to load model file '{}'", path);
        if (mf) mf->release();
        return false;
    }

    const int32_t version = mf->has("version") ? mf->getInt32("version") : 0;
    WTSVariant* weights = mf->get("weights");
    WTSVariant* signal  = mf->get("signal");
    WTSVariant* desc    = mf->get("desc");
    const bool valid =
        version == 1 && weights && weights->isArray() && signal && signal->isArray()
        && weights->size() > 0 && weights->size() == signal->size()
        && (!desc || (desc->isArray() && desc->size() == weights->size()));

    if (!valid) {
        WTSLogger::log_by_cat("om_signal", LL_ERROR,
            "linear_model '{}' schema mismatch: need version=1 and "
            "weights.size()==signal.size() (==desc.size() when present)", path);
        mf->release();
        return false;
    }

    // T4.4 (remediation): the model file carries ONLY the model spec —
    // version/weights/signal/desc/bias_bps/output_ema_sec. Any other key
    // (e.g. a runtime gate like min_confidence, which is IGNORED here) is a
    // hard error: a silently-ignored key is exactly the D3/D5 drift class.
    {
        static const char* allowed[] = {"version", "weights", "signal", "desc",
                                        "bias_bps", "output_ema_sec"};
        for (const auto& name : mf->memberNames()) {
            bool known = false;
            for (const char* k : allowed)
                if (name == k) { known = true; break; }
            if (!known) {
                WTSLogger::log_by_cat("om_signal", LL_ERROR,
                    "linear_model '{}': unknown model-file key '{}' (runtime gates "
                    "belong in predictor params, not the model file)", path, name);
                mf->release();
                return false;
            }
        }
    }

    // Build the effective params node: model-file factors+weights+bias/ema,
    // runtime gates from main config.
    WTSVariant* eff = WTSVariant::createObject();
    for (const char* gate : {"max_abs_bps", "min_confidence", "min_signal_bps",
                             "noise_floor_bps", "warmup_sec", "stale_sec",
                             "horizon_sec"}) {
        if (cfg->has(gate)) eff->append(gate, cfg->getDouble(gate));
    }
    if (cfg->has("min_samples"))
        eff->append("min_samples", cfg->getInt32("min_samples"));
    eff->append("bias_bps", mf->has("bias_bps") ? mf->getDouble("bias_bps") : 0.0);
    eff->append("output_ema_sec",
                mf->has("output_ema_sec") ? mf->getDouble("output_ema_sec") : 20.0);

    WTSVariant* factors = WTSVariant::createArray();
    bool ok = true;
    for (uint32_t i = 0; i < signal->size(); ++i) {
        WTSVariant* s = signal->get(i);
        const std::string ftype = s && s->has("type") ? s->getCString("type") : "";
        if (ftype != "ema_slope_bps" && ftype != "vol_change_bps") {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': signal[{}] unknown type '{}'", path, i, ftype);
            ok = false;
            break;
        }
        // T4.4 (remediation): the model file is the factor spec — a missing
        // or invalid scale_bps/clip_abs/fast_sec is a hard error, NOT a
        // silent default (previously 5.0/3.0/20.0 were quietly substituted).
        const double fastSec = s->has("fast_sec") ? s->getDouble("fast_sec") : 0.0;
        const double scaleBps = s->has("scale_bps") ? s->getDouble("scale_bps") : 0.0;
        const double clipAbs = s->has("clip_abs") ? s->getDouble("clip_abs") : 0.0;
        const double weight = weights->get(i)->asDouble();
        if (!s->has("fast_sec") || !std::isfinite(fastSec) || fastSec <= 0.01) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': signal[{}] ({}) fast_sec missing/non-finite/<=0.01",
                path, i, ftype);
            ok = false; break;
        }
        if (!s->has("scale_bps") || !std::isfinite(scaleBps) || scaleBps <= 0.0) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': signal[{}] ({}) scale_bps missing/non-finite/<=0",
                path, i, ftype);
            ok = false; break;
        }
        if (!s->has("clip_abs") || !std::isfinite(clipAbs) || clipAbs <= 0.0) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': signal[{}] ({}) clip_abs missing/non-finite/<=0",
                path, i, ftype);
            ok = false; break;
        }
        if (!std::isfinite(weight)) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': weights[{}] not finite", path, i);
            ok = false; break;
        }
        WTSVariant* f = WTSVariant::createObject();
        f->append("type", ftype.c_str());
        f->append("fast_sec", fastSec);
        f->append("scale_bps", scaleBps);
        f->append("clip_abs", clipAbs);
        f->append("weight", weight);
        factors->append(f);
    }
    // T4.4: runtime gates from the main config must be finite/in-range —
    // checked by LinearComboDirectionPredictor::initStrict below.
    if (ok) {
        eff->append("factors", factors);   // eff owns factors after append
        ok = LinearComboDirectionPredictor::initStrict(eff);
        // T4.4: second check — materialized factor count must equal the
        // weights count (a strict-init drop or a wrapper bug must not pass).
        if (ok && factors->size() != weights->size()) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "linear_model '{}': materialized factor count {} != weights count {}",
                path, factors->size(), weights->size());
            ok = false;
        }
    } else {
        factors->release();
    }

    if (ok) {
        // T4.5 (remediation): model artifact audit trail — absolute path +
        // SHA256 content fingerprint + declared version, so a live process
        // can be tied to the exact model file it loaded. Logs the ACTUAL
        // materialized factor count (not the raw signal array size).
        std::string absPath = path;
        std::string sha = Sha256::hexOfFile(path.c_str());
        try {
            absPath = std::filesystem::absolute(path).lexically_normal().string();
        } catch (...) { /* relative path stays */ }
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "linear_model loaded '{}' [sha256={} version={}] ({} factors, weights matched)",
            absPath, sha.empty() ? "UNAVAILABLE" : sha, version, factors->size());
    }
    eff->release();   // releases owned children (incl. factors)
    mf->release();
    return ok;
}

} // namespace wt_option
