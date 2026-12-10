#include "ScannerConfigLoader.h"
#include "../ComponentSchemas.h"
#include "WTSLogger.h"

namespace wt_option {

ScannerConfig parseScannerConfig(WTSVariant* sCfg, ParseDiagnostics& diag)
{
    ScannerConfig config;
    if (!sCfg) return config;

    std::string type = sCfg->getCString("type");
    config.name = sCfg->has("name") ? sCfg->getCString("name") : type;
    config.enabled = sCfg->has("enable") ? sCfg->getBoolean("enable") : true;
    config.priority = sCfg->has("priority") ? sCfg->getInt32("priority") : 0;
    config.min_edge = sCfg->has("min_edge") ? sCfg->getDouble("min_edge") : 0.5;
    config.delta_min = sCfg->has("delta_min") ? sCfg->getDouble("delta_min") : 0.1;
    config.delta_max = sCfg->has("delta_max") ? sCfg->getDouble("delta_max") : 0.9;
    config.max_spread = sCfg->has("max_spread") ? sCfg->getDouble("max_spread") : 10.0;
    config.min_size = sCfg->has("min_size") ? sCfg->getInt32("min_size") : 1;

    const bool isGarch = (type == "GarchScanner");
    if (isGarch) {
        config.garch_omega = sCfg->has("garch_omega") ? sCfg->getDouble("garch_omega") : 1e-10;
        config.garch_alpha = sCfg->has("garch_alpha") ? sCfg->getDouble("garch_alpha") : 0.08;
        config.garch_beta = sCfg->has("garch_beta") ? sCfg->getDouble("garch_beta") : 0.90;
        config.warmup_returns = sCfg->has("warmup_returns") ? sCfg->getInt32("warmup_returns") : 50;
        config.annualization_factor = sCfg->has("annualization_factor") ? sCfg->getDouble("annualization_factor") : 60480.0;
    }

    const std::string path = "scanners." + (config.name.empty() ? type : config.name);
    checkUnknownKeys(sCfg, path, schema::scannerCommon(), diag);

    if (!isGarch) {
        for (const char* gk : {"garch_omega", "garch_alpha", "garch_beta",
                               "warmup_returns", "annualization_factor"}) {
            if (sCfg->has(gk))
                diag.warnUnknown(path, gk);
        }
    }

    if (WTSVariant* pNode = sCfg->get("params")) {
        if (pNode->isObject()) {
            for (const auto& k : pNode->memberNames()) {
                WTSVariant* v = pNode->get(k.c_str());
                if (v && (v->type() == WTSVariant::VT_Int32 || v->type() == WTSVariant::VT_Uint32
                          || v->type() == WTSVariant::VT_Real || v->type() == WTSVariant::VT_Boolean))
                    config.params[k] = v->asDouble();
                else
                    diag.warnUnknown(path + ".params", k);
            }
        }
    }

    if (sCfg->has("expiryOverrides")) {
        if (WTSVariant* overrides = sCfg->get("expiryOverrides")) {
            if (overrides->isArray()) {
                bool numericWarned = false;
                for (uint32_t j = 0; j < overrides->size(); j++) {
                    WTSVariant* ov = overrides->get(j);
                    uint32_t exp = ov->getUInt32("expiry");
                    config.expiryOverrides[exp].enabled =
                        ov->has("enabled") ? ov->getBoolean("enabled") : true;
                    if (!numericWarned
                        && (ov->has("maxPosOpt") || ov->has("maxPosFut")
                            || ov->has("maxOrderSize") || ov->has("minProfit")
                            || ov->has("minProfitVol"))) {
                        numericWarned = true;
                        WTSLogger::log_by_cat("om_signal", LL_WARN,
                            "Scanner '{}' expiryOverrides: numeric limits (maxPosOpt/"
                            "maxPosFut/maxOrderSize/minProfit) are NOT implemented and "
                            "are ignored. Position limits are enforced globally via "
                            "orderManager.riskFilters / RiskLimitsEx",
                            type);
                    }
                }
            }
        }
    }
    return config;
}

} // namespace wt_option
