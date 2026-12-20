// C1 (hot-params-alignment-plan-20261128.md §C): dimensional sanity
// guardrail for spread-like hot params — pure decision core in
// quote_risk::sprdHotParamSanity, exercised here without a strategy
// instance (header-only helper).
#include "quote/QuoteRiskHelpers.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "WtOptionCore hot-param sanity guardrail tests" << std::endl;
    using quote_risk::SprdSanity;
    using quote_risk::sprdHotParamSanity;

    // ---- sprd_fwd: semantic = forward's actual bid/ask spread (yuan) ----
    // 11-27 config 0.02 vs cu futures tick 10: the exact trap this guards.
    ASSERT_TRUE(sprdHotParamSanity("sprd_fwd", 0.02, 10.0, 10.0) == SprdSanity::SPRD_FWD_SUB_TICK);
    // 11-27 14:14 hot tune to the old clamp ceiling 1.0 — also sub-tick.
    ASSERT_TRUE(sprdHotParamSanity("sprd_fwd", 1.0, 10.0, 10.0) == SprdSanity::SPRD_FWD_SUB_TICK);
    // Below-tick but tick unknown (0 = no ctx / early startup): passes —
    // guardrail is best-effort, never blocks on missing context.
    ASSERT_TRUE(sprdHotParamSanity("sprd_fwd", 0.02, 10.0, 0.0) == SprdSanity::OK);
    // At / above one tick: sane.
    ASSERT_TRUE(sprdHotParamSanity("sprd_fwd", 10.0, 10.0, 10.0) == SprdSanity::OK);
    ASSERT_TRUE(sprdHotParamSanity("sprd_fwd", 12.5, 10.0, 10.0) == SprdSanity::OK);

    // ---- sprd_atmvol: >50% below the config default flagged ----
    // 11-27 14:14 tune 0.15 -> 0.05 (ATM half-spread ~1.8 option ticks).
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.05, 0.15, 0.0) == SprdSanity::SPRD_ATMVOL_NARROW);
    // Exactly at 50% (0.075): boundary is strict less-than — not flagged.
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.075, 0.15, 0.0) == SprdSanity::OK);
    // Just below 50%: flagged.
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.0749, 0.15, 0.0) == SprdSanity::SPRD_ATMVOL_NARROW);
    // At / above default: sane.
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.15, 0.15, 0.0) == SprdSanity::OK);
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.20, 0.15, 0.0) == SprdSanity::OK);
    // Config default unknown (0): pass.
    ASSERT_TRUE(sprdHotParamSanity("sprd_atmvol", 0.01, 0.0, 0.0) == SprdSanity::OK);

    // ---- unrelated keys pass through ----
    ASSERT_TRUE(sprdHotParamSanity("targ_vega", 5000.0, 0.0, 0.0) == SprdSanity::OK);
    ASSERT_TRUE(sprdHotParamSanity("sprd_corr", -0.8, 0.0, 10.0) == SprdSanity::OK);
    ASSERT_TRUE(sprdHotParamSanity("sticky_base", 2.0, 0.0, 0.0) == SprdSanity::OK);

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
