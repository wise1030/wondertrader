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
#include "../StrategyComposer.h"
#include "../OptionGrid.h"
#include "../OptionRisk.h"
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

int main()
{
    std::cout << "WtOptionCore strategy composer tests (Phase B)\n";
    test_composite_mm_capabilities();
    test_gammascalp_downgrade();
    test_custom_pricer_extension();
    std::cout << "All strategy composer tests passed\n";
    return 0;
}
