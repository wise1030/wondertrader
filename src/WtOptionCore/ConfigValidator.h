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
            { "alpha", { "mode","caps","wgt_vegaflow","wgt_frontfut_skew","wgt_deltaflow",
                         "wgt_atmsig","wgt_rollema","wgt_exp_ddelta" } },
            { "alpha.caps", { "vega_max_price","delta_max_price","total_max_price" } },
            { "predictor", { "underlying_direction" } },
            { "predictor.underlying_direction", { "enable","type","params" } },
            { "predictor.underlying_direction.params", { "fast_sec","warmup_sec","min_samples",
                         "max_abs_bps","min_confidence","min_signal_bps","noise_floor_bps",
                         "stale_sec","horizon_sec" } },
            { "panic", { "enable_fill_price_checker" } },
            { "positionGuard", { "tolerance","alertCooldownSec","disableOnBreach",
                                 "staleFreezeSec","clampLimit","undoWindowSec" } },
            { "scannerThrottle", { "cooldownSec","refireGrowth","maxActiveCombos","comboTimeoutMs" } },
            { "fillAttribution", { "enable","outputDir","keepMaxRecords","graceSeconds" } },
            { "pricer", { "wgt_vegaflow","wgt_frontfut_skew","wgt_deltaflow","wgt_atmsig",
                          "wgt_rollema","sticky_base","improve_retreat_ratio",
                          "hedge_ratio_delta","hedge_ratio_vega","lambda_vega_decay",
                          "lambda_vega_wing","alpha","quoting","blackCalc","trace_level",
                          "gammascalp","trade_shock_ticks","trade_shock_interval",
                          "panic_blackout_interval",
                          "fast_use_gamma_correction","fast_full_reprice_forward_step",
                          "slow_compute_interval","slow_compute_underlying_driven","slow_compute_move_threshold",
                          "risk_prem_opt","risk_prem_vega","wgt_exp_ddelta",
                          "risk_shift_distort_delta","risk_shift_max_delta",
                          "risk_shift_distort_vega","risk_shift_max_vega",
                          "risk_shift_distort_vega_vol","risk_shift_max_vega_vol",
                          "risk_shrink_start","enable_teenie_pricing",
                          "min_market_depth_qty","garch_weight",
                          "use_cross_expiry_corr" } },
            { "pricer.blackCalc", { "volCurve","risk_free","dividend" } },
            { "pricer.blackCalc.volCurve", { "type","fitter","volcurve_weight","curve2_type","beta",
                              "alpha_dn","alpha_up","startup_confirm_versions","max_age" } },
            { "pricer.blackCalc.volCurve.fitter", { "start_time","end_time","period",
                          "decay_window","threshold","fit_all_expiries","good_points_thresh",
                          "point_count","mode","atm_reanchor_period","atm_reanchor_max_step" } },
            { "orderManager", { "option","future","riskFilters" } },
            { "orderManager.option", { "max_side_orders","max_position","time_in_force_ms",
                          "enable_quote_api","avoid_trade","check_potential_position",
                          "leave_outer_orders","max_cancels_allowed","hard_flat_after_n_fills",
                          "quote_style","enable_offset_guard","wait_for_cancels",
                          "cancel_ack_timeout_ms","cancel_max_retries","order_delay_ms",
                          "cancel_buffer","cancel_soft_max","reject_max_new_orders",
                          "reject_release_sec",
                          "min_intra_update_period_ms","cautious_flipping","scale_factor",
                          "enable_ioc","right_flag",
                          "presumed_dead_ttl_sec" } },   // ③ (live-pressure-test): L4 audit 12-01
            { "orderManager.future", { "max_side_orders","max_position","time_in_force_ms",
                          "enable_quote_api","avoid_trade","check_potential_position",
                          "quote_style","enable_offset_guard","wait_for_cancels",
                          "cancel_ack_timeout_ms","cancel_max_retries","order_delay_ms",
                          "cancel_buffer","cancel_soft_max","reject_max_new_orders",
                          "reject_release_sec",
                          "min_intra_update_period_ms","cautious_flipping","scale_factor",
                          "enable_ioc","right_flag" } },
            { "orderManager.riskFilters", { "enabled","max_order_size","max_order_size_reject",
                          "min_sell_price","max_position","max_position_mode",
                          "max_cancel_soft","max_cancel_hard","max_new_orders_hard_flat",
                          "max_new_orders_reject","option","future" } },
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
            { "orderManager.riskFilters.option", { "enabled","max_order_size","max_order_size_reject",
                              "min_sell_price","max_position","max_position_mode",
                              "max_cancel_soft","max_cancel_hard","max_new_orders_hard_flat",
                              "max_new_orders_reject" } },
            { "orderManager.riskFilters.future", { "enabled","max_order_size","max_order_size_reject",
                              "min_sell_price","max_position","max_position_mode",
                              "max_cancel_soft","max_cancel_hard","max_new_orders_hard_flat",
                              "max_new_orders_reject" } },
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
    static const std::unordered_map<std::string, std::unordered_set<std::string>>&
    signalParamSchema() {
        static const std::unordered_map<std::string, std::unordered_set<std::string>> s = {
            { "VegaFlow",      { "weight","window_sec","kappa","max_vol_shift",
                                 "min_samples","warmup_sec","stale_sec","per_time_norm" } },
            { "DeltaFlow",     { "weight","window_sec","kappa","max_pressure_bps",
                                 "delta_ref","min_samples","warmup_sec","stale_sec","per_time_norm" } },
            { "AtmSig",        { "weight","max_pred_bps" } },
            { "RollEma",       { "weight","window_sec","max_underlying_move",
                                 "min_samples","warmup_sec","stale_sec" } },
            { "FrontFutSkew",  { "weight","window_sec","max_skew_bps",
                                 "min_samples","warmup_sec","stale_sec" } },
            { "FrontAtmvFlow", { "weight","window_sec","max_vol_pts",
                                 "min_samples","warmup_sec","stale_sec" } },
            { "Toxicity",      { "max_adverse_fills","window_sec","widen_factor",
                                 "recovery_sec","max_fill_rate_per_min","panic_adverse_fills" } },
            { "PnlLimit",      { "max_daily_loss" } },
        };
        return s;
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
        auto sit = sch.find(path);

        if (cfg->type() == wtp::WTSVariant::VT_Object) {
            // Generic walk: WTSVariant::memberNames() is available in this tree.
            // Skip sections whose keys are intentionally free-form (signal /
            // scanner plugin config) to avoid false positives.
            const bool dynamic_section = (path == "signals" || path == "scanners"
                || path == "param_ranges");   // batch 3 (§C3): keys are param base names
            for (const auto& name : cfg->memberNames()) {
                if (sit != sch.end() && !dynamic_section && sit->second.count(name) == 0) {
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
