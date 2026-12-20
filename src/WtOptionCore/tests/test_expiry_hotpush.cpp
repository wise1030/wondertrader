// Batch 2 (hot-params-alignment-plan-20261128.md §A/P0-1): pricer-layer
// contract for the canonical hot push — enableExpiry must NOT clobber
// configured/operator values on re-enable (the 11-27 P0-1 bug), narrow
// setters are find-only (never materialize an erc entry), and cold
// expiries still get stock defaults.
#include "pricing/CompositeOptionPricer.h"
#include "data/OptionGrid.h"
#include <iostream>
#include <cstdlib>
#include <memory>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "WtOptionCore expiry hot-push contract tests" << std::endl;
    CompositeOptionPricerConfig cfg;
    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    CompositeOptionPricer pricer(cfg, grid.get(), nullptr);

    // 1) cold creation gets the stock defaults (creation ownership:
    //    enableExpiry is the only setter that materializes an erc entry)
    pricer.enableExpiry(202701, 0.10, 0.90);
    {
        auto* erc = pricer.findExpiryRiskConfig(202701);
        ASSERT_TRUE(erc != nullptr);
        ASSERT_EQ(erc->sprd_fwd, 0.01);
        ASSERT_EQ(erc->sprd_atmvol, 0.1);
        ASSERT_EQ(erc->sprd_fut, 100.0);
        ASSERT_EQ(erc->delta_min, 0.10);
        ASSERT_EQ(erc->delta_max, 0.90);
    }

    // 2) the post-create push (what HftOptionStrategy::pushExpiryHotAware
    //    does right after enableExpiry) lands config values
    pricer.setExpirySpread(202701, 10.0, 0.15, 0.0);
    pricer.setSprdFut(202701, 20.0);
    pricer.setMaxPosQty(202701, 2, 10, 10, 2);   // 2026-12-08: maxPosFut wired to the erc
    pricer.setMinQuoteQty(202701, 1);

    // 3) P0-1 core: re-enable (EXPIRYENABLE off→on shape) must NOT clobber
    //    the values above — pre-fix this reset sprd_fwd 10→0.01,
    //    sprd_atmvol 0.15→0.1, sprd_fut 20→100 while the UI echo kept
    //    showing the tuned values.
    pricer.enableExpiry(202701, 0.10, 0.90);
    {
        auto* erc = pricer.findExpiryRiskConfig(202701);
        ASSERT_TRUE(erc != nullptr);
        ASSERT_EQ(erc->sprd_fwd, 10.0);
        ASSERT_EQ(erc->sprd_atmvol, 0.15);
        ASSERT_EQ(erc->sprd_fut, 20.0);
        ASSERT_EQ(erc->sprd_corr, 0.0);
        ASSERT_EQ(erc->max_qsize, 2);
        ASSERT_EQ(erc->max_pos_stk, 10);
        ASSERT_EQ(erc->min_quote_qty, 1);
        ASSERT_EQ(erc->delta_min, 0.10);   // delta band follows the call arg
        ASSERT_EQ(erc->delta_max, 0.90);
    }

    // 4) hot delta band via the narrow setter — sprd_* untouched
    pricer.setDeltaBand(202701, 0.20, 0.80);
    {
        auto* erc = pricer.findExpiryRiskConfig(202701);
        ASSERT_EQ(erc->delta_min, 0.20);
        ASSERT_EQ(erc->delta_max, 0.80);
        ASSERT_EQ(erc->sprd_fwd, 10.0);
        ASSERT_EQ(erc->sprd_fut, 20.0);
    }

    // 5) find-only setters never materialize an erc entry (creation stays
    //    with enableExpiry / the pricer lazy-init)
    pricer.setDeltaBand(202712, 0.2, 0.8);
    pricer.setExpirySpread(202712, 1.0, 1.0, 0.0);
    pricer.setSprdFut(202712, 5.0);
    pricer.setMaxPosQty(202712, 1, 1, 1, 1);
    pricer.setMinQuoteQty(202712, 1);
    pricer.setExpiryCloseParams(202712, true, 5);
    ASSERT_TRUE(pricer.findExpiryRiskConfig(202712) == nullptr);

    // 6) another cold expiry still receives stock defaults after all the
    //    above (per-entry semantics, not global state)
    pricer.enableExpiry(202702, 0.05, 0.95);
    {
        auto* erc = pricer.findExpiryRiskConfig(202702);
        ASSERT_TRUE(erc != nullptr);
        ASSERT_EQ(erc->sprd_fwd, 0.01);
        ASSERT_EQ(erc->sprd_fut, 100.0);
        ASSERT_EQ(erc->delta_min, 0.05);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
