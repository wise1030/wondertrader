#include "OqmConfigLoader.h"
#include "ComponentSchemas.h"
#include "WTSLogger.h"
#include "fmtlib.h"

namespace wt_option {

OptionQuoteManager::Config parseOqmConfig(WTSVariant* node, bool isFuture,
                                          ParseDiagnostics& diag)
{
    OptionQuoteManager::Config cfg;
    // T3.3 (remediation): a MISSING node must still receive the loader's safe
    // defaults (futures: buy_sell + quote API off). Previously a null node
    // returned a default-constructed Config whose struct defaults are not the
    // audited futures-safe set.
    WTSVariant* emptyCfg = nullptr;
    if (!node) {
        emptyCfg = WTSVariant::createObject();
        node = emptyCfg;
    }

    const char* path = isFuture ? "orderManager.future" : "orderManager.option";
    if (const auto* ks = schema::forSection(path))
        checkUnknownKeys(node, path, *ks, diag);

    cfg.max_side_orders = node->has("max_side_orders") ? node->getUInt32("max_side_orders") : 1;
    cfg.max_position = node->has("max_position") ? node->getUInt32("max_position") : (isFuture ? 10 : 50);
    cfg.time_in_force_ms = node->has("time_in_force_ms") ? node->getDouble("time_in_force_ms") : 45000;
    cfg.avoid_trade = node->has("avoid_trade") ? node->getBoolean("avoid_trade") : false;
    cfg.check_potential_position = node->has("check_potential_position")
        ? node->getBoolean("check_potential_position") : isFuture;
    cfg.wait_for_cancels = node->has("wait_for_cancels") ? node->getBoolean("wait_for_cancels") : false;
    // 2026-12-20 (P0-2): default 2000 -> 5000 (aligned with the futures OQM
    // production already configures) + retry spacing multiplier.
    cfg.cancel_ack_timeout_ms = node->has("cancel_ack_timeout_ms") ? node->getDouble("cancel_ack_timeout_ms") : 5000;
    cfg.cancel_max_retries = node->has("cancel_max_retries") ? node->getUInt32("cancel_max_retries") : 3;
    cfg.cancel_retry_backoff = node->has("cancel_retry_backoff") ? node->getDouble("cancel_retry_backoff") : 2.0;
    cfg.presumed_dead_ttl_sec = node->has("presumed_dead_ttl_sec") ? node->getDouble("presumed_dead_ttl_sec") : 10.0;
    cfg.max_cancels_allowed = node->has("max_cancels_allowed") ? node->getInt32("max_cancels_allowed") : 0;
    cfg.hard_flat_after_n_fills = node->has("hard_flat_after_n_fills") ? node->getInt32("hard_flat_after_n_fills") : 0;
    cfg.reject_release_sec = node->has("reject_release_sec") ? node->getDouble("reject_release_sec") : 300.0;

    // Legacy effective values. They are used ONLY when at least one legacy key
    // is explicitly present and quoting_mode is absent. The legacy defaults
    // intentionally mirror the pre-v2 loader so explicit old configurations
    // migrate without a routing change.
    const bool hasLegacyStyle = node->has("quote_style");
    const bool hasLegacyApi = node->has("enable_quote_api");
    const bool hasLegacy = hasLegacyStyle || hasLegacyApi;
    bool legacyApi = hasLegacyApi ? node->getBoolean("enable_quote_api") : !isFuture;
    bool legacyPaired = false;
    if (hasLegacyStyle) {
        const std::string qs = node->getCString("quote_style");
        if (qs == "paired") {
            legacyPaired = true;
        } else if (qs != "buy_sell") {
            diag.warn(fmt::format("{}.quote_style='{}' is not one of paired/buy_sell — "
                                  "legacy mapping uses buy_sell", path, qs));
        }
    } else {
        legacyPaired = !isFuture;
    }
    const bool legacyQuote = legacyPaired && legacyApi;

    // P1-2 (2026-12-20): futures legacy keys must never silently enter the
    // native quote path.  Before deb6abee the capability gate
    // (CodeHelper::isStdChnFutOptCode) forced futures onto ordinary legs; a
    // config carrying ONLY the legacy pair (quote_style: paired +
    // enable_quote_api: true) would now route futures into quoteInsert without
    // the operator ever declaring quoting_mode: quote — exactly the routing
    // change the design doc forbids for undeclared configurations.  Keep the
    // pre-deb6abee behaviour and require the explicit new key.
    bool legacyFutureQuoteBlocked = false;
    if (isFuture && legacyQuote && !node->has("quoting_mode")) {
        legacyFutureQuoteBlocked = true;
        diag.warn(fmt::format(
            "{} legacy quote_style=paired + enable_quote_api=true no longer routes futures "
            "into the native quote API — mapped to buy_sell; declare quoting_mode: quote "
            "explicitly after broker/exchange verification", path));
    }

    bool effectiveQuote = false;
    if (node->has("quoting_mode")) {
        const std::string mode = node->getCString("quoting_mode");
        if (mode == "quote") {
            effectiveQuote = true;
        } else if (mode != "buy_sell") {
            diag.warn(fmt::format("{}.quoting_mode='{}' is not quote/buy_sell — "
                                  "configuration parse default buy_sell", path, mode));
        }
        if (hasLegacy && effectiveQuote != legacyQuote) {
            diag.warn(fmt::format("{} quoting_mode={} conflicts with legacy quote_style/"
                                  "enable_quote_api mapping={} — quoting_mode wins",
                                  path, effectiveQuote ? "quote" : "buy_sell",
                                  legacyQuote ? "quote" : "buy_sell"));
        }
    } else if (hasLegacy) {
        effectiveQuote = legacyQuote && !legacyFutureQuoteBlocked;
    }

    // Single runtime authority. enable_quote_api remains a compatibility
    // mirror for diagnostics/old tooling and is never read by OQM routing.
    cfg.quote_style = effectiveQuote ? OptionQuoteManager::Config::QS_PAIRED
                                     : OptionQuoteManager::Config::QS_BUYSELL;
    cfg.enable_quote_api = effectiveQuote;

    // P4.2 (2026-12-23 参数真源收敛): 5 个策略级 RFQ 政策键只读 orderManager.option；
    // future 节点若误放这 5 个键（schema 已判 unknownKeys），这里再给出明确 WARN 且不读取其值，
    // 避免“写了不报错却不生效”的隐性陷阱。OQM 本地执行参数仍在各自节点读取。
    if (isFuture) {
        for (const auto& s : schema::oqmStrategyRfqOnly()) {
            if (node->has(s.c_str())) {
                diag.warn(fmt::format("{} key '{}' is strategy-level RFQ policy and only read from "
                                      "orderManager.option — remove it from orderManager.future", path, s));
            }
        }
    }

    // 2026-12-21 P3: RFQ 配置键；quoting_mode 为唯一模式真源，buy_sell 下强制关闭自动回应。
    if (!isFuture) {
        cfg.enable_rfq_response = node->has("enable_rfq_response") ? node->getBoolean("enable_rfq_response") : false;
        cfg.rfq_max_inflight_replaces = node->has("rfq_max_inflight_replaces")
            ? node->getUInt32("rfq_max_inflight_replaces") : 4;
        cfg.rfq_max_responses_per_sec = node->has("rfq_max_responses_per_sec")
            ? node->getUInt32("rfq_max_responses_per_sec") : 2;
        cfg.rfq_response_window_ms = node->has("rfq_response_window_ms")
            ? node->getDouble("rfq_response_window_ms") : 5000.0;
        cfg.rfq_warn_ms = node->has("rfq_warn_ms") ? node->getDouble("rfq_warn_ms") : 2000.0;
    }
    cfg.rfq_pair_counts_as_continuous = node->has("rfq_pair_counts_as_continuous")
        ? node->getBoolean("rfq_pair_counts_as_continuous") : false;
    cfg.rfq_min_hold_ms = node->has("rfq_min_hold_ms") ? node->getDouble("rfq_min_hold_ms") : 3000.0;
    cfg.rfq_max_spread = node->has("rfq_max_spread") ? node->getDouble("rfq_max_spread") : 0.0;
    cfg.rfq_min_qty = node->has("rfq_min_qty") ? node->getDouble("rfq_min_qty") : 1.0;
    cfg.rfq_cffex_continuous_covers = node->has("rfq_cffex_continuous_covers")
        ? node->getBoolean("rfq_cffex_continuous_covers") : true;
    if (!effectiveQuote && cfg.enable_rfq_response) {
        diag.warn(fmt::format("{} enable_rfq_response=true requires quoting_mode=quote — "
                              "forced OFF under buy_sell (RFQ observe/audit only)", path));
        cfg.enable_rfq_response = false;
    }
    if (cfg.rfq_response_window_ms <= 0) cfg.rfq_response_window_ms = 5000.0;
    if (cfg.rfq_min_hold_ms < 0) cfg.rfq_min_hold_ms = 0.0;
    if (cfg.rfq_min_hold_ms >= cfg.rfq_response_window_ms) {
        diag.warn(fmt::format("{} rfq_min_hold_ms({}) must be < rfq_response_window_ms({}) — clamped",
                              path, cfg.rfq_min_hold_ms, cfg.rfq_response_window_ms));
        cfg.rfq_min_hold_ms = cfg.rfq_response_window_ms * 0.5;
    }
    if (cfg.rfq_max_spread < 0) cfg.rfq_max_spread = 0.0;
    if (cfg.rfq_min_qty < 1.0) cfg.rfq_min_qty = 1.0;
    if (cfg.rfq_warn_ms < 0 || cfg.rfq_warn_ms >= cfg.rfq_response_window_ms) {
        diag.warn(fmt::format("{} rfq_warn_ms({}) must be in [0, rfq_response_window_ms={}) — reset to 0.4*window",
                              path, cfg.rfq_warn_ms, cfg.rfq_response_window_ms));
        cfg.rfq_warn_ms = cfg.rfq_response_window_ms * 0.4;
    }

    if (effectiveQuote && cfg.max_side_orders != 1) {
        cfg.quoting_config_valid = false;
        diag.warn(fmt::format("{} quoting_mode=quote requires max_side_orders == 1 "
                              "(got {}) — new quotes disabled; no buy_sell fallback",
                              path, cfg.max_side_orders));
    }

    cfg.enable_offset_guard = node->has("enable_offset_guard") ? node->getBoolean("enable_offset_guard") : false;
    cfg.scale_factor = node->has("scale_factor") ? node->getDouble("scale_factor") : 1.0;
    cfg.min_intra_update_period_ms = node->has("min_intra_update_period_ms") ? node->getDouble("min_intra_update_period_ms") : 0.0;
    cfg.cautious_flipping = node->has("cautious_flipping") ? node->getBoolean("cautious_flipping") : false;
    cfg.cancel_buffer = node->has("cancel_buffer") ? node->getInt32("cancel_buffer") : 0;
    cfg.cancel_soft_max = node->has("cancel_soft_max") ? node->getInt32("cancel_soft_max") : 0;
    cfg.reject_max_new_orders = node->has("reject_max_new_orders") ? node->getInt32("reject_max_new_orders") : -1;
    cfg.hard_flat_after_n_new_orders = node->has("hard_flat_after_n_new_orders") ? node->getInt32("hard_flat_after_n_new_orders") : 0;
    cfg.enable_ioc = node->has("enable_ioc") ? node->getBoolean("enable_ioc") : false;
    cfg.enable_send_fail_retry = node->has("enable_send_fail_retry")
        ? node->getBoolean("enable_send_fail_retry") : true;
    cfg.send_fail_max_retries = node->has("send_fail_max_retries")
        ? node->getUInt32("send_fail_max_retries") : 5;
    cfg.send_fail_retry_delay_ms = node->has("send_fail_retry_delay_ms")
        ? node->getDouble("send_fail_retry_delay_ms") : 400.0;
    cfg.order_delay_ms = node->has("order_delay_ms") ? node->getDouble("order_delay_ms") : 0.0;
    if (cfg.order_delay_ms > 0) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "{}.order_delay_ms={} set but order delay is not implemented yet — value ignored",
            path, cfg.order_delay_ms);
        cfg.order_delay_ms = 0.0;
    }
    if (emptyCfg) emptyCfg->release();
    return cfg;
}

} // namespace wt_option
