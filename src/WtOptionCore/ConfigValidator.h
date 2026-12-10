/*!
 * \file ConfigValidator.h
 * \brief Startup configuration schema validation — closes defect B33
 *        ("配置静默漂移"): keys that the loader never reads used to be
 *        silently ignored (slow_compute_interval etc. differed from intent
 *        by 150×). This walker WARNs on unknown keys per section and can
 *        dump the effective values of critical parameters.
 *
 * The schema is a static name→child-set table; it intentionally does NOT try
 * to be a full type system — its job is catching typos and stale configs.
 */
#pragma once

#include <initializer_list>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "WTSVariant.hpp"
#include "WTSLogger.h"
#include "ComponentSchemas.h"

namespace wt_option {

class ConfigValidator {
public:
    using Keys = std::initializer_list<const char*>;

    static const std::unordered_map<std::string, std::unordered_set<std::string>>& schema() {
        static const std::unordered_map<std::string, std::unordered_set<std::string>> s = {
            { "", { "exchange","futuresProduct","optionProduct","underlyingCode","underlyingType",
                    "riskFreeRate","riskFreeRateCurve","maxTPS","minComputeInterval",
                    "marketFreshTimeoutMs","use_parallel","sessionSchedule","pricer","orderManager","expiries",
                    "riskLimits","signals","scanners","optionValueWriter","margin","pnl",
                    "pricerType","wgt_vegaflow","wgt_frontfut_skew","wgt_deltaflow",
                    "wgt_atmsig","wgt_rollema","sticky_base","improve_retreat_ratio",
                    "gammascalp","delta_hedge","fillAttribution","scannerThrottle","ui",
                    "panic","positionGuard","alpha","predictor" } },
            // P0-4: explicit alpha architecture (alpha.mode/caps) + P3 predictor —
            // without these the validator flagged its own new config as UNKNOWN.
            { "panic", { "enable_fill_price_checker" } },
            { "positionGuard", { "tolerance","alertCooldownSec","disableOnBreach",
                                 "staleFreezeSec","clampLimit","undoWindowSec" } },
            { "fillAttribution", { "enable","outputDir","keepMaxRecords","graceSeconds" } },
            { "margin", { "enable","fut_rate","opt_short_rate","max_margin",
                          "warn_ratio","check_period_sec" } },
            { "pnl", { "fifo_mode" } },
            { "sessionSchedule", { "enabled","stopLeadSeconds","resumeLagSeconds" } },
            { "riskLimits", { "maxOrderSize","maxOrderValue","clearlyErroneousPercent",
                          "minSellPrice","maxPositionPerOption","maxTotalPosition",
                          "maxDelta","maxGamma","maxVega","maxLossPerDay",
                          "maxShortCallPerSymbol","maxShortPutPerSymbol",
                          "maxStressLoss" } },
            { "optionValueWriter", { "enable","outputDir","startTime","endTime","outputPeriod" } },
            { "analysis", { "enable","interval_sec","outputDir","qstream_sec" } },
            { "delta_hedge", { "enable","threshold_delta","target_delta","max_order_size",
                               "cooldown_sec","delta_per_lot","minHedgeQty",
                               "flatten_lead_seconds","flatten_aggr_ticks",
                               "bail_pgn","bail_threshold_delta",
                               "panic_fail_streak_sec","panic_fail_rate",
                               "inflight_timeout_sec" } },   // ⑧ (live-pressure-test): L4 audit 12-01
            { "expiries[]", { "expiry","enable","underlyingCode","hedgeCode","secondaryHedgeCodes",
                              "delta_min","delta_max","sprd_fwd","sprd_atmvol","sprd_corr",
                              "max_pos_fut","max_pos_stk","max_pos_opt","max_qsize",
                              "min_quote_qty",
                              "sprd_fut",   // 2026-11-29 batch 2: futures-leg spread (B2 de-hardcode)
                              "enable_auto_close","close_pos_thresh","include_future",
                              "min_strikes_for_synthetic",
                              "targ_delta","targ_vega",   // P1 batch-5.2 (audit fix: was missing)
                              "volcurve_weight" } },   // P1 follow-up: per-expiry GVV blend
        };
        return s;
    }

    /// Recursively validate `cfg`. `path` is the section path ("" = root).
    /// Arrays are validated element-wise for known array-of-object sections.
    static void validateStructure(wtp::WTSVariant* cfg) {
        // 2026-11-25 follow-up (config patch incident): a swallowed section
        // header (e.g. `pricer:`) silently DEMOTES every following key into
        // the previous section — the pricer then runs on defaults while the
        // unknown-key warnings point at the wrong section. Catch it loudly at
        // startup: required sections must exist.
        static const char* required[] = {"pricer", "expiries", "orderManager"};
        for (const char* sec : required) {
            if (!cfg->has(sec)) {
                WTSLogger::log_by_cat("om_cmd", LL_ERROR,
                    "CONFIG-STRUCTURE: required section '{}' MISSING — keys below it "
                    "are silently demoted into the previous section. Fix the YAML "
                    "(the section header was likely dropped by a config patch).", sec);
            }
        }
    }

    /// P0-4: per-signal-type parameter whitelist.  The generic walker skips
    /// `signals` as a dynamic (plugin) section, so a typo'd param key
    /// (e.g. "kappp" for "kappa") was silently ignored and the signal ran on
    /// defaults — the WTSVariant silent-failure class.  Validate the item
    /// structure (type/enable/params) and the params against the registered
    /// whitelist per signal type.
    /// Single authority lives in ComponentSchemas.h::schema::signalParams.
    static const std::unordered_map<std::string, std::unordered_set<std::string>>&
    signalParamSchema() {
        static const std::unordered_map<std::string, std::unordered_set<std::string>> m = []() {
            std::unordered_map<std::string, std::unordered_set<std::string>> out;
            for (const char* t : {"VegaFlow","DeltaFlow","AtmSig","RollEma",
                                  "FrontFutSkew","FrontAtmvFlow","Toxicity","PnlLimit"}) {
                if (const auto* ks = schema::signalParams(t)) out[t] = *ks;
            }
            return out;
        }();
        return m;
    }

    static void validateSignals(wtp::WTSVariant* cfg) {
        if (!cfg) return;
        wtp::WTSVariant* sigCfg = cfg->get("signals");
        if (!sigCfg) return;
        const auto& sch = signalParamSchema();
        for (const char* group : {"alpha", "risk"}) {
            wtp::WTSVariant* arr = sigCfg->get(group);
            if (!arr || !arr->isArray()) continue;
            for (uint32_t i = 0; i < arr->size(); ++i) {
                wtp::WTSVariant* item = arr->get(i);
                if (!item || item->type() != wtp::WTSVariant::VT_Object) continue;
                if (!item->has("type")) {
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: signals.{}[{}] has no 'type' key", group, i);
                    continue;
                }
                const char* type = item->getCString("type");
                auto sit = sch.find(type ? type : "");
                if (sit == sch.end()) {
                    // Unknown types are also caught by setupSignals (factory);
                    // warn here so the config review sees it at validation time.
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: signals.{}[{}] unknown signal type '{}' "
                        "(not in validator whitelist — new plugin or typo?)", group, i, type);
                    continue;
                }
                wtp::WTSVariant* params = item->get("params");
                if (!params || params->type() != wtp::WTSVariant::VT_Object) continue;
                for (const auto& name : params->memberNames()) {
                    if (sit->second.count(name) == 0) {
                        WTSLogger::log_by_cat("om_cmd", LL_WARN,
                            "ConfigValidator: UNKNOWN param '{}' for signal '{}' "
                            "(signals.{}[{}]) — silently ignored by the loader (typo?)",
                            name, type, group, i);
                    }
                }
            }
        }
    }

    static void validate(wtp::WTSVariant* cfg, const std::string& path = "", int depth = 0) {
        if (!cfg || depth > 8) return;
        if (cfg->type() != wtp::WTSVariant::VT_Object &&
            cfg->type() != wtp::WTSVariant::VT_Array)
            return;

        const auto& sch = schema();
        const auto* compKeys = wt_option::schema::forSection(path);
        auto sit = sch.find(path);

        if (cfg->type() == wtp::WTSVariant::VT_Object) {
            // Generic walk: WTSVariant::memberNames() is available in this tree.
            // Skip sections whose keys are intentionally free-form (signal /
            // scanner plugin config) to avoid false positives.
            const bool dynamic_section = (path == "signals" || path == "scanners"
                || path == "param_ranges");   // batch 3 (§C3): keys are param base names
            for (const auto& name : cfg->memberNames()) {
                const bool known = compKeys ? (compKeys->count(name) > 0)
                                            : (sit != sch.end() && sit->second.count(name) > 0);
                if (!known && !dynamic_section) {
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: UNKNOWN key '{}' in section '{}' (ignored by loader?)",
                        name, path.empty() ? "<root>" : path);
                }
                wtp::WTSVariant* child = cfg->get(name.c_str());
                if (!child) continue;
                std::string child_path = path.empty() ? name : path + "." + name;
                if (child->type() == wtp::WTSVariant::VT_Object) {
                    validate(child, child_path, depth + 1);
                } else if (child->type() == wtp::WTSVariant::VT_Array) {
                    for (uint32_t i = 0; i < child->size(); ++i) {
                        wtp::WTSVariant* elem = child->get(i);
                        if (elem && elem->type() == wtp::WTSVariant::VT_Object)
                            validate(elem, child_path + "[]", depth + 1);
                    }
                }
            }
        }
    }
};

} // namespace wt_option
