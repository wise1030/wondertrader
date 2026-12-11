#include "LinearModelDirectionPredictor.h"
#include "../ComponentSchemas.h"
#include "../Sha256.h"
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
        WTSVariant* f = WTSVariant::createObject();
        f->append("type", ftype.c_str());
        f->append("fast_sec", s->has("fast_sec") ? s->getDouble("fast_sec") : 20.0);
        f->append("scale_bps", s->has("scale_bps") ? s->getDouble("scale_bps") : 5.0);
        f->append("clip_abs", s->has("clip_abs") ? s->getDouble("clip_abs") : 3.0);
        f->append("weight", weights->get(i)->asDouble());
        factors->append(f);
    }
    if (ok) {
        eff->append("factors", factors);   // eff owns factors after append
        ok = LinearComboDirectionPredictor::init(eff);
    } else {
        factors->release();
    }

    if (ok) {
        // T4.5 (remediation): model artifact audit trail — absolute path +
        // SHA256 content fingerprint + declared version, so a live process
        // can be tied to the exact model file it loaded.
        std::string absPath = path;
        std::string sha = Sha256::hexOfFile(path.c_str());
        try {
            absPath = std::filesystem::absolute(path).lexically_normal().string();
        } catch (...) { /* relative path stays */ }
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "linear_model loaded '{}' [sha256={} version={}] ({} factors, weights matched)",
            absPath, sha.empty() ? "UNAVAILABLE" : sha, version, signal->size());
    }
    eff->release();   // releases owned children (incl. factors)
    mf->release();
    return ok;
}

} // namespace wt_option
