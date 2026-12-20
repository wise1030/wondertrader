/*!
 * \file test_strategy_composer.cpp
 * \brief Phase B (2026-12-10) composition-root tests:
 *  1. New self-describing pricer: { type: composite_mm } resolves all three
 *     narrow capability interfaces (drive / params sink / panic latch).
 *  2. Legacy pricerType=gammascalp + top-level gammascalp: still builds the
 *     gamma pricer, downgrades MM capabilities to null (no MM coupling),
 *     and emits deprecation warnings.
 *  3. Extensibility proof: registering a new pricer type into an instance's
 *     ComponentCatalog builds & drives it via the narrow interfaces without
 *     touching HftOptionStrategy.
 */
#include "core/StrategyComposer.h"
#include "Scanners/MMScanner.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include <iostream>
#include <cstdlib>
#include <cmath>
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)
#define ASSERT_NEAR(a,b) do { auto _a=(a); auto _b=(b); if (std::fabs(_a-_b) > 1e-12) { \
    std::cerr << "FAIL: " #a " != " #b " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

// ============================================================================
// Test 1: self-describing composite_mm subtree → all capabilities live
// ============================================================================
static void test_composite_mm_capabilities()
{
    std::cout << "=== test_composite_mm_capabilities ===" << std::endl;

    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    auto risk = std::make_shared<OptionRisk>(grid);
    auto catalog = ComponentCatalog::createDefault();

    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* p = WTSVariant::createObject();
    p->append("type", "composite_mm");
    WTSVariant* bc = WTSVariant::createObject();
    WTSVariant* vc = WTSVariant::createObject();
    WTSVariant* fitter = WTSVariant::createObject();
    fitter->append("period", 30.0);
    vc->append("fitter", fitter); bc->append("volCurve", vc); p->append("blackCalc", bc);
    root->append("pricer", p);

    ParseDiagnostics diag;
    auto res = StrategyComposer::buildPricer(
        catalog, grid.get(), risk, root, p, false,
        OptionConfigLoader::Values{}, false, nullptr, diag);

    ASSERT_EQ(res.pricerType, std::string("composite_mm"));
    ASSERT_TRUE(res.bundle.compute != nullptr);
    ASSERT_TRUE(res.bundle.mmDriver != nullptr);
    ASSERT_TRUE(res.bundle.paramsSink != nullptr);
    ASSERT_TRUE(res.bundle.panicLatch != nullptr);
    ASSERT_TRUE(res.blackPricer != nullptr);

    // Drive through the narrow interfaces only
    res.bundle.mmDriver->setTime(100.0);
    res.bundle.mmDriver->setMarketTime(100000, 3000);
    res.bundle.mmDriver->applyHotParams(CompositeHotParams{});
    ExpiryParams ep; ep.deltaMin = 0.15; ep.deltaMax = 0.75; ep.sprdFut = 9.0;
    res.bundle.paramsSink->applyExpiryParams(202701, ep, true);
    res.bundle.paramsSink->setExpiryEnabled(202701, true);
    res.bundle.paramsSink->setGvvWeightPerExpiry(202701, 0.6);
    res.bundle.mmDriver->setIntensityMultiplier(202701, 1.1);
    res.bundle.panicLatch->clearPanicLatch();
    res.bundle.mmDriver->getAlphaSignals();
    res.bundle.mmDriver->getRiskSignals();
    (void)res.bundle.mmDriver->riskTolDelta();
    ASSERT_EQ(diag.deprecatedKeys, 0);

    fitter->release(); vc->release(); bc->release(); p->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 2: legacy gammascalp path — no MM capabilities, deprecation surfaced
// ============================================================================
static void test_gammascalp_downgrade()
{
    std::cout << "=== test_gammascalp_downgrade ===" << std::endl;

    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    auto risk = std::make_shared<OptionRisk>(grid);
    auto catalog = ComponentCatalog::createDefault();

    WTSVariant* root = WTSVariant::createObject();
    root->append("pricerType", "gammascalp");
    WTSVariant* gs = WTSVariant::createObject();
    gs->append("targetGamma", 1500.0);
    root->append("gammascalp", gs);

    ParseDiagnostics diag;
    auto res = StrategyComposer::buildPricer(
        catalog, grid.get(), risk, root, nullptr, false,
        OptionConfigLoader::Values{}, false, gs, diag);

    ASSERT_EQ(res.pricerType, std::string("gammascalp"));
    ASSERT_TRUE(res.bundle.compute != nullptr);
    ASSERT_TRUE(res.bundle.mmDriver == nullptr);
    ASSERT_TRUE(res.bundle.paramsSink == nullptr);
    ASSERT_TRUE(res.bundle.panicLatch == nullptr);
    ASSERT_NEAR(res.gsCfg.targetGamma, 1500.0);
    ASSERT_TRUE(diag.deprecatedKeys >= 2);   // pricerType + top-level gammascalp:

    gs->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 3: extensibility — custom pricer type registered on instance catalog
// ============================================================================
static void test_custom_pricer_extension()
{
    std::cout << "=== test_custom_pricer_extension ===" << std::endl;

    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    auto risk = std::make_shared<OptionRisk>(grid);
    auto catalog = ComponentCatalog::createDefault();

    int customCalls = 0;
    catalog->registerPricer("mock_mm", [&customCalls](const PricerCreateInput& in) {
        ++customCalls;
        return std::static_pointer_cast<IOptionPricer>(
            std::make_shared<CompositeOptionPricer>(in.copCfg, in.grid, in.risk.get()));
    });

    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* p = WTSVariant::createObject();
    p->append("type", "mock_mm");
    root->append("pricer", p);

    ParseDiagnostics diag;
    auto res = StrategyComposer::buildPricer(
        catalog, grid.get(), risk, root, p, false,
        OptionConfigLoader::Values{}, false, nullptr, diag);

    ASSERT_EQ(customCalls, 1);
    ASSERT_EQ(res.pricerType, std::string("mock_mm"));
    ASSERT_TRUE(res.bundle.mmDriver != nullptr);
    ASSERT_TRUE(res.bundle.paramsSink != nullptr);

    p->release(); root->release();
    std::cout << "  PASS" << std::endl;
}


// ============================================================================
// Test 4: Phase C scanners — GARCH knobs scoped to GarchScanner; instance catalog
// ============================================================================
static void test_scanner_config_scoping()
{
    std::cout << "=== test_scanner_config_scoping ===" << std::endl;

    auto catalog = ComponentCatalog::createDefault();
    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* arr = WTSVariant::createArray();

    // 1) GarchScanner reads its private knobs cleanly
    WTSVariant* g = WTSVariant::createObject();
    g->append("type", "GarchScanner");
    g->append("garch_alpha", 0.15);
    g->append("warmup_returns", 80);
    arr->append(g);

    // 2) MMScanner carrying a GARCH key → reported via ParseDiagnostics
    WTSVariant* m = WTSVariant::createObject();
    m->append("type", "MMScanner");
    m->append("garch_alpha", 0.15);
    arr->append(m);

    // 3) Disabled entry skipped
    WTSVariant* off = WTSVariant::createObject();
    off->append("type", "ButterflyScanner");
    off->append("enable", false);
    arr->append(off);

    // 5) Ch.19 #4: generic `params` subtree withdrawn → rejected
    WTSVariant* withParams = WTSVariant::createObject();
    withParams->append("type", "MMScanner");
    WTSVariant* pnode = WTSVariant::createObject();
    pnode->append("min_edge", 0.1);
    withParams->append("params", pnode);
    arr->append(withParams);

    root->append("scanners", arr);
    ParseDiagnostics diag;
    auto res = StrategyComposer::buildScanners(catalog, root, diag);

    ASSERT_EQ(res.scanners.size(), static_cast<size_t>(3));
    ASSERT_EQ(res.skippedDisabled, 1);
    ASSERT_EQ(diag.unknownKeys, 2);   // misplaced garch_alpha + withdrawn params
    ASSERT_TRUE(diag.warnings[0].find("garch_alpha") != std::string::npos);
    ASSERT_TRUE(diag.warnings[1].find("params") != std::string::npos);

    // 4) Custom scanner type on instance catalog — zero strategy edits
    bool customHit = false;
    catalog->registerScanner("CustomScanner", [&customHit](const ScannerConfig& cfg) {
        customHit = true;
        return std::make_shared<MMScanner>(cfg);
    });
    WTSVariant* c = WTSVariant::createObject();
    c->append("type", "CustomScanner");
    auto cfg = parseScannerConfig(c, diag);
    auto inst = catalog->createScanner("CustomScanner", cfg);
    ASSERT_TRUE(customHit && inst != nullptr);

    c->release(); off->release(); m->release(); g->release();
    pnode->release(); withParams->release(); arr->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Tests 5-8 (T2.1/T2.2/T2.4, remediation): gamma expiry-config delivery
// restored in the composer + self-contained subtree + fail-safe.
// ============================================================================
struct GammaBuild {
    GammaScalpOptionPricerPtr pricer;
    std::shared_ptr<OptionGrid> grid;      // kept alive: pricer holds raw grid/risk
    std::shared_ptr<OptionRisk> risk;
};

static GammaBuild buildGamma(
    WTSVariant* root, WTSVariant* p, WTSVariant* gsNode,
    const std::vector<uint32_t>& enabledExpiries,
    ParseDiagnostics& diag)
{
    GammaBuild b;
    b.grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    b.risk = std::make_shared<OptionRisk>(b.grid);
    auto catalog = ComponentCatalog::createDefault();
    auto res = StrategyComposer::buildPricer(
        catalog, b.grid.get(), b.risk, root, p, false,
        OptionConfigLoader::Values{}, false, gsNode, diag,
        nullptr, nullptr, enabledExpiries);
    b.pricer = std::dynamic_pointer_cast<GammaScalpOptionPricer>(res.bundle.compute);
    return b;
}

// T2.1: legacy gammascalp: section → config delivered ONLY to enabled expiries
static void test_gamma_expiry_delivery_legacy()
{
    std::cout << "=== test_gamma_expiry_delivery_legacy ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    root->append("pricerType", "gammascalp");
    WTSVariant* gs = WTSVariant::createObject();
    gs->append("targetGamma", 1234.5);
    root->append("gammascalp", gs);

    ParseDiagnostics diag;
    auto b = buildGamma(root, root, gs, {202701, 202702}, diag);
    ASSERT_TRUE(b.pricer != nullptr);
    ASSERT_EQ(b.pricer->expiryConfigCount(), 2u);
    const auto* c1 = b.pricer->expiryConfig(202701);
    ASSERT_TRUE(c1 != nullptr);
    ASSERT_NEAR(c1->targetGamma, 1234.5);
    ASSERT_TRUE(b.pricer->expiryConfig(202612) == nullptr);   // not enabled → not delivered

    gs->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// T2.2: self-contained pricer: { type: gammascalp, ... } subtree
static void test_gamma_selfcontained_subtree()
{
    std::cout << "=== test_gamma_selfcontained_subtree ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* p = WTSVariant::createObject();
    p->append("type", "gammascalp");
    p->append("targetGamma", 777.0);
    p->append("transactionCost", 0.001);
    root->append("pricer", p);

    ParseDiagnostics diag;
    auto b = buildGamma(root, p, nullptr, {202703}, diag);
    ASSERT_TRUE(b.pricer != nullptr);
    ASSERT_EQ(b.pricer->expiryConfigCount(), 1u);
    const auto* c = b.pricer->expiryConfig(202703);
    ASSERT_TRUE(c != nullptr);
    ASSERT_NEAR(c->targetGamma, 777.0);
    ASSERT_NEAR(c->transactionCost, 0.001);
    ASSERT_EQ(diag.unknownKeys, 0);   // subtree keys accepted by the loader

    p->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// T2.2: unknown key in the gamma subtree is reported (typo protection)
static void test_gamma_subtree_unknown_key()
{
    std::cout << "=== test_gamma_subtree_unknown_key ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* p = WTSVariant::createObject();
    p->append("type", "gammascalp");
    p->append("target_gama", 5.0);   // typo (snake_case AND misspelled)
    root->append("pricer", p);

    ParseDiagnostics diag;
    auto b = buildGamma(root, p, nullptr, {}, diag);
    ASSERT_TRUE(b.pricer != nullptr);
    ASSERT_EQ(diag.unknownKeys, 1);

    p->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// T2.4: no enabled expiries → NO expiry config → hedge stays disabled
// (fail-safe replaces struct-default hedging)
static void test_gamma_no_expiry_fail_safe()
{
    std::cout << "=== test_gamma_no_expiry_fail_safe ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    root->append("pricerType", "gammascalp");
    WTSVariant* gs = WTSVariant::createObject();
    gs->append("targetGamma", 1234.5);
    root->append("gammascalp", gs);

    ParseDiagnostics diag;
    auto b = buildGamma(root, root, gs, {}, diag);
    ASSERT_TRUE(b.pricer != nullptr);
    ASSERT_EQ(b.pricer->expiryConfigCount(), 0u);

    gs->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

int main()
{
    std::cout << "WtOptionCore strategy composer tests (Phase B + C)\n";
    test_composite_mm_capabilities();
    test_gammascalp_downgrade();
    test_custom_pricer_extension();
    test_scanner_config_scoping();
    test_gamma_expiry_delivery_legacy();
    test_gamma_selfcontained_subtree();
    test_gamma_subtree_unknown_key();
    test_gamma_no_expiry_fail_safe();
    std::cout << "All strategy composer tests passed\n";
    return 0;
}
