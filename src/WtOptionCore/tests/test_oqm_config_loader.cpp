/*!
 * \file test_oqm_config_loader.cpp
 * \brief quoting_mode truth-table and legacy migration golden tests.
 */

#include "config/OqmConfigLoader.h"
#include "quote/OptionQuoteManager.h"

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

static bool isQuote(const OptionQuoteManager::Config& cfg) {
    return cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED;
}

static void test_no_keys_safe_default()
{
    std::printf("=== no new/legacy keys -> buy_sell on BOTH sides ===\n");
    for (bool isFuture : {false, true}) {
        ParseDiagnostics diag;
        auto cfg = parseOqmConfig(nullptr, isFuture, diag);
        check(!isQuote(cfg), isFuture ? "missing future -> buy_sell" : "missing option -> buy_sell");
        check(!cfg.enable_quote_api, "legacy mirror off");
        check(cfg.quoting_config_valid, "default configuration valid");
    }
}

static void test_explicit_new_mode()
{
    std::printf("=== explicit quoting_mode ===\n");
    WTSVariant* q = WTSVariant::createObject();
    q->append("quoting_mode", "quote");
    ParseDiagnostics dq;
    auto quote = parseOqmConfig(q, false, dq);
    check(isQuote(quote) && quote.enable_quote_api, "option quote");
    check(quote.quoting_config_valid, "quote max_side default 1 valid");
    q->release();

    WTSVariant* fq = WTSVariant::createObject();
    fq->append("quoting_mode", "quote");
    ParseDiagnostics dfq;
    auto futureQuote = parseOqmConfig(fq, true, dfq);
    check(isQuote(futureQuote), "future quote supported");
    fq->release();

    WTSVariant* b = WTSVariant::createObject();
    b->append("quoting_mode", "buy_sell");
    ParseDiagnostics db;
    auto buySell = parseOqmConfig(b, true, db);
    check(!isQuote(buySell) && !buySell.enable_quote_api, "explicit buy_sell");
    b->release();
}

static void test_invalid_and_conflict()
{
    std::printf("=== invalid value and new/legacy conflict ===\n");
    WTSVariant* invalid = WTSVariant::createObject();
    invalid->append("quoting_mode", "quotoe");
    ParseDiagnostics di;
    auto cfg = parseOqmConfig(invalid, false, di);
    check(!isQuote(cfg), "invalid quoting_mode parses safe buy_sell");
    check(!di.warnings.empty(), "invalid quoting_mode warns");
    invalid->release();

    WTSVariant* conflict = WTSVariant::createObject();
    conflict->append("quoting_mode", "buy_sell");
    conflict->append("quote_style", "paired");
    conflict->append("enable_quote_api", true);
    ParseDiagnostics dc;
    auto resolved = parseOqmConfig(conflict, false, dc);
    check(!isQuote(resolved), "quoting_mode wins over legacy quote");
    check(!dc.warnings.empty(), "conflict warns");
    conflict->release();
}

static void test_legacy_explicit_mapping()
{
    std::printf("=== explicit legacy keys migrate once ===\n");
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quote_style", "paired");
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(isQuote(cfg), "paired+true -> quote");
        n->release();
    }
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quote_style", "paired");
        n->append("enable_quote_api", false);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, true, d);
        check(!isQuote(cfg), "paired+false -> buy_sell");
        n->release();
    }
    {
        // Production future shape: only enable_quote_api=true is explicit.
        // Legacy effective quote_style for futures is buy_sell.
        WTSVariant* n = WTSVariant::createObject();
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, true, d);
        check(!isQuote(cfg), "future enable=true without paired -> buy_sell");
        n->release();
    }
    {
        // Option legacy default style is paired, so an explicit API=true maps
        // to quote. No keys at all remains the new safe buy_sell default.
        WTSVariant* n = WTSVariant::createObject();
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(isQuote(cfg), "option enable=true legacy default paired -> quote");
        n->release();
    }
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quote_style", "PaiRed");
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(!isQuote(cfg), "invalid legacy style -> buy_sell");
        check(!d.warnings.empty(), "invalid legacy style warns");
        n->release();
    }
}

static void test_quote_pair_constraint()
{
    std::printf("=== quote requires exactly one current desired pair ===\n");
    for (uint32_t maxSide : {0u, 2u}) {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quoting_mode", "quote");
        n->append("max_side_orders", maxSide);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(isQuote(cfg), "mode remains quote");
        check(!cfg.quoting_config_valid, "invalid pair cardinality disables new quotes");
        check(!d.warnings.empty(), "invalid cardinality warns");
        n->release();
    }
}

static void test_full_field_golden()
{
    std::printf("=== full option/future golden ===\n");
    WTSVariant* o = WTSVariant::createObject();
    o->append("quoting_mode", "buy_sell");
    o->append("max_side_orders", 3u);
    o->append("max_position", 77u);
    o->append("time_in_force_ms", 12345.0);
    o->append("avoid_trade", true);
    o->append("check_potential_position", true);
    o->append("enable_offset_guard", true);
    o->append("wait_for_cancels", true);
    o->append("cancel_ack_timeout_ms", 2500.0);
    o->append("cancel_max_retries", 5);
    o->append("presumed_dead_ttl_sec", 12.0);
    o->append("cancel_buffer", 5);
    o->append("cancel_soft_max", 4);
    o->append("reject_max_new_orders", 9);
    o->append("reject_release_sec", 111.0);
    o->append("min_intra_update_period_ms", 3.0);
    o->append("cautious_flipping", true);
    o->append("scale_factor", 1.0);
    o->append("enable_ioc", true);
    o->append("max_cancels_allowed", 500);
    o->append("hard_flat_after_n_fills", 6);
    o->append("hard_flat_after_n_new_orders", 8);
    o->append("enable_send_fail_retry", true);
    o->append("send_fail_max_retries", 5u);
    o->append("send_fail_retry_delay_ms", 400.0);
    ParseDiagnostics diag;
    auto c = parseOqmConfig(o, false, diag);
    check(diag.unknownKeys == 0, "all explicit option keys accepted by schema");
    check(!isQuote(c) && c.max_side_orders == 3 && c.max_position == 77
          && c.avoid_trade && c.check_potential_position
          && c.enable_offset_guard && c.wait_for_cancels
          && c.cancel_ack_timeout_ms == 2500.0 && c.cancel_max_retries == 5
          && c.presumed_dead_ttl_sec == 12.0 && c.cancel_buffer == 5
          && c.cancel_soft_max == 4 && c.reject_max_new_orders == 9
          && c.reject_release_sec == 111.0 && c.min_intra_update_period_ms == 3.0
          && c.cautious_flipping && c.enable_ioc && c.max_cancels_allowed == 500
          && c.hard_flat_after_n_fills == 6 && c.hard_flat_after_n_new_orders == 8
          && c.enable_send_fail_retry && c.send_fail_max_retries == 5
          && c.send_fail_retry_delay_ms == 400.0,
          "option full-field golden parsed");
    o->release();

    WTSVariant* f = WTSVariant::createObject();
    f->append("quoting_mode", "buy_sell");
    f->append("max_cancels_allowed", 500);
    f->append("cancel_buffer", 30);
    f->append("cancel_soft_max", 400);
    ParseDiagnostics diag2;
    auto f2 = parseOqmConfig(f, true, diag2);
    check(diag2.unknownKeys == 0, "future keys accepted by schema");
    check(!isQuote(f2) && !f2.enable_quote_api
          && f2.max_cancels_allowed == 500 && f2.cancel_buffer == 30
          && f2.cancel_soft_max == 400,
          "future golden parsed");
    f->release();
}

static void test_unknown_key_reported()
{
    std::printf("=== unknown keys ===\n");
    WTSVariant* n = WTSVariant::createObject();
    n->append("quote_styel", "paired");
    ParseDiagnostics diag;
    parseOqmConfig(n, false, diag);
    check(diag.unknownKeys == 1, "typo'd key reported exactly once");
    n->release();

    WTSVariant* d5 = WTSVariant::createObject();
    d5->append("leave_outer_orders", true);
    ParseDiagnostics diag2;
    parseOqmConfig(d5, false, diag2);
    check(diag2.unknownKeys == 1, "dead key rejected");
    d5->release();

    WTSVariant* rf = WTSVariant::createObject();
    rf->append("right_flag", 1);
    ParseDiagnostics diag3;
    parseOqmConfig(rf, false, diag3);
    parseOqmConfig(rf, true, diag3);
    check(diag3.unknownKeys == 2, "right_flag rejected on option & future");
    rf->release();
}

static void test_future_legacy_never_quote()
{
    std::printf("=== P1-2: futures legacy paired+true stays buy_sell ===\n");
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quote_style", "paired");
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, true, d);
        check(!isQuote(cfg), "future paired+true legacy -> buy_sell");
        check(!cfg.enable_quote_api, "future legacy mirror off");
        check(!d.warnings.empty(), "future legacy quote downgrade warns");
        n->release();
    }
    {
        // The explicit new key still wins — futures CAN quote when declared.
        WTSVariant* n = WTSVariant::createObject();
        n->append("quoting_mode", "quote");
        n->append("quote_style", "paired");
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, true, d);
        check(isQuote(cfg), "future quoting_mode=quote still enables quote");
        n->release();
    }
    {
        // Option side is unchanged.
        WTSVariant* n = WTSVariant::createObject();
        n->append("quote_style", "paired");
        n->append("enable_quote_api", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(isQuote(cfg), "option paired+true legacy still -> quote");
        n->release();
    }
}

static void test_rfq_config_gate()
{
    std::printf("=== P3: RFQ config gate ===\n");
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quoting_mode", "buy_sell");
        n->append("enable_rfq_response", true);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(d.unknownKeys == 0, "RFQ keys registered in schema");
        check(!cfg.enable_rfq_response, "buy_sell forces enable_rfq_response OFF");
        check(!d.warnings.empty(), "buy_sell + enable_rfq_response=true warns");
        n->release();
    }
    {
        WTSVariant* n = WTSVariant::createObject();
        n->append("quoting_mode", "quote");
        n->append("enable_rfq_response", true);
        n->append("rfq_pair_counts_as_continuous", true);
        n->append("rfq_max_inflight_replaces", 6u);
        n->append("rfq_max_responses_per_sec", 5u);
        n->append("rfq_response_window_ms", 4000.0);
        n->append("rfq_warn_ms", 1500.0);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(d.unknownKeys == 0 && cfg.enable_rfq_response && cfg.rfq_pair_counts_as_continuous,
              "quote mode enables RFQ response and pair reuse flag");
        check(cfg.rfq_max_inflight_replaces == 6 && cfg.rfq_max_responses_per_sec == 5
              && cfg.rfq_response_window_ms == 4000.0 && cfg.rfq_warn_ms == 1500.0,
              "RFQ rate/window fields parsed");
        n->release();
    }
    {
        // P4.1: rfq_min_hold_ms / rfq_max_spread / rfq_min_qty schema + clamp
        WTSVariant* n = WTSVariant::createObject();
        n->append("quoting_mode", "quote");
        n->append("rfq_response_window_ms", 4000.0);
        n->append("rfq_min_hold_ms", 2500.0);
        n->append("rfq_max_spread", 12.0);
        n->append("rfq_min_qty", 3.0);
        ParseDiagnostics d;
        auto cfg = parseOqmConfig(n, false, d);
        check(d.unknownKeys == 0, "P4.1 RFQ obligation keys accepted by schema");
        check(cfg.rfq_min_hold_ms == 2500.0 && cfg.rfq_max_spread == 12.0 && cfg.rfq_min_qty == 3.0,
              "P4.1 minHold/maxSpread/minQty parsed");
        n->release();

        WTSVariant* bad = WTSVariant::createObject();
        bad->append("rfq_min_hold_ms", 9000.0);   // >= window 5000 -> clamp + warn
        ParseDiagnostics db;
        auto cb = parseOqmConfig(bad, false, db);
        check(cb.rfq_min_hold_ms < cb.rfq_response_window_ms && !db.warnings.empty(),
              "rfq_min_hold_ms >= window clamped with warning");
        bad->release();
    }
    {
        // v6.3: CFFEX 连续报价窗口覆盖开关（默认 true，显式 false 可关，Schema 注册无 unknownKeys）
        WTSVariant* defNode = WTSVariant::createObject();
        defNode->append("quoting_mode", "quote");
        ParseDiagnostics dd;
        auto dc = parseOqmConfig(defNode, false, dd);
        check(dc.rfq_cffex_continuous_covers, "rfq_cffex_continuous_covers defaults true");
        defNode->release();

        WTSVariant* offNode = WTSVariant::createObject();
        offNode->append("quoting_mode", "quote");
        offNode->append("rfq_cffex_continuous_covers", false);
        ParseDiagnostics dof;
        auto oc = parseOqmConfig(offNode, false, dof);
        check(!oc.rfq_cffex_continuous_covers && dof.unknownKeys == 0,
              "rfq_cffex_continuous_covers=false parsed without schema unknown key");
        offNode->release();
    }
    {
        // rfq_warn_ms：默认 2000ms、显式值解析、越界收敛并告警
        WTSVariant* defN = WTSVariant::createObject();
        ParseDiagnostics d0;
        auto c0 = parseOqmConfig(defN, false, d0);
        check(c0.rfq_warn_ms == 2000.0, "rfq_warn_ms default 2000ms");
        defN->release();

        WTSVariant* n = WTSVariant::createObject();
        n->append("rfq_warn_ms", 1500.0);
        ParseDiagnostics d;
        auto c = parseOqmConfig(n, false, d);
        check(c.rfq_warn_ms == 1500.0, "rfq_warn_ms explicit 1500ms parsed");
        n->release();

        WTSVariant* bad = WTSVariant::createObject();
        bad->append("rfq_response_window_ms", 5000.0);
        bad->append("rfq_warn_ms", 6000.0);
        ParseDiagnostics db;
        auto cb = parseOqmConfig(bad, false, db);
        check(cb.rfq_warn_ms == 2000.0 && !db.warnings.empty(),
              "rfq_warn_ms >= window reset to 0.4*window with warning");
        bad->release();
    }
}

static void test_rfq_policy_scope_single_source()
{
    std::printf("=== P4.2: RFQ strategy-policy vs per-OQM scope single source ===\n");
    // 1) 策略级 5 键在 option 下合法且生效
    WTSVariant* o = WTSVariant::createObject();
    o->append("quoting_mode", "quote");
    o->append("enable_rfq_response", true);
    o->append("rfq_max_inflight_replaces", 7.0);
    o->append("rfq_max_responses_per_sec", 9.0);
    o->append("rfq_response_window_ms", 6000.0);
    o->append("rfq_warn_ms", 1800.0);
    ParseDiagnostics do_;
    auto oc = parseOqmConfig(o, false, do_);
    check(do_.unknownKeys == 0 && oc.enable_rfq_response
          && oc.rfq_max_inflight_replaces == 7 && oc.rfq_max_responses_per_sec == 9
          && oc.rfq_response_window_ms == 6000.0 && oc.rfq_warn_ms == 1800.0,
          "5 strategy RFQ policy keys accepted and parsed on orderManager.option");
    o->release();

    // 2) 同样 5 键放到 future 下：schema 判 5 个 unknown，Loader 另给明确 WARN，且不读取其值
    WTSVariant* f = WTSVariant::createObject();
    f->append("quoting_mode", "quote");
    f->append("enable_rfq_response", true);
    f->append("rfq_max_inflight_replaces", 99.0);
    f->append("rfq_max_responses_per_sec", 99.0);
    f->append("rfq_response_window_ms", 9999.0);
    f->append("rfq_warn_ms", 1111.0);
    ParseDiagnostics df;
    auto fc = parseOqmConfig(f, true, df);
    check(df.unknownKeys == 5, "5 strategy RFQ policy keys reported as unknown on orderManager.future");
    check(!df.warnings.empty(), "future strategy RFQ policy keys emit explicit loader warning");
    check(!fc.enable_rfq_response && fc.rfq_max_inflight_replaces == 4
          && fc.rfq_max_responses_per_sec == 2 && fc.rfq_response_window_ms == 5000.0
          && fc.rfq_warn_ms == 2000.0,
          "future node does NOT read strategy-level RFQ values (keeps defaults before master sync)");
    f->release();

    // 3) future 下 5 个 OQM 本地执行参数仍合法且解析
    WTSVariant* fl = WTSVariant::createObject();
    fl->append("rfq_min_hold_ms", 1200.0);
    fl->append("rfq_max_spread", 3.5);
    fl->append("rfq_min_qty", 2.0);
    fl->append("rfq_pair_counts_as_continuous", true);
    fl->append("rfq_cffex_continuous_covers", false);
    ParseDiagnostics dfl;
    auto fcl = parseOqmConfig(fl, true, dfl);
    check(dfl.unknownKeys == 0 && fcl.rfq_min_hold_ms == 1200.0 && fcl.rfq_max_spread == 3.5
          && fcl.rfq_min_qty == 2.0 && fcl.rfq_pair_counts_as_continuous && !fcl.rfq_cffex_continuous_covers,
          "per-OQM local RFQ keys remain valid on orderManager.future");
    fl->release();

    // 4) Config::applyRfqSharedPolicy 同步窗口/总开关并强制 minHold < window，且不动本地价差/数量义务
    OptionQuoteManager::Config c;
    c.rfq_min_hold_ms = 4500.0;
    c.rfq_max_spread = 2.5;
    c.rfq_min_qty = 3.0;
    c.applyRfqSharedPolicy(3000.0, true);
    check(c.rfq_response_window_ms == 3000.0 && c.enable_rfq_response
          && c.rfq_min_hold_ms == 1500.0 && c.rfq_min_hold_ms < c.rfq_response_window_ms
          && c.rfq_max_spread == 2.5 && c.rfq_min_qty == 3.0,
          "applyRfqSharedPolicy syncs window/enable and re-clamps minHold preserving local spread/qty");
    c.applyRfqSharedPolicy(-5.0, false);
    check(c.rfq_response_window_ms == 5000.0 && !c.enable_rfq_response,
          "applyRfqSharedPolicy invalid window falls back to 5000ms");
}

int main() {
    test_no_keys_safe_default();
    test_future_legacy_never_quote();
    test_explicit_new_mode();
    test_invalid_and_conflict();
    test_legacy_explicit_mapping();
    test_quote_pair_constraint();
    test_full_field_golden();
    test_unknown_key_reported();
    test_rfq_config_gate();
    test_rfq_policy_scope_single_source();
    if (g_failures == 0) {
        std::printf("ALL OQM CONFIG LOADER TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
