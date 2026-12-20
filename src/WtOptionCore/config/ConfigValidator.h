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
 *
 * T1.1 (remediation 2026-12-11): the three validators now return a structured
 * ValidationResult (severity/path/key/code/message + counters) so callers can
 * gate startup (strict/fail-fast) and tests can assert on issues instead of
 * parsing logs.  Log output is kept unchanged.  Depth overflow is now an
 * explicit ERROR instead of a silent stop ("假通过" eliminated).
 */
#pragma once

#include <initializer_list>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "WTSVariant.hpp"
#include "WTSLogger.h"
#include "ComponentSchemas.h"

namespace wt_option {

struct ValidationIssue {
    enum Severity { WARN, ERROR };
    Severity severity;
    std::string path;
    std::string key;
    std::string code;
    std::string message;
};

struct ValidationResult {
    std::vector<ValidationIssue> issues;
    int errorCount      = 0;
    int warningCount    = 0;
    int unknownCount    = 0;
    int deprecatedCount = 0;

    bool ok() const { return errorCount == 0; }

    void add(ValidationIssue::Severity sev, const std::string& codeIn,
             const std::string& pathIn, const std::string& keyIn,
             const std::string& msg) {
        issues.push_back(ValidationIssue{sev, pathIn, keyIn, codeIn, msg});
        if (sev == ValidationIssue::ERROR) ++errorCount;
        else ++warningCount;
        if (codeIn == "unknown_key" || codeIn == "unknown_signal_type" ||
            codeIn == "unknown_signal_param")
            ++unknownCount;
        if (codeIn == "deprecated_key")
            ++deprecatedCount;
    }

    void merge(const ValidationResult& o) {
        issues.insert(issues.end(), o.issues.begin(), o.issues.end());
        errorCount      += o.errorCount;
        warningCount    += o.warningCount;
        unknownCount    += o.unknownCount;
        deprecatedCount += o.deprecatedCount;
    }

    /// One-line summary for startup banners / UI.
    std::string summaryLine() const {
        char buf[160];
        snprintf(buf, sizeof(buf),
            "errors=%d warnings=%d unknown=%d deprecated=%d",
            errorCount, warningCount, unknownCount, deprecatedCount);
        return std::string(buf);
    }
};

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
                    "panic","positionGuard","alpha","predictor",
                    "analysis",   // T9.4 补全发现: schema() 子表有 analysis、策略实读,
                                  // 但 root 白名单漏登记（D2 根键遗漏）
                    "config_strict",   // T1.1: strict/fail-fast switch (default off)
                    "aepInline" } },   // backtest-only deterministic AEP drain (never in production)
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
                          "maxStressLoss",
                          "pnlMarkGuardEnable","pnlMarkGuardMaxDev" } },   // T1.4 D2: real consumers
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

    /// Required-section structural check (dropped `pricer:` header incident).
    static ValidationResult validateStructure(wtp::WTSVariant* cfg) {
        ValidationResult out;
        if (!cfg) return out;
        // 2026-11-25 follow-up (config patch incident): a swallowed section
        // header (e.g. `pricer:`) silently DEMOTES every following key into
        // the previous section — the pricer then runs on defaults while the
        // unknown-key warnings point at the wrong section. Catch it loudly at
        // startup: required sections must exist.
        static const char* required[] = {"pricer", "expiries", "orderManager"};
        for (const char* sec : required) {
            if (!cfg->has(sec)) {
                std::string msg = std::string("CONFIG-STRUCTURE: required section '") + sec +
                    "' MISSING — keys below it are silently demoted into the previous "
                    "section. Fix the YAML (the section header was likely dropped by a "
                    "config patch).";
                out.add(ValidationIssue::ERROR, "missing_required_section", "", sec, msg);
                WTSLogger::log_by_cat("om_cmd", LL_ERROR, "{}", msg);
            }
        }
        return out;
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
                                  "FrontFutSkew","FrontAtmvFlow","ForwardSpread",
                                  "Toxicity","PnlLimit"}) {
                if (const auto* ks = schema::signalParams(t)) out[t] = *ks;
            }
            return out;
        }();
        return m;
    }

    static ValidationResult validateSignals(wtp::WTSVariant* cfg) {
        ValidationResult out;
        if (!cfg) return out;
        wtp::WTSVariant* sigCfg = cfg->get("signals");
        if (!sigCfg) return out;
        const auto& sch = signalParamSchema();
        for (const char* group : {"alpha", "risk"}) {
            wtp::WTSVariant* arr = sigCfg->get(group);
            if (!arr || !arr->isArray()) continue;
            for (uint32_t i = 0; i < arr->size(); ++i) {
                wtp::WTSVariant* item = arr->get(i);
                if (!item || item->type() != wtp::WTSVariant::VT_Object) continue;
                // T1.3 D1 takeover: entry-level keys (type/enable/params) are also
                // validated — the generic walker no longer descends into `signals`.
                const auto& entryKeys = schema::signalEntry();
                for (const auto& name : item->memberNames()) {
                    if (entryKeys.count(name) == 0) {
                        char buf[192];
                        snprintf(buf, sizeof(buf),
                            "UNKNOWN key '%s' in signals.%s[%u] (entry keys: "
                            "type/enable/params)", name.c_str(), group, i);
                        out.add(ValidationIssue::WARN, "unknown_key",
                                std::string("signals.") + group + "[]", name, buf);
                        WTSLogger::log_by_cat("om_cmd", LL_WARN,
                            "ConfigValidator: {}", buf);
                    }
                }
                if (!item->has("type")) {
                    char buf[128];
                    snprintf(buf, sizeof(buf), "signals.%s[%u] has no 'type' key", group, i);
                    out.add(ValidationIssue::WARN, "missing_signal_type",
                            "signals", std::string(group) + "[" + std::to_string(i) + "]", buf);
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: {}", buf);
                    continue;
                }
                const char* type = item->getCString("type");
                auto sit = sch.find(type ? type : "");
                if (sit == sch.end()) {
                    // Unknown types are also caught by setupSignals (factory);
                    // warn here so the config review sees it at validation time.
                    char buf[192];
                    snprintf(buf, sizeof(buf),
                        "signals.%s[%u] unknown signal type '%s' (not in validator "
                        "whitelist — new plugin or typo?)", group, i,
                        type ? type : "");
                    out.add(ValidationIssue::WARN, "unknown_signal_type",
                            "signals", std::string(group) + "[" + std::to_string(i) + "]", buf);
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: {}", buf);
                    continue;
                }
                wtp::WTSVariant* params = item->get("params");
                if (!params || params->type() != wtp::WTSVariant::VT_Object) continue;
                for (const auto& name : params->memberNames()) {
                    if (sit->second.count(name) == 0) {
                        char buf[224];
                        snprintf(buf, sizeof(buf),
                            "UNKNOWN param '%s' for signal '%s' (signals.%s[%u]) — "
                            "silently ignored by the loader (typo?)",
                            name.c_str(), type, group, i);
                        out.add(ValidationIssue::WARN, "unknown_signal_param",
                                "signals." + std::string(group) + "[]", name, buf);
                        WTSLogger::log_by_cat("om_cmd", LL_WARN,
                            "ConfigValidator: {}", buf);
                    }
                }
            }
        }
        return out;
    }

    /// T1.3 D1 (remediation): dedicated scanners validator — the generic walker
    /// no longer descends into `scanners`. Mirrors ScannerConfigLoader scoping:
    /// GARCH private knobs are only legal on GarchScanner.
    static ValidationResult validateScanners(wtp::WTSVariant* cfg) {
        ValidationResult out;
        if (!cfg) return out;
        wtp::WTSVariant* arr = cfg->get("scanners");
        if (!arr || !arr->isArray()) return out;
        const auto& common = schema::scannerCommon();   // T1.7 D5: GARCH keys no longer in common
        static const char* garchKeys[] = {"garch_omega", "garch_alpha", "garch_beta",
                                          "warmup_returns", "annualization_factor"};
        for (uint32_t i = 0; i < arr->size(); ++i) {
            wtp::WTSVariant* item = arr->get(i);
            if (!item || item->type() != wtp::WTSVariant::VT_Object) continue;
            const bool isGarch =
                item->has("type") && strcmp(item->getCString("type"), "GarchScanner") == 0;
            std::string sect = "scanners[]";
            for (const auto& name : item->memberNames()) {
                bool isGarchKey = false;
                for (const char* gk : garchKeys)
                    if (name == gk) { isGarchKey = true; break; }
                if (isGarchKey) {
                    if (!isGarch) {
                        char buf[224];
                        snprintf(buf, sizeof(buf),
                            "GARCH key '%s' on non-GarchScanner scanner '%s' "
                            "(scanners[%u]) — read only by GarchScanner, ignored here",
                            name.c_str(),
                            item->has("type") ? item->getCString("type") : "?", i);
                        out.add(ValidationIssue::WARN, "garch_key_on_non_garch_scanner",
                                sect, name, buf);
                        WTSLogger::log_by_cat("om_cmd", LL_WARN,
                            "ConfigValidator: {}", buf);
                    }
                    continue;
                }
                if (common.count(name) > 0)
                    continue;
                char buf[192];
                snprintf(buf, sizeof(buf),
                    "UNKNOWN key '%s' in scanners[%u] (ignored by loader?)",
                    name.c_str(), i);
                out.add(ValidationIssue::WARN, "unknown_key", sect, name, buf);
                WTSLogger::log_by_cat("om_cmd", LL_WARN,
                    "ConfigValidator: {}", buf);
            }
        }
        return out;
    }

    /// Public entry: full recursive walk with a fresh ValidationResult.
    static ValidationResult validate(wtp::WTSVariant* cfg) {
        ValidationResult out;
        validateWalk(cfg, "", 0, out);
        return out;
    }

private:
    static void validateWalk(wtp::WTSVariant* cfg, const std::string& path, int depth,
                             ValidationResult& out) {
        if (!cfg) return;
        // T1.1: depth limit no longer silently truncates — an explicit ERROR is
        // recorded once at the cut-off point (deeply nested config would
        // otherwise be "validated" while only partially inspected).
        if (depth > 8) {
            if (depth == 9) {
                out.add(ValidationIssue::ERROR, "depth_overflow", path, "",
                    "config nesting exceeds depth 8 — subtree NOT validated "
                    "(explicit cut-off, no silent pass)");
                WTSLogger::log_by_cat("om_cmd", LL_ERROR,
                    "ConfigValidator: {}", out.issues.back().message);
            }
            return;
        }
        if (cfg->type() != wtp::WTSVariant::VT_Object &&
            cfg->type() != wtp::WTSVariant::VT_Array)
            return;

        const auto& sch = schema();
        const auto* compKeys = wt_option::schema::forSection(path);
        // T2.2 (remediation): a `pricer: { type: gammascalp, ... }` subtree
        // carries gamma private keys — use the gamma subtree schema when the
        // node's type says gammascalp.
        if (path == "pricer" && cfg->type() == wtp::WTSVariant::VT_Object &&
            cfg->has("type") &&
            strcmp(cfg->getCString("type"), "gammascalp") == 0) {
            compKeys = &wt_option::schema::gammaPricerSubtree();
        }
        auto sit = sch.find(path);

        if (cfg->type() == wtp::WTSVariant::VT_Object) {
            // T1.3 D1 (remediation): signals/scanners subtrees are owned by the
            // dedicated validators (validateSignals / validateScanners) — the
            // generic walker neither warns nor recurses into them, so every
            // issue is reported exactly once with loader-accurate semantics.
            // predictor keeps generic-walk coverage via its component schemas
            // (single authority in ComponentSchemas.h).
            for (const auto& name : cfg->memberNames()) {
                if (path.empty() && (name == "signals" || name == "scanners"))
                    continue;
                const bool known = compKeys ? (compKeys->count(name) > 0)
                                            : (sit != sch.end() && sit->second.count(name) > 0);
                if (!known) {
                    std::string sect = path.empty() ? "<root>" : path;
                    char buf[192];
                    snprintf(buf, sizeof(buf),
                        "UNKNOWN key '%s' in section '%s' (ignored by loader?)",
                        name.c_str(), sect.c_str());
                    out.add(ValidationIssue::WARN, "unknown_key", sect, name, buf);
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "ConfigValidator: {}", buf);
                }
                wtp::WTSVariant* child = cfg->get(name.c_str());
                if (!child) continue;
                std::string child_path = path.empty() ? name : path + "." + name;
                if (child->type() == wtp::WTSVariant::VT_Object) {
                    validateWalk(child, child_path, depth + 1, out);
                } else if (child->type() == wtp::WTSVariant::VT_Array) {
                    for (uint32_t i = 0; i < child->size(); ++i) {
                        wtp::WTSVariant* elem = child->get(i);
                        if (elem && elem->type() == wtp::WTSVariant::VT_Object)
                            validateWalk(elem, child_path + "[]", depth + 1, out);
                    }
                }
            }
        }
    }
};

} // namespace wt_option
