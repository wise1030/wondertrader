/*!
 * \file ComponentSchemas.h
 * \brief SINGLE authority for component-owned config key whitelists.
 *
 * Step 1 (2026-12-11 convergence): previously ConfigValidator::schema()
 * duplicated the hardcoded key lists inside PricerConfigLoader /
 * ScannerConfigLoader / SignalHost (already drifting on gammascalp /
 * use_cross_expiry_corr / min_market_depth_qty).  Now:
 *   - ConfigValidator::schema() holds ONLY the strategy root skeleton
 *     (channels, expiries, riskLimits, delta_hedge, ...).
 *   - Component-owned sections live HERE; both ConfigValidator and the
 *     component loaders query this single table.
 */
#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>

namespace wt_option {
namespace schema {

using KeySet = std::unordered_set<std::string>;

inline const KeySet& pricer() {
    static const KeySet k = {
        "type", "mode", "trace_level", "fast_use_gamma_correction",
        "fast_full_reprice_forward_step", "blackCalc",
        // read by OptionConfigLoader
        "slow_compute_interval", "slow_compute_underlying_driven",
        "slow_compute_move_threshold", "trade_shock_interval",
        "panic_blackout_interval",
        // CompositeOptionPricer private keys
        "wgt_vegaflow", "wgt_frontfut_skew", "wgt_deltaflow", "wgt_atmsig",
        "wgt_rollema", "wgt_exp_ddelta", "alpha", "intensity_enable",
        "sticky_base", "improve_retreat_ratio", "quoting",
        "hedge_ratio_delta", "hedge_ratio_vega", "lambda_vega_decay",
        "lambda_vega_wing", "risk_prem_opt", "risk_prem_vega",
        "risk_shift_distort_delta", "risk_shift_max_delta",
        "risk_shift_distort_vega", "risk_shift_max_vega",
        "risk_shift_distort_vega_vol", "risk_shift_max_vega_vol",
        "risk_shrink_start", "risk_widen_max", "enable_teenie_pricing", "min_market_depth_qty",
        "garch_weight", "use_cross_expiry_corr",
        // T1.6 D4 (remediation): trade_shock_ticks removed from the config
        // schema — it is a HOT-ONLY key (effective via SETPARAM / hot_params.json),
        // not a config-read key; keeping it here masked that distinction.
        "batch_validate"   // T1.4 D2: section header for pricer.batch_validate.*
    };
    return k;
}

inline const KeySet& blackCalc() {
    // Ch.19 #3 (finalized): risk_free / dividend removed — phantom keys with
    // zero consumers (even in quantbox). Risk-free rate lives at root
    // `riskFreeRate` / `riskFreeRateCurve`; futures-option forwards come from
    // put-call parity (dividends already implied in synFwd).
    static const KeySet k = {"volCurve"};
    return k;
}

inline const KeySet& volCurve() {
    static const KeySet k = {
        "type", "fitter", "volcurve_weight", "curve2_type", "beta",
        "alpha_dn", "alpha_up", "startup_confirm_versions", "max_age"
    };
    return k;
}

inline const KeySet& fitter() {
    static const KeySet k = {
        "mode", "start_time", "end_time", "period", "decay_window",
        "threshold", "point_count", "fit_all_expiries",
        "atm_reanchor_period", "atm_reanchor_max_step", "good_points_thresh"
    };
    return k;
}

inline const KeySet& goodPointsThresh() {
    static const KeySet k = {"days", "thresh"};
    return k;
}

inline const KeySet& alpha() {
    static const KeySet k = {
        "mode", "caps", "wgt_vegaflow", "wgt_frontfut_skew",
        "wgt_deltaflow", "wgt_atmsig", "wgt_rollema", "wgt_exp_ddelta"
    };
    return k;
}

inline const KeySet& alphaCaps() {
    static const KeySet k = {"vega_max_price", "delta_max_price", "total_max_price"};
    return k;
}

inline const KeySet& quoting() {
    static const KeySet k = {"sticky_base", "improve_retreat_ratio"};
    return k;
}

/// T1.4 D2: whole-batch pre-send validation (P1 batch-4.2), consumer
/// HftOptionStrategy.cpp — pricer.batch_validate.*.
inline const KeySet& batchValidate() {
    static const KeySet k = {
        "enable", "max_exp_delta_add", "max_exp_short_add", "max_portfolio_delta"
    };
    return k;
}

/// T1.4 D2: UI bridge section (consumer HftOptionStrategy.cpp::init).
inline const KeySet& uiSection() {
    static const KeySet k = {
        "enabled", "bind", "port", "snapshot_interval", "heartbeat",
        "readonly", "token", "allow_remote"
    };
    return k;
}

inline const KeySet& gammaScalp() {
    static const KeySet k = {
        // "type" appears in the self-contained pricer: { type: gammascalp }
        // subtree (T2.2); harmless in the legacy section.
        "type", "enable", "targetGamma", "hedgeThresholdRisk", "transactionCost",
        "impliedVolatility", "maxOrderSize", "deltaMin", "deltaMax",
        "spreadFut", "spreadVol", "minSpread", "shockTicks"
    };
    return k;
}

/// T2.2 (remediation): schema for the self-contained
/// `pricer: { type: gammascalp, ... }` subtree — gamma private keys plus the
/// theoretical-pricer keys the subtree still consumes (OptionPricer2 config
/// is parsed from the same node). Canonical field naming is camelCase
/// (targetGamma/transactionCost) — matches the legacy section; snake_case is
/// deliberately NOT accepted.
inline const KeySet& gammaPricerSubtree() {
    static const KeySet k = []() {
        KeySet ks = gammaScalp();
        for (const char* s : {"type", "mode", "trace_level",
             "fast_use_gamma_correction", "fast_full_reprice_forward_step",
             "blackCalc", "slow_compute_interval",
             "slow_compute_underlying_driven", "slow_compute_move_threshold",
             "trade_shock_interval", "panic_blackout_interval", "batch_validate"})
            ks.insert(s);
        return ks;
    }();
    return k;
}

inline const KeySet& oqmCommon() {
    static const KeySet k = {
        "max_side_orders", "max_position", "time_in_force_ms",
        "enable_quote_api", "avoid_trade", "check_potential_position",
        "quote_style", "quoting_mode", "enable_offset_guard", "wait_for_cancels",
        "cancel_ack_timeout_ms", "cancel_max_retries",
        // 2026-12-20 (P0-2): retry spacing multiplier (1.0 = legacy fixed interval)
        "cancel_retry_backoff",
        // T1.5 D3 (remediation): order_delay_ms removed from the schema — the
        // loader reads it but zeroes it (delayed ordering not implemented);
        // OqmConfigLoader still emits an explicit warn when it is set, so the
        // schema no longer masks the dead key.
        "cancel_buffer", "cancel_soft_max", "reject_max_new_orders",
        "reject_release_sec", "min_intra_update_period_ms",
        "cautious_flipping", "scale_factor", "enable_ioc",
        // Ch.19 #3: right_flag removed from the config schema — the loader
        // never reads it; OptionTradingGrid injects it from od->getRight()
        // (programmatic injection is the single authority).
        "presumed_dead_ttl_sec",
        // Ch.19 #3 (finalized): leave_outer_orders removed — dead autogen key
        // (zero consumers in both quantbox and WtOptionCore).
        // Ch.19 #3: max_cancels_allowed / hard_flat_after_n_fills stay common
        // (futures risk brakes; hard_flat=0 disables).
        "max_cancels_allowed", "hard_flat_after_n_fills",
        "hard_flat_after_n_new_orders",   // T1.4 D2: real consumer OqmConfigLoader.cpp
        // 2026-12-13 S0-9 hardening: raw send-fail retry switch / cap / base backoff
        "enable_send_fail_retry", "send_fail_max_retries", "send_fail_retry_delay_ms",
        // RFQ 单合约/OQM 本地执行参数（orderManager.option 与 future 各自节点均有效）：
        // 最小留存 ms、专属价差/最小量义务、连续复用开关与 CFFEX 覆盖开关
        "rfq_pair_counts_as_continuous",
        "rfq_min_hold_ms", "rfq_max_spread", "rfq_min_qty",
        "rfq_cffex_continuous_covers"
    };
    return k;
}

// P4.2 (2026-12-23 参数真源收敛): 策略级 RFQ 政策参数只在 orderManager.option 注册。
// 写在 orderManager.future 下不再被静默忽略：schema 判 unknown_key、Loader 另发明确 WARN，
// 杜绝“future 下写了 unknown=0 但策略全局逻辑根本不读”的配置陷阱。
inline const KeySet& oqmStrategyRfqOnly() {
    static const KeySet k = {
        "enable_rfq_response",
        "rfq_max_inflight_replaces", "rfq_max_responses_per_sec",
        "rfq_response_window_ms", "rfq_warn_ms"
    };
    return k;
}

// orderManager.option = OQM 公共键 + 策略级 RFQ 政策键；orderManager.future = 仅 OQM 公共键
inline const KeySet& oqmOption() {
    static const KeySet k = []() {
        KeySet ks = oqmCommon();
        for (const auto& s : oqmStrategyRfqOnly()) ks.insert(s);
        return ks;
    }();
    return k;
}

inline const KeySet& orderManager() {
    static const KeySet k = {"option", "future", "riskFilters"};
    return k;
}

/// Ch.19 #2 (finalized): riskFilters leaf keys shared by option & future.
inline const KeySet& riskFilterCommon() {
    static const KeySet k = {
        "enabled", "max_order_size", "max_order_size_reject",
        "min_sell_price", "max_position", "max_position_mode",
        "max_cancel_soft", "max_cancel_hard", "max_new_orders_hard_flat",
        "max_new_orders_reject"
    };
    return k;
}

/// Root block: holds the two per-side sub-blocks (plus common keys for
/// backward compatibility).
inline const KeySet& riskFilter() {
    static const KeySet k = []() {
        KeySet ks = riskFilterCommon();
        ks.insert("option");
        ks.insert("future");
        return ks;
    }();
    return k;
}

/// Ch.19 #2: option-only — consumer HftOptionStrategy.cpp (option branch).
inline const KeySet& riskFilterOption() {
    static const KeySet k = []() {
        KeySet ks = riskFilterCommon();
        ks.insert("max_open_per_expiry_day");
        return ks;
    }();
    return k;
}

/// Ch.19 #2: future side — no max_open_per_expiry_day (option semantics).
inline const KeySet& riskFilterFuture() {
    static const KeySet k = riskFilterCommon();
    return k;
}

inline const KeySet& scannerThrottle() {
    static const KeySet k = {"cooldownSec", "refireGrowth", "maxActiveCombos", "comboTimeoutMs",
                             "comboUnwindOnFail"};
    return k;
}

inline const KeySet& scannerCommon() {
    static const KeySet k = {
        "type", "name", "enable", "priority", "min_edge", "delta_min",
        "delta_max", "max_spread", "min_size", "expiryOverrides"
        // Ch.19 #4 (finalized): generic `params` subtree withdrawn (option A).
        // Future scanner-private knobs get a typed per-scanner schema.
        // T1.7 D5 (remediation): GARCH private keys moved out of the common
        // whitelist — they are only legal on GarchScanner (scannerGarch()).
    };
    return k;
}

/// T1.7 D5: GARCH-scanner-only knobs. Loader reads them solely for
/// type == "GarchScanner"; on other scanners they are dead keys.
inline const KeySet& scannerGarch() {
    static const KeySet k = {
        "garch_omega", "garch_alpha", "garch_beta",
        "warmup_returns", "annualization_factor"
    };
    return k;
}

/// common + GARCH keys (for GarchScanner whitelist checks).
inline KeySet scannerCommonPlusGarch() {
    KeySet k = scannerCommon();
    k.insert(scannerGarch().begin(), scannerGarch().end());
    return k;
}

inline const KeySet& signalsRoot() {
    static const KeySet k = {"alpha", "risk", "strict"};
    return k;
}

inline const KeySet& signalEntry() {
    static const KeySet k = {"type", "enable", "params"};
    return k;
}

/// Per-signal-type `params` whitelist (absorbed from ConfigValidator).
inline const KeySet* signalParams(const std::string& type) {
    static const std::unordered_map<std::string, KeySet> m = {
        {"VegaFlow",      {"weight","window_sec","kappa","max_vol_shift",
                           "min_samples","warmup_sec","stale_sec","per_time_norm"}},
        {"DeltaFlow",     {"weight","window_sec","kappa","max_pressure_bps",
                           "delta_ref","min_samples","warmup_sec","stale_sec","per_time_norm"}},
        {"AtmSig",        {"weight","max_pred_bps"}},
        {"RollEma",       {"weight","window_sec","max_underlying_move",
                           "min_samples","warmup_sec","stale_sec"}},
        {"FrontFutSkew",  {"weight","window_sec","max_skew_bps",
                           "min_samples","warmup_sec","stale_sec"}},
        {"FrontAtmvFlow", {"weight","window_sec","max_vol_pts",
                           "min_samples","warmup_sec","stale_sec"}},
        {"Toxicity",      {"max_adverse_fills","window_sec","widen_factor",
                           "recovery_sec","max_fill_rate_per_min","panic_adverse_fills",
                           "markout_sec"}},
        {"PnlLimit",      {"max_daily_loss"}},
        // T1.8 D6 (remediation): ForwardSpread was registered but had no
        // params whitelist — every param key on it was flagged UNKNOWN (or,
        // before T1.3, silently accepted). Its init() consumes only `weight`.
        {"ForwardSpread", {"weight"}},
    };
    auto it = m.find(type);
    return it == m.end() ? nullptr : &it->second;
}

inline const KeySet& predictor() {
    static const KeySet k = {"underlying_direction"};
    return k;
}

inline const KeySet& predictorUnderlyingDirection() {
    static const KeySet k = {"enable", "type", "params"};
    return k;
}

inline const KeySet& predictorDirectionParams() {
    static const KeySet k = {
        "fast_sec", "warmup_sec", "min_samples", "max_abs_bps",
        "min_confidence", "min_signal_bps", "noise_floor_bps",
        "stale_sec", "horizon_sec",
        // linear_combo / linear_model keys
        "factors", "bias_bps", "output_ema_sec", "model_file"
    };
    return k;
}

/// Dispatch by section path. Returns nullptr when `path` is not a component section.
inline const KeySet* forSection(const std::string& path) {
    if (path == "pricer") return &pricer();
    if (path == "pricer.batch_validate") return &batchValidate();   // T1.4 D2
    if (path == "pricer.blackCalc") return &blackCalc();
    if (path == "pricer.blackCalc.volCurve") return &volCurve();
    if (path == "pricer.blackCalc.volCurve.fitter") return &fitter();
    if (path == "pricer.blackCalc.volCurve.fitter.good_points_thresh[]") return &goodPointsThresh();
    if (path == "pricer.alpha") return &alpha();
    if (path == "pricer.alpha.caps") return &alphaCaps();
    if (path == "pricer.quoting") return &quoting();
    if (path == "gammascalp") return &gammaScalp();
    if (path == "orderManager") return &orderManager();
    if (path == "orderManager.option") return &oqmOption();
    if (path == "orderManager.future") return &oqmCommon();
    if (path == "orderManager.riskFilters") return &riskFilter();
    if (path == "orderManager.riskFilters.option") return &riskFilterOption();   // Ch.19 #2
    if (path == "orderManager.riskFilters.future") return &riskFilterFuture();   // Ch.19 #2
    if (path == "scannerThrottle") return &scannerThrottle();
    if (path == "ui") return &uiSection();   // T1.4 D2: real consumer, not a dynamic blind spot
    if (path == "signals") return &signalsRoot();
    if (path == "signals.alpha[]" || path == "signals.risk[]") return &signalEntry();
    if (path == "predictor") return &predictor();
    if (path == "predictor.underlying_direction") return &predictorUnderlyingDirection();
    if (path == "predictor.underlying_direction.params") return &predictorDirectionParams();
    return nullptr;
}

} // namespace schema
} // namespace wt_option
