/*!
 * \file test_pricer_config_equiv.cpp
 * \brief Phase A (2026-12-10) golden-file equivalence tests:
 *  1. Component-owned parsers (PricerConfigLoader) produce field-for-field
 *     identical configs to the legacy inline setupPricer parsing.
 *  2. Value-object batch pushes (applyExpiryParams / applyHotParams) are
 *     bit-for-bit equivalent to the legacy setter sequences (including cold
 *     stock defaults → explicit overrides, and find-only non-materializing).
 *  3. ParseDiagnostics surfaces unknown & deprecated keys.
 */
#include "config/PricerConfigLoader.h"
#include "data/OptionGrid.h"
#include "Signals/AlphaMode.h"
#include <iostream>
#include <cstdlib>
#include <cmath>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)
#define ASSERT_NEAR(a,b) do { auto _a=(a); auto _b=(b); if (std::fabs(_a-_b) > 1e-12) { \
    std::cerr << "FAIL: " #a "(" << _a << ") != " #b "(" << _b << ") at line " << __LINE__ << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

// ============================================================================
// Test 1: OptionPricer2 + CompositeOptionPricer config parse equivalence
// ============================================================================
static void test_pricer_parse_equiv()
{
    std::cout << "=== test_pricer_parse_equiv ===" << std::endl;

    WTSVariant* root = WTSVariant::createObject();
    root->append("use_parallel", true);
    WTSVariant* p = WTSVariant::createObject();
    p->append("type", "composite_mm");
    p->append("sticky_base", 0.7);
    p->append("improve_retreat_ratio", 2.5);
    p->append("risk_shift_distort_delta", 0.15);
    p->append("risk_shift_max_delta", 0.30);
    p->append("risk_shift_distort_vega_vol", 0.25);
    p->append("risk_shrink_start", 0.80);
    p->append("intensity_enable", true);
    p->append("garch_weight", 0.40);
    p->append("enable_teenie_pricing", true);
    p->append("wgt_vegaflow", 1.5);
    p->append("bogus_key", 123);   // intentionally unknown

    WTSVariant* alpha = WTSVariant::createObject();
    alpha->append("mode", "signals");
    WTSVariant* caps = WTSVariant::createObject();
    caps->append("vega_max_price", 5.0);
    caps->append("delta_max_price", 50.0);
    caps->append("total_max_price", 60.0);
    alpha->append("caps", caps);
    p->append("alpha", alpha);

    WTSVariant* bc = WTSVariant::createObject();
    WTSVariant* vc = WTSVariant::createObject();
    vc->append("type", "gvv");
    vc->append("curve2_type", "linear");
    vc->append("beta", 0.12);
    vc->append("volcurve_weight", 0.35);
    vc->append("max_age", 600.0);
    WTSVariant* fitter = WTSVariant::createObject();
    fitter->append("mode", "sync");
    fitter->append("period", 45.0);
    fitter->append("point_count", 20);
    WTSVariant* gpt = WTSVariant::createArray();
    WTSVariant* g0 = WTSVariant::createObject();
    g0->append("days", 30); g0->append("thresh", 12);
    gpt->append(g0);
    fitter->append("good_points_thresh", gpt);
    vc->append("fitter", fitter);
    bc->append("volCurve", vc);
    p->append("blackCalc", bc);
    root->append("pricer", p);

    OptionConfigLoader::Values lv;
    lv.slowComputeInterval = 60.0;
    lv.slowComputeUnderlyingDriven = true;
    lv.slowComputeMoveThreshold = 0.0005;

    ParseDiagnostics diag;
    std::string volFitMode;
    const bool useParallel = root->has("use_parallel") ? root->getBoolean("use_parallel") : false;
    auto p2 = parseOptionPricer2Config(p, useParallel, volFitMode, diag);
    auto cres = parseCompositePricerConfig(p, useParallel, lv, /*hasAlphaSignalsSection=*/true, diag);

    // Expected values (mirror legacy inline logic exactly)
    ASSERT_EQ(volFitMode, std::string("sync"));
    ASSERT_TRUE(p2.enable_fitter == true);
    ASSERT_TRUE(p2.use_parallel_for == true);
    ASSERT_EQ(p2.vol_fitting_period, 45.0);
    ASSERT_EQ(p2.vol_fitting_point_count, 20);
    ASSERT_EQ(p2.vol_fitting_good_points_thresh.at(30), 12.0);
    ASSERT_EQ(p2.volcurve_type, std::string("gvv"));
    ASSERT_EQ(p2.curve2_type, std::string("linear"));
    ASSERT_NEAR(p2.volcurve_beta, 0.12);
    ASSERT_NEAR(p2.volcurve_max_age, 600.0);

    const auto& c = cres.copCfg;
    ASSERT_EQ(c.slow_compute_interval, 60.0);
    ASSERT_TRUE(c.slow_compute_underlying_driven == true);
    ASSERT_NEAR(c.slow_compute_move_threshold, 0.0005);
    ASSERT_EQ(c.alpha_mode, static_cast<int>(AlphaMode::Signals));
    ASSERT_NEAR(c.alpha_cap_vega_price, 5.0);
    ASSERT_NEAR(c.alpha_cap_delta_price, 50.0);
    ASSERT_NEAR(c.alpha_cap_total_price, 60.0);
    ASSERT_NEAR(c.sticky_base, 0.7);
    ASSERT_NEAR(c.improve_retreat_ratio, 2.5);
    ASSERT_NEAR(c.risk_shift_distort_delta, 0.15);
    ASSERT_NEAR(c.risk_shift_max_delta, 0.30);
    ASSERT_NEAR(c.risk_shift_distort_vega_vol, 0.25);
    ASSERT_NEAR(c.risk_shrink_start, 0.80);
    ASSERT_NEAR(c.volcurve_weight, 0.35);
    ASSERT_NEAR(c.wgt_vegaflow, 1.5);
    ASSERT_TRUE(cres.intensityEnable == true);
    ASSERT_NEAR(cres.garchWeight, 0.40);

    // ParseDiagnostics caught exactly the injected unknown key
    ASSERT_EQ(diag.unknownKeys, 1);
    ASSERT_EQ(diag.warnings.size(), static_cast<size_t>(1));
    ASSERT_TRUE(diag.warnings[0].find("pricer.bogus_key") != std::string::npos);

    // Default path (no pricer section) — legacy defaults preserved
    ParseDiagnostics diag2;
    std::string vfm2;
    auto p2def = parseOptionPricer2Config(nullptr, false, vfm2, diag2);
    ASSERT_EQ(vfm2, std::string("async"));
    ASSERT_TRUE(p2def.enable_fitter == false);
    auto gdef = parseGammaScalpConfig(nullptr, diag2);
    ASSERT_NEAR(gdef.targetGamma, 1000.0);

    // GammaScalp node parse
    WTSVariant* gs = WTSVariant::createObject();
    gs->append("targetGamma", 2500.0);
    gs->append("shockTicks", 4);
    auto gsc = parseGammaScalpConfig(gs, diag2);
    ASSERT_NEAR(gsc.targetGamma, 2500.0);
    ASSERT_EQ(gsc.shockTicks, 4);

    g0->release(); gpt->release(); fitter->release(); vc->release(); bc->release();
    caps->release(); alpha->release(); p->release(); gs->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 2: value-object batch push == legacy setter sequence
// ============================================================================
static void test_batch_push_equiv()
{
    std::cout << "=== test_batch_push_equiv ===" << std::endl;

    CompositeOptionPricerConfig cfg;
    auto gridA = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    auto gridB = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    CompositeOptionPricer pricerA(cfg, gridA.get(), nullptr);   // legacy setters
    CompositeOptionPricer pricerB(cfg, gridB.get(), nullptr);   // value object

    const uint32_t exp = 202701;
    const double dMin = 0.12, dMax = 0.85;
    const double sFwd = 8.5, sAtm = 0.12, sCorr = 0.2, sFut = 12.0;

    // Path 1: cold expiry (createIfMissing = true)
    pricerA.enableExpiry(exp, dMin, dMax);
    pricerA.setExpirySpread(exp, sFwd, sAtm, sCorr);
    pricerA.setSprdFut(exp, sFut);
    pricerA.setMaxPosQty(exp, 3, 40, 50, 7);
    pricerA.setMinQuoteQty(exp, 1);
    pricerA.setExpiryCloseParams(exp, true, 5);
    pricerA.setExpiryTargets(exp, 10.0, 500.0);

    ExpiryParams ep;
    ep.deltaMin = dMin; ep.deltaMax = dMax;
    ep.sprdFwd = sFwd; ep.sprdAtm = sAtm; ep.sprdCorr = sCorr; ep.sprdFut = sFut;
    ep.maxQsize = 3; ep.maxPosStk = 40; ep.maxPosOpt = 50; ep.maxPosFut = 7;
    ep.minQuoteQty = 1; ep.autoClose = true; ep.closePosThresh = 5;
    ep.targDelta = 10.0; ep.targVega = 500.0;
    pricerB.applyExpiryParams(exp, ep, /*createIfMissing=*/true);

    auto* ea = pricerA.findExpiryRiskConfig(exp);
    auto* eb = pricerB.findExpiryRiskConfig(exp);
    ASSERT_TRUE(ea && eb);
    ASSERT_TRUE(ea->enable == eb->enable);
    ASSERT_NEAR(ea->delta_min, eb->delta_min);
    ASSERT_NEAR(ea->delta_max, eb->delta_max);
    ASSERT_NEAR(ea->sprd_fwd, eb->sprd_fwd);
    ASSERT_NEAR(ea->sprd_atmvol, eb->sprd_atmvol);
    ASSERT_NEAR(ea->sprd_corr, eb->sprd_corr);
    ASSERT_NEAR(ea->sprd_fut, eb->sprd_fut);
    ASSERT_EQ(ea->max_qsize, eb->max_qsize);
    ASSERT_EQ(ea->max_pos_stk, eb->max_pos_stk);
    ASSERT_EQ(ea->max_pos_opt, eb->max_pos_opt);
    ASSERT_EQ(ea->max_pos_fut, eb->max_pos_fut);
    ASSERT_EQ(ea->min_quote_qty, eb->min_quote_qty);
    ASSERT_EQ(ea->enable_auto_close, eb->enable_auto_close);
    ASSERT_EQ(ea->close_pos_thresh, eb->close_pos_thresh);

    // Path 2: existing expiry (createIfMissing = false) — mutates all fields
    ep.deltaMin = 0.20; ep.deltaMax = 0.70;
    ep.sprdFwd = 3.0; ep.sprdFut = 5.0; ep.maxPosFut = 9;
    pricerA.enableExpiry(exp, ep.deltaMin, ep.deltaMax);
    pricerA.setExpirySpread(exp, ep.sprdFwd, ep.sprdAtm, ep.sprdCorr);
    pricerA.setSprdFut(exp, ep.sprdFut);
    pricerA.setMaxPosQty(exp, ep.maxQsize, ep.maxPosStk, ep.maxPosOpt, ep.maxPosFut);
    pricerA.setMinQuoteQty(exp, ep.minQuoteQty);
    pricerA.setExpiryCloseParams(exp, ep.autoClose, ep.closePosThresh);
    pricerA.setExpiryTargets(exp, ep.targDelta, ep.targVega);
    pricerB.applyExpiryParams(exp, ep, /*createIfMissing=*/false);
    ASSERT_NEAR(pricerA.findExpiryRiskConfig(exp)->sprd_fut, pricerB.findExpiryRiskConfig(exp)->sprd_fut);
    ASSERT_NEAR(pricerA.findExpiryRiskConfig(exp)->delta_min, pricerB.findExpiryRiskConfig(exp)->delta_min);
    ASSERT_EQ(pricerA.findExpiryRiskConfig(exp)->max_pos_fut, pricerB.findExpiryRiskConfig(exp)->max_pos_fut);

    // Path 3: find-only on absent expiry — must NOT materialize an entry
    const uint32_t absentExp = 202799;
    pricerA.setDeltaBand(absentExp, 0.1, 0.9);
    pricerA.setExpirySpread(absentExp, 1, 1, 0);
    pricerA.setSprdFut(absentExp, 1);
    pricerA.setMaxPosQty(absentExp, 1, 1, 1, 1);
    pricerA.setMinQuoteQty(absentExp, 1);
    pricerA.setExpiryCloseParams(absentExp, false, 1);
    pricerB.applyExpiryParams(absentExp, ExpiryParams{}, /*createIfMissing=*/false);
    ASSERT_TRUE(pricerA.findExpiryRiskConfig(absentExp) == nullptr);
    ASSERT_TRUE(pricerB.findExpiryRiskConfig(absentExp) == nullptr);

    // Path 4: global hot params
    CompositeHotParams hp;
    hp.hasLegacyAlphaWeights = true;
    hp.wgtVegaflow = 2.0; hp.wgtFrontfutSkew = 3.0; hp.wgtDeltaflow = 4.0;
    hp.wgtAtmsig = 5.0; hp.wgtRollema = 6.0;
    hp.gvvWeightDefault = 0.75; hp.stickyBase = 0.6; hp.improveRetreatRatio = 4.0;
    hp.tradeShockTicks = 3; hp.riskShiftDistortDelta = 0.1; hp.riskShiftMaxDelta = 0.2;
    hp.riskShiftDistortVega = 0.3; hp.riskShiftMaxVega = 0.4; hp.riskShrinkStart = 0.9;
    hp.riskShiftDistortVegaVol = 0.15; hp.riskShiftMaxVegaVol = 0.25;

    pricerA.setAlphaWeights(hp.wgtVegaflow, hp.wgtFrontfutSkew, hp.wgtDeltaflow, hp.wgtAtmsig, hp.wgtRollema);
    pricerA.setGvvWeightDefault(hp.gvvWeightDefault);
    pricerA.setStickyBase(hp.stickyBase);
    pricerA.setImproveRetreatRatio(hp.improveRetreatRatio);
    pricerA.setTradeShockTicks(hp.tradeShockTicks);
    pricerA.setRiskShiftDistortDelta(hp.riskShiftDistortDelta);
    pricerA.setRiskShiftMaxDelta(hp.riskShiftMaxDelta);
    pricerA.setRiskShiftDistortVega(hp.riskShiftDistortVega);
    pricerA.setRiskShiftMaxVega(hp.riskShiftMaxVega);
    pricerA.setRiskShrinkStart(hp.riskShrinkStart);
    pricerA.setRiskShiftDistortVegaVol(hp.riskShiftDistortVegaVol);
    pricerA.setRiskShiftMaxVegaVol(hp.riskShiftMaxVegaVol);

    pricerB.applyHotParams(hp);

    ASSERT_NEAR(pricerA.config().volcurve_weight, pricerB.config().volcurve_weight);
    ASSERT_NEAR(pricerA.config().sticky_base, pricerB.config().sticky_base);
    ASSERT_NEAR(pricerA.config().improve_retreat_ratio, pricerB.config().improve_retreat_ratio);
    ASSERT_NEAR(pricerA.config().risk_shift_distort_delta, pricerB.config().risk_shift_distort_delta);
    ASSERT_NEAR(pricerA.config().risk_shift_max_delta, pricerB.config().risk_shift_max_delta);
    ASSERT_NEAR(pricerA.config().risk_shift_distort_vega_vol, pricerB.config().risk_shift_distort_vega_vol);
    ASSERT_NEAR(pricerA.config().risk_shift_max_vega_vol, pricerB.config().risk_shift_max_vega_vol);
    ASSERT_NEAR(pricerA.config().risk_shrink_start, pricerB.config().risk_shrink_start);
    ASSERT_NEAR(pricerA.gvvWeight(202701), pricerB.gvvWeight(202701));

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 3: ParseDiagnostics deprecated/unknown keys
// ============================================================================
static void test_parse_diagnostics()
{
    std::cout << "=== test_parse_diagnostics ===" << std::endl;
    ParseDiagnostics diag;
    diag.warnDeprecated("pricer", "old_key", "new_key");
    ASSERT_EQ(diag.deprecatedKeys, 1);
    ASSERT_EQ(diag.warnings.size(), static_cast<size_t>(1));
    ASSERT_TRUE(diag.warnings[0].find("use new_key") != std::string::npos);
    std::cout << "  PASS" << std::endl;
}

int main()
{
    std::cout << "WtOptionCore pricer config equivalence tests (Phase A)\n";
    test_pricer_parse_equiv();
    test_batch_push_equiv();
    test_parse_diagnostics();
    std::cout << "All pricer config equivalence tests passed\n";
    return 0;
}
