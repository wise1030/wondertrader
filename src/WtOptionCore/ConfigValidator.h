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
                    "panic","positionGuard" } },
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
                          "slow_compute_interval",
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
                WTSLogger::log_by_cat("strategy", LL_ERROR,
                    "CONFIG-STRUCTURE: required section '{}' MISSING — keys below it "
                    "are silently demoted into the previous section. Fix the YAML "
                    "(the section header was likely dropped by a config patch).", sec);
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
                    WTSLogger::log_by_cat("strategy", LL_WARN,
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
