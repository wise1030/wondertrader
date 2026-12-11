/*!
 * \file test_oqm_config_loader.cpp
 * \brief T3.3/T3.4 (remediation) OQM config loader golden tests:
 *  1. Missing orderManager / option / future nodes still yield the SAFE
 *     loader defaults (futures: buy_sell + quote API off) — not struct
 *     defaults.
 *  2. An invalid quote_style falls back to buy_sell (order path) with a
 *     warning — never silently to paired.
 *  3. Full-field option/future configs parse field-by-field equivalently
 *     (golden lock for both sides).
 *  4. Unknown keys are reported exactly once.
 */
#include "../OqmConfigLoader.h"
#include "../OptionQuoteManager.h"

#include <cstdio>
#include <cstdlib>

#include "WTSVariant.hpp"

USING_NS_WTP;
using namespace wt_option;

static int g_failures = 0;
static void check(bool cond, const char* what) {
    if (cond) std::printf("  OK   %s\n", what);
    else { std::printf("  FAIL %s\n", what); ++g_failures; }
}

static void test_missing_nodes_safe_defaults()
{
    std::printf("=== test_missing_nodes_safe_defaults ===\n");
    ParseDiagnostics diag;

    // Missing future node → futures-safe defaults (T3.3)
    auto fut = parseOqmConfig(nullptr, /*isFuture=*/true, diag);
    check(fut.quote_style == OptionQuoteManager::Config::QS_BUYSELL,
          "missing future node -> quote_style=buy_sell");
    check(fut.enable_quote_api == false,
          "missing future node -> enable_quote_api=false");
    check(fut.max_position == 10, "missing future node -> max_position=10");
    check(fut.check_potential_position == true,
          "missing future node -> check_potential_position=true");
    check(fut.max_side_orders == 1, "missing future node -> max_side_orders=1");

    // Missing option node → option defaults (paired + quote API on)
    auto opt = parseOqmConfig(nullptr, /*isFuture=*/false, diag);
    check(opt.quote_style == OptionQuoteManager::Config::QS_PAIRED,
          "missing option node -> quote_style=paired");
    check(opt.enable_quote_api == true,
          "missing option node -> enable_quote_api=true");
    check(opt.max_position == 50, "missing option node -> max_position=50");
}

static void test_invalid_quote_style_falls_back()
{
    std::printf("=== test_invalid_quote_style_falls_back ===\n");
    ParseDiagnostics diag;
    WTSVariant* n = WTSVariant::createObject();
    n->append("quote_style", "buy_sell ");   // trailing space = invalid

    auto fut = parseOqmConfig(n, /*isFuture=*/true, diag);
    check(fut.quote_style == OptionQuoteManager::Config::QS_BUYSELL,
          "invalid style on future -> buy_sell (order path)");
    check(diag.unknownKeys == 0, "invalid style is not an unknown key");

    // An invalid style on an OPTION must also land on the order path,
    // never silently on the combined-quote API.
    WTSVariant* n2 = WTSVariant::createObject();
    n2->append("quote_style", "PaiRed");
    auto opt = parseOqmConfig(n2, /*isFuture=*/false, diag);
    check(opt.quote_style == OptionQuoteManager::Config::QS_BUYSELL,
          "invalid style on option -> buy_sell (never silent paired)");

    // Explicit valid values are honored on both sides.
    WTSVariant* n3 = WTSVariant::createObject();
    n3->append("quote_style", "paired");
    auto fut2 = parseOqmConfig(n3, /*isFuture=*/true, diag);
    check(fut2.quote_style == OptionQuoteManager::Config::QS_PAIRED,
          "explicit paired on future is honored");

    n->release(); n2->release(); n3->release();
}

static void test_full_field_golden()
{
    std::printf("=== test_full_field_golden ===\n");
    // option side, every oqmCommon key explicit
    WTSVariant* o = WTSVariant::createObject();
    o->append("max_side_orders", 3u);
    o->append("max_position", 77u);
    o->append("time_in_force_ms", 12345.0);
    o->append("enable_quote_api", true);
    o->append("avoid_trade", true);
    o->append("check_potential_position", true);
    o->append("quote_style", "paired");
    o->append("enable_offset_guard", true);
    o->append("wait_for_cancels", true);
    o->append("cancel_ack_timeout_ms", 2500.0);
    o->append("cancel_max_retries", 5u);
    o->append("presumed_dead_ttl_sec", 12.0);
    o->append("cancel_buffer", 7);
    o->append("cancel_soft_max", 4);
    o->append("reject_max_new_orders", 99);
    o->append("reject_release_sec", 111.0);
    o->append("min_intra_update_period_ms", 33.0);
    o->append("cautious_flipping", true);
    o->append("scale_factor", 1.5);
    o->append("enable_ioc", true);
    o->append("max_cancels_allowed", 500);
    o->append("hard_flat_after_n_fills", 6);
    o->append("hard_flat_after_n_new_orders", 8);
    // (max_open_per_expiry_day belongs to orderManager.riskFilters.option,
    //  NOT the OQM block — T1.4 riskFilter schema.)
    ParseDiagnostics diag;
    auto c = parseOqmConfig(o, /*isFuture=*/false, diag);
    check(diag.unknownKeys == 0, "all explicit option keys accepted by schema");
    check(c.max_side_orders == 3 && c.max_position == 77
          && static_cast<int>(c.time_in_force_ms) == 12345
          && c.enable_quote_api && c.avoid_trade && c.check_potential_position
          && c.quote_style == OptionQuoteManager::Config::QS_PAIRED
          && c.enable_offset_guard && c.wait_for_cancels
          && static_cast<int>(c.cancel_ack_timeout_ms) == 2500
          && c.cancel_max_retries == 5
          && c.presumed_dead_ttl_sec == 12.0
          && c.cancel_buffer == 7 && c.cancel_soft_max == 4
          && c.reject_max_new_orders == 99
          && c.reject_release_sec == 111.0
          && c.min_intra_update_period_ms == 33.0
          && c.cautious_flipping && c.scale_factor == 1.5 && c.enable_ioc
          && c.max_cancels_allowed == 500
          && c.hard_flat_after_n_fills == 6
          && c.hard_flat_after_n_new_orders == 8,
          "option full-field golden: every value parsed");
    o->release();

    // future side: same keys, buy_sell, quote API forced off by default
    WTSVariant* f = WTSVariant::createObject();
    f->append("quote_style", "buy_sell");
    f->append("max_cancels_allowed", 500);
    f->append("cancel_buffer", 30);
    f->append("cancel_soft_max", 400);
    f->append("enable_quote_api", false);
    ParseDiagnostics diag2;
    auto f2 = parseOqmConfig(f, /*isFuture=*/true, diag2);
    check(diag2.unknownKeys == 0, "future keys accepted by schema");
    check(f2.quote_style == OptionQuoteManager::Config::QS_BUYSELL
          && !f2.enable_quote_api
          && f2.max_cancels_allowed == 500
          && f2.cancel_buffer == 30 && f2.cancel_soft_max == 400,
          "future golden: buy_sell + cap fields parsed");
    f->release();
}

static void test_unknown_key_reported()
{
    std::printf("=== test_unknown_key_reported ===\n");
    WTSVariant* n = WTSVariant::createObject();
    n->append("quote_styel", "paired");   // typo
    ParseDiagnostics diag;
    parseOqmConfig(n, /*isFuture=*/false, diag);
    check(diag.unknownKeys == 1, "typo'd key reported exactly once");
    n->release();

    // Ch.19 #3 (D5 finalized): leave_outer_orders removed from schema.
    WTSVariant* d5 = WTSVariant::createObject();
    d5->append("leave_outer_orders", true);
    ParseDiagnostics diag2;
    parseOqmConfig(d5, /*isFuture=*/false, diag2);
    check(diag2.unknownKeys == 1, "Ch.19 D5: leave_outer_orders rejected as dead key");
    d5->release();

    // Ch.19 #3: right_flag is programmatically injected (OptionTradingGrid),
    // never read from config — rejected on both sides.
    WTSVariant* rf = WTSVariant::createObject();
    rf->append("right_flag", 1);
    ParseDiagnostics diag3;
    parseOqmConfig(rf, /*isFuture=*/false, diag3);
    parseOqmConfig(rf, /*isFuture=*/true, diag3);
    check(diag3.unknownKeys == 2, "Ch.19 #3: right_flag rejected on option & future");
    rf->release();
}

int main() {
    test_missing_nodes_safe_defaults();
    test_invalid_quote_style_falls_back();
    test_full_field_golden();
    test_unknown_key_reported();
    if (g_failures == 0) {
        std::printf("ALL OQM CONFIG LOADER TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
