#include "OqmConfigLoader.h"
#include "ComponentSchemas.h"
#include "WTSLogger.h"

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
    cfg.enable_quote_api = node->has("enable_quote_api") ? node->getBoolean("enable_quote_api") : !isFuture;
    cfg.avoid_trade = node->has("avoid_trade") ? node->getBoolean("avoid_trade") : false;
    cfg.check_potential_position = node->has("check_potential_position")
        ? node->getBoolean("check_potential_position") : isFuture;
    cfg.wait_for_cancels = node->has("wait_for_cancels") ? node->getBoolean("wait_for_cancels") : false;
    cfg.cancel_ack_timeout_ms = node->has("cancel_ack_timeout_ms") ? node->getDouble("cancel_ack_timeout_ms") : 2000;
    cfg.cancel_max_retries = node->has("cancel_max_retries") ? node->getUInt32("cancel_max_retries") : 3;
    cfg.presumed_dead_ttl_sec = node->has("presumed_dead_ttl_sec") ? node->getDouble("presumed_dead_ttl_sec") : 10.0;
    cfg.max_cancels_allowed = node->has("max_cancels_allowed") ? node->getInt32("max_cancels_allowed") : 0;
    cfg.hard_flat_after_n_fills = node->has("hard_flat_after_n_fills") ? node->getInt32("hard_flat_after_n_fills") : 0;
    cfg.reject_release_sec = node->has("reject_release_sec") ? node->getDouble("reject_release_sec") : 300.0;

    std::string qs = node->has("quote_style") ? node->getCString("quote_style") : "";
    if (qs.empty()) {
        // Missing key: intentional per-side defaults (options paired, futures
        // buy_sell) — unchanged from the 2026-12-10 safe defaults.
        cfg.quote_style = isFuture ? OptionQuoteManager::Config::QS_BUYSELL
                                   : OptionQuoteManager::Config::QS_PAIRED;
    } else if (qs == "buy_sell") {
        cfg.quote_style = OptionQuoteManager::Config::QS_BUYSELL;
    } else if (qs == "paired") {
        cfg.quote_style = OptionQuoteManager::Config::QS_PAIRED;
    } else {
        // T3.3 (remediation): an UNRECOGNIZED value must never silently fall
        // through to paired — a typo'd style on an option would route live
        // quotes into the combined-quote API with garbage semantics. The
        // order path is always safe, so fall back to buy_sell and warn.
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "{}.quote_style='{}' is not one of paired/buy_sell — "
            "falling back to buy_sell (order path)",
            path, qs);
        cfg.quote_style = OptionQuoteManager::Config::QS_BUYSELL;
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
