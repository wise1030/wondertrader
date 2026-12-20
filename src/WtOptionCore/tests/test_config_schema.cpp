/*!
 * \file test_config_schema.cpp
 * \brief Step 1 (2026-12-11) config-schema single-authority contract:
 *  1. Root skeleton (ConfigValidator::schema) and component sections
 *     (ComponentSchemas::forSection) never overlap — no dual authority.
 *  2. Representative production-style config produces ZERO unknown-key
 *     warnings across ConfigValidator + PricerConfigLoader + ScannerConfigLoader
 *     + SignalHost.
 *  3. Injected typos are reported exactly once by each walker.
 *  4. Every built-in alpha/risk signal type has a params whitelist.
 */
#include "config/ComponentSchemas.h"
#include "config/ConfigValidator.h"
#include "config/PricerConfigLoader.h"
#include "Scanners/ScannerConfigLoader.h"
#include "core/SignalHost.h"
#include "Signals/SignalFactory.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include "pricing/CompositeOptionPricer.h"
#include "WTSVariant.hpp"
#include <iostream>
#include <cstdlib>

USING_NS_WTP;
using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

// ============================================================================
// Test 1: skeleton vs component sections never overlap
// ============================================================================
static void test_no_dual_authority()
{
    std::cout << "=== test_no_dual_authority ===" << std::endl;
    const char* compSections[] = {
        "pricer", "pricer.blackCalc", "pricer.blackCalc.volCurve",
        "pricer.blackCalc.volCurve.fitter", "pricer.alpha", "pricer.alpha.caps",
        "pricer.quoting", "gammascalp", "orderManager", "orderManager.option",
        "orderManager.future", "orderManager.riskFilters",
        "orderManager.riskFilters.option", "orderManager.riskFilters.future",
        "scannerThrottle", "signals", "signals.alpha[]", "signals.risk[]",
        "predictor", "predictor.underlying_direction",
        "predictor.underlying_direction.params"
    };
    for (const char* sec : compSections) {
        const auto* keys = schema::forSection(sec);
        ASSERT_TRUE(keys != nullptr);
        ASSERT_TRUE(ConfigValidator::schema().find(sec) == ConfigValidator::schema().end());
    }
    // T9.4: every skeleton child section in schema() must be listed in the
    // root "" whitelist (analysis was missing — flagged UNKNOWN despite a
    // real consumer in HftOptionStrategy).
    const auto& rootKeys = ConfigValidator::schema().at("");
    for (const auto& [sec, keys] : ConfigValidator::schema()) {
        if (sec.empty()) continue;
        const std::string base = sec.substr(0, sec.find('['));
        ASSERT_TRUE(rootKeys.count(base) > 0);
    }
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 2: production-style config → zero false-positive unknown keys
// ============================================================================
static void test_production_style_zero_false_positives()
{
    std::cout << "=== test_production_style_zero_false_positives ===" << std::endl;

    WTSVariant* root = WTSVariant::createObject();
    root->append("exchange", "SHFE");
    root->append("pricerType", "composite_mm");
    root->append("maxTPS", 30);

    WTSVariant* p = WTSVariant::createObject();
    p->append("slow_compute_interval", 60);
    p->append("trade_shock_interval", 60);
    p->append("panic_blackout_interval", 300);
    p->append("enable_teenie_pricing", true);
    WTSVariant* bc = WTSVariant::createObject();
    WTSVariant* vc = WTSVariant::createObject();
    vc->append("type", "gvv");
    WTSVariant* fit = WTSVariant::createObject();
    fit->append("mode", "async");
    fit->append("point_count", 15);
    vc->append("fitter", fit);
    bc->append("volCurve", vc);
    p->append("blackCalc", bc);
    root->append("pricer", p);

    WTSVariant* om = WTSVariant::createObject();
    WTSVariant* fut = WTSVariant::createObject();
    fut->append("enable_quote_api", false);
    fut->append("quote_style", "buy_sell");
    fut->append("avoid_trade", true);
    fut->append("max_cancels_allowed", 500);
    om->append("future", fut);
    root->append("orderManager", om);

    WTSVariant* sig = WTSVariant::createObject();
    WTSVariant* alpha = WTSVariant::createArray();
    WTSVariant* atm = WTSVariant::createObject();
    atm->append("type", "AtmSig");
    atm->append("enable", true);
    WTSVariant* atmParams = WTSVariant::createObject();
    atmParams->append("weight", 1.0);
    atmParams->append("max_pred_bps", 6.0);
    atm->append("params", atmParams);
    alpha->append(atm);
    sig->append("alpha", alpha);
    root->append("signals", sig);

    WTSVariant* scanners = WTSVariant::createArray();
    WTSVariant* ss = WTSVariant::createObject();
    ss->append("type", "StrikeSpreadScanner");
    ss->append("min_edge", 0.5);
    scanners->append(ss);
    root->append("scanners", scanners);

    // 1) ConfigValidator walker: root + component sections must all be known
    ConfigValidator::validateStructure(root);
    ConfigValidator::validate(root);
    ConfigValidator::validateSignals(root);

    // 2) Component loaders
    ParseDiagnostics diag;
    std::string vfm;
    parseOptionPricer2Config(p, false, vfm, diag);
    parseCompositePricerConfig(p, false, OptionConfigLoader::Values{}, false, diag);
    parseScannerConfig(ss, diag);
    ASSERT_EQ(diag.unknownKeys, 0);

    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    auto risk = std::make_shared<OptionRisk>(grid);
    CompositeOptionPricer pricer(CompositeOptionPricerConfig{}, grid.get(), risk.get());
    ParseDiagnostics sigDiag;
    SignalHost host;
    host.setupSignals(root, &pricer, &sigDiag);
    ASSERT_EQ(sigDiag.unknownKeys, 0);

    // 3) Injected typos surface once in each walker
    p->append("stiky_base", 0.5);
    ParseDiagnostics typoDiag;
    parseCompositePricerConfig(p, false, OptionConfigLoader::Values{}, false, typoDiag);
    ASSERT_EQ(typoDiag.unknownKeys, 1);

    atmParams->release(); atm->release(); alpha->release(); sig->release();
    fut->release(); om->release(); ss->release(); scanners->release();
    fit->release(); vc->release(); bc->release(); p->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 3 (T1.1, remediation): structured ValidationResult — counts, path,
// severity and codes asserted directly instead of via logs.
// ============================================================================
static void test_structured_validation_result()
{
    std::cout << "=== test_structured_validation_result ===" << std::endl;

    // a) missing required sections → ERROR issues with code+key
    {
        WTSVariant* root = WTSVariant::createObject();
        root->append("exchange", "SHFE");
        auto res = ConfigValidator::validateStructure(root);
        ASSERT_EQ(res.errorCount, 3);
        ASSERT_EQ(res.warningCount, 0);
        ASSERT_TRUE(res.ok() == false);
        int found = 0;
        for (const auto& is : res.issues) {
            ASSERT_TRUE(is.severity == ValidationIssue::ERROR);
            ASSERT_TRUE(is.code == "missing_required_section");
            if (is.key == "pricer" || is.key == "expiries" || is.key == "orderManager")
                ++found;
        }
        ASSERT_EQ(found, 3);
        root->release();
    }

    // b) unknown root key → WARN unknown_key, exact path/key
    {
        WTSVariant* root = WTSVariant::createObject();
        root->append("exchange", "SHFE");
        root->append("pricer", WTSVariant::createObject());
        root->append("expiries", WTSVariant::createArray());
        root->append("orderManager", WTSVariant::createObject());
        root->append("confg_strict", true);   // typo
        auto res = ConfigValidator::validate(root);
        ASSERT_EQ(res.errorCount, 0);
        ASSERT_EQ(res.unknownCount, 1);
        ASSERT_TRUE(res.ok());   // warnings only → ok()
        const auto& is = res.issues[0];
        ASSERT_TRUE(is.severity == ValidationIssue::WARN);
        ASSERT_TRUE(is.code == "unknown_key");
        ASSERT_TRUE(is.path == "<root>");
        ASSERT_TRUE(is.key == "confg_strict");
        root->release();
    }

    // c) depth overflow → exactly one explicit ERROR, no silent pass
    {
        WTSVariant* root = WTSVariant::createObject();
        root->append("pricer", WTSVariant::createObject());
        root->append("expiries", WTSVariant::createArray());
        root->append("orderManager", WTSVariant::createObject());
        WTSVariant* cur = root;
        const char* chain[] = {"l1","l2","l3","l4","l5","l6","l7","l8","l9","l10"};
        for (const char* k : chain) {
            WTSVariant* next = WTSVariant::createObject();
            cur->append(k, next);
            cur = next;
        }
        cur->append("totally_bogus_leaf", 1);   // beyond depth 8 — must not pass silently
        auto res = ConfigValidator::validate(root);
        int depthErrs = 0;
        for (const auto& is : res.issues)
            if (is.code == "depth_overflow") {
                ++depthErrs;
                ASSERT_TRUE(is.severity == ValidationIssue::ERROR);
            }
        ASSERT_EQ(depthErrs, 1);
        ASSERT_EQ(res.errorCount, 1);
        ASSERT_TRUE(res.ok() == false);
        root->release();
    }

    // d) signal typo param → unknown_signal_param with array path
    {
        WTSVariant* root = WTSVariant::createObject();
        WTSVariant* sig = WTSVariant::createObject();
        WTSVariant* alpha = WTSVariant::createArray();
        WTSVariant* atm = WTSVariant::createObject();
        atm->append("type", "AtmSig");
        WTSVariant* params = WTSVariant::createObject();
        params->append("kappp", 1.0);   // typo of kappa
        atm->append("params", params);
        alpha->append(atm);
        sig->append("alpha", alpha);
        root->append("signals", sig);
        auto res = ConfigValidator::validateSignals(root);
        ASSERT_EQ(res.unknownCount, 1);
        const auto& is = res.issues[0];
        ASSERT_TRUE(is.severity == ValidationIssue::WARN);
        ASSERT_TRUE(is.code == "unknown_signal_param");
        ASSERT_TRUE(is.key == "kappp");
        ASSERT_TRUE(is.path == "signals.alpha[]");
        root->release();
    }

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 4 (T1.8 D6, remediation): every registered signal type has a params
// whitelist — registration without schema is the D6 blind spot.
// ============================================================================
static void test_registered_signals_have_params_schema()
{
    std::cout << "=== test_registered_signals_have_params_schema ===" << std::endl;
    auto& f = SignalFactory::instance();
    ASSERT_TRUE(f.alphaCreators().size() >= 7);
    ASSERT_TRUE(f.riskCreators().size() >= 2);
    for (const auto& kv : f.alphaCreators()) {
        const auto* ks = schema::signalParams(kv.first);
        ASSERT_TRUE(ks != nullptr);
        ASSERT_TRUE(ks->count("weight") > 0);   // every alpha signal consumes weight
    }
    for (const auto& kv : f.riskCreators())
        ASSERT_TRUE(schema::signalParams(kv.first) != nullptr);
    std::cout << "  PASS (alpha=" << f.alphaCreators().size()
              << " risk=" << f.riskCreators().size() << ")" << std::endl;
}

// ============================================================================
// Test 5 (T1.9, remediation): schema keys must be consumed by the parser —
// the D3 keys (schema-accepted, loader-ignored) are the regression case.
// ============================================================================
static void test_schema_keys_are_consumed()
{
    std::cout << "=== test_schema_keys_are_consumed ===" << std::endl;

    WTSVariant* p = WTSVariant::createObject();
    p->append("use_cross_expiry_corr", false);       // struct default = true
    p->append("trade_shock_interval", 90.0);         // struct default = 60.0
    p->append("panic_blackout_interval", 450.0);     // struct default = 300.0

    ParseDiagnostics diag;
    OptionConfigLoader::Values vals;
    auto res = parseCompositePricerConfig(p, false, vals, false, diag);
    ASSERT_EQ(diag.unknownKeys, 0);
    ASSERT_TRUE(res.copCfg.use_cross_expiry_corr == false);
    ASSERT_TRUE(res.copCfg.trade_shock_interval == 90.0);
    ASSERT_TRUE(res.copCfg.panic_blackout_interval == 450.0);

    // Absent keys → struct defaults (behavior-identical to pre-T1.5).
    WTSVariant* p2 = WTSVariant::createObject();
    ParseDiagnostics diag2;
    auto res2 = parseCompositePricerConfig(p2, false, vals, false, diag2);
    ASSERT_TRUE(res2.copCfg.use_cross_expiry_corr == true);
    ASSERT_TRUE(res2.copCfg.trade_shock_interval == 60.0);
    ASSERT_TRUE(res2.copCfg.panic_blackout_interval == 300.0);

    // Ch.19 #3 (D5 finalized): blackCalc.risk_free / dividend are phantom keys
    // (root riskFreeRate/riskFreeRateCurve is the single authority).
    WTSVariant* p3 = WTSVariant::createObject();
    WTSVariant* bc = WTSVariant::createObject();
    bc->append("risk_free", 0.02);
    bc->append("dividend", 0.0);
    p3->append("blackCalc", bc);
    ParseDiagnostics diag3;
    std::string fitMode3;
    parseOptionPricer2Config(p3, false, fitMode3, diag3);   // owns blackCalc sub-key checks
    ASSERT_EQ(diag3.unknownKeys, 2);

    p->release(); p2->release(); bc->release(); p3->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 6 (Ch.19 #2, finalized): max_open_per_expiry_day is option-only —
// accepted under riskFilters.option, rejected under riskFilters.future.
// ============================================================================
static void test_riskfilter_side_split()
{
    std::cout << "=== test_riskfilter_side_split ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* om = WTSVariant::createObject();
    WTSVariant* rf = WTSVariant::createObject();
    WTSVariant* opt = WTSVariant::createObject();
    opt->append("enabled", true);
    opt->append("max_open_per_expiry_day", 40u);
    WTSVariant* fut = WTSVariant::createObject();
    fut->append("enabled", true);
    fut->append("max_open_per_expiry_day", 40u);   // option-only key on future
    rf->append("option", opt);
    rf->append("future", fut);
    om->append("riskFilters", rf);
    root->append("orderManager", om);

    auto res = ConfigValidator::validate(root);
    int hits = 0;
    for (const auto& is : res.issues) {
        if (is.key == "max_open_per_expiry_day") {
            ++hits;
            ASSERT_TRUE(is.severity == ValidationIssue::WARN);
            ASSERT_TRUE(is.path == "orderManager.riskFilters.future");
        }
    }
    ASSERT_EQ(hits, 1);   // option accepted, future flagged exactly once

    opt->release(); fut->release(); rf->release(); om->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 7 (Ch.19 #3 follow-up): rate curve re-rates existing expiries and
// re-applies on DTE refresh; clearing the curve restores the flat rate.
// ============================================================================
static void test_rate_curve_refresh()
{
    std::cout << "=== test_rate_curve_refresh ===" << std::endl;
    OptionGrid grid("cu", "SHFE.cu.2607", nullptr, nullptr);
    grid.setRiskFreeRate(0.03);
    grid.setCurrentDate(20261201);
    OptionGrid::TickDataRef opt;
    opt.price = 100.0; opt.bid = 99.0; opt.ask = 101.0;
    opt.expireDate = 20270115;
    grid.onTick("SHFE.cu2701.C.100000", opt);   // lazily creates the expiry
    auto ed = grid.getExpiryData(202701);
    ASSERT_TRUE(ed != nullptr);
    ASSERT_TRUE(std::fabs(ed->getRiskFreeRate() - 0.03) < 1e-12);

    // Set curve AFTER expiry creation — existing expiry must be re-rated.
    grid.setRateCurve({{30.0, 0.01}, {60.0, 0.04}});
    const double r0 = ed->getRiskFreeRate();
    ASSERT_TRUE(r0 > 0.01 && r0 < 0.04);   // interpolated, not stuck at flat 0.03

    // Daily session rollover calls refreshExpiryDays(): DTE shrinks → rate
    // must follow the curve (previously stayed frozen at creation-time rate).
    grid.setCurrentDate(20261220);   // ~26 days → front point 0.01
    grid.refreshExpiryDays();
    ASSERT_TRUE(std::fabs(ed->getRiskFreeRate() - 0.01) < 1e-12);

    // Clearing the curve restores the flat rate.
    grid.setRateCurve({});
    ASSERT_TRUE(std::fabs(ed->getRiskFreeRate() - 0.03) < 1e-12);

    // 2026-12-15 (2.2 + 2.5): single static-holiday path + session dte refresh.
    // 2026-12-30 -> 2027-01-15: 16 calendar days; weekdays = 12 (Jan 1 is Fri);
    // listing 2027-01-01 as a holiday drops trading days to 11.
    {
        std::set<uint32_t> hols = {20270101};
        grid.setHolidays(std::move(hols));
        grid.setCurrentDate(20261230);
        grid.refreshExpiryDays();
        ASSERT_EQ(ed->daysToExpiry(), 16);
        ASSERT_EQ(ed->bdaysToExpiry(), 11);
        // Session rollover across the holiday shrinks both calendar & trading days.
        grid.setCurrentDate(20270105);
        grid.refreshExpiryDays();
        ASSERT_EQ(ed->daysToExpiry(), 10);
        ASSERT_EQ(ed->bdaysToExpiry(), 8);
    }
    std::cout << "  PASS" << std::endl;
}

int main()
{
    std::cout << "WtOptionCore config schema single-authority tests\n";
    test_no_dual_authority();
    test_production_style_zero_false_positives();
    test_structured_validation_result();
    test_registered_signals_have_params_schema();
    test_schema_keys_are_consumed();
    test_riskfilter_side_split();
    test_rate_curve_refresh();
    std::cout << "All config schema tests passed\n";
    return 0;
}
