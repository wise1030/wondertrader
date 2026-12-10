/*!
 * \file test_signal_predictor_config.cpp
 * \brief Config-driven extensible signal & direction-predictor tests
 *        (2026-12-10, quantbox BaseModel::predict analog):
 *  1. "linear_combo" multi-factor predictor loads from WTSVariant config,
 *     produces a bounded, confidence-gated forecast on a rising tape and
 *     respects stale / warmup gates.
 *  2. Extensible predictor registry: custom model registers one line and is
 *     created by config type with zero factory edits.
 *  3. SignalFactory loads AtmSigSignal with params from config.
 */
#include "../Signals/DirectionPredictor.h"
#include "../Signals/LinearComboDirectionPredictor.h"
#include "../Signals/SignalFactory.h"
#include "../Signals/AlphaSignals.h"
#include "WTSVariant.hpp"
#include <fstream>
#include <iostream>
#include <cstdlib>
#include <cmath>
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { std::cerr << "FAIL: " #a " != " #b << std::endl; std::exit(1); } } while (0)

USING_NS_WTP;
using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)
#define ASSERT_NEAR(a,b) do { auto _a=(a); auto _b=(b); if (std::fabs(_a-_b) > 1e-9) { \
    std::cerr << "FAIL: " #a "(" << _a << ") != " #b "(" << _b << ") at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

// ============================================================================
// Test 1: linear_combo from config — bounded forecast + confidence + stale gate
// ============================================================================
static void test_linear_combo_from_config()
{
    std::cout << "=== test_linear_combo_from_config ===" << std::endl;

    WTSVariant* cfg = WTSVariant::createObject();
    cfg->append("warmup_sec", 0.0);
    cfg->append("min_samples", 10);
    cfg->append("min_confidence", 0.5);
    cfg->append("min_signal_bps", 0.5);
    cfg->append("max_abs_bps", 4.0);
    cfg->append("output_ema_sec", 5.0);
    cfg->append("stale_sec", 3.0);
    cfg->append("horizon_sec", 30.0);

    WTSVariant* factors = WTSVariant::createArray();
    WTSVariant* f0 = WTSVariant::createObject();
    f0->append("type", "ema_slope_bps");
    f0->append("fast_sec", 5.0);
    f0->append("weight", 2.0);
    f0->append("scale_bps", 4.0);
    f0->append("clip_abs", 3.0);
    factors->append(f0);
    cfg->append("factors", factors);

    auto pred = DirectionPredictor::create("linear_combo");
    ASSERT_TRUE(pred != nullptr);
    ASSERT_TRUE(pred->init(cfg));

    // Steady uptrend: 100.0 → 101.0 over 40 ticks (1s apart, ~100 bps move)
    double t = 1000.0;
    for (int i = 0; i < 40; ++i) {
        t += 1.0;
        pred->onUnderlyingTick(t, 100.0 * (1.0 + 0.0001 * i));
    }
    auto fc = pred->forecast(t);
    ASSERT_TRUE(fc.ready == true);
    ASSERT_TRUE(fc.expected_move_bps > 0.0);          // positive direction
    ASSERT_TRUE(fc.expected_move_bps <= 4.0 + 1e-12); // clipped by max_abs_bps
    ASSERT_TRUE(fc.confidence >= 0.5);
    ASSERT_EQ(fc.horizon_sec, 30.0);

    // Stale feed: forecast after stale_sec must not be ready
    auto fcStale = pred->forecast(t + 10.0);
    ASSERT_TRUE(fcStale.ready == false);
    ASSERT_NEAR(fcStale.expected_move_bps, 0.0);

    // Warmup gate: fresh config with min_samples=1000 is not ready at 1 tick
    WTSVariant* cfg2 = WTSVariant::createObject();
    cfg2->append("warmup_sec", 0.0);
    cfg2->append("min_samples", 1000);
    auto pred2 = DirectionPredictor::create("linear_combo");
    ASSERT_TRUE(pred2->init(cfg2));
    pred2->onUnderlyingTick(1000.0, 100.0);
    ASSERT_TRUE(pred2->forecast(1000.0).ready == false);
    cfg2->release();

    f0->release(); factors->release(); cfg->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 2: custom predictor registration — zero factory edits
// ============================================================================
static void test_custom_predictor_registration()
{
    std::cout << "=== test_custom_predictor_registration ===" << std::endl;

    DirectionPredictor::registerType("mock_linear", []() {
        return std::make_shared<LinearComboDirectionPredictor>();
    });
    auto pred = createDirectionPredictor("mock_linear");
    ASSERT_TRUE(pred != nullptr);
    ASSERT_TRUE(createDirectionPredictor("ema_slope") != nullptr);
    ASSERT_TRUE(createDirectionPredictor("no_such_type") == nullptr);
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 3: SignalFactory loads AtmSigSignal with config params
// ============================================================================
static void test_atmsig_signal_from_config()
{
    std::cout << "=== test_atmsig_signal_from_config ===" << std::endl;

    WTSVariant* params = WTSVariant::createObject();
    params->append("weight", 0.8);
    params->append("max_pred_bps", 6.0);
    auto sig = SignalFactory::instance().createAlpha("AtmSig");
    ASSERT_TRUE(sig != nullptr);
    ASSERT_TRUE(sig->init(params));
    ASSERT_NEAR(sig->getWeight(), 0.8);
    params->release();
    std::cout << "  PASS" << std::endl;
}


// ============================================================================
// Test 4 (Step 3): integrated model file ("linear_model") + strict gate
// ============================================================================
static void test_linear_model_file()
{
    std::cout << "=== test_linear_model_file ===" << std::endl;

    const std::string goodPath = "/tmp/opencode/test_dir_model_good.yaml";
    const std::string badPath  = "/tmp/opencode/test_dir_model_bad.yaml";
    {
        std::ofstream f(goodPath);
        f << "version: 1\n"
          << "desc: [slope, vol]\n"
          << "bias_bps: 0.0\n"
          << "weights: [2.0, 0.5]\n"
          << "output_ema_sec: 5.0\n"
          << "signal:\n"
          << "  - { type: ema_slope_bps, fast_sec: 5, scale_bps: 4.0, clip_abs: 3.0 }\n"
          << "  - { type: vol_change_bps, fast_sec: 5, scale_bps: 10.0, clip_abs: 5.0 }\n";
    }
    {
        std::ofstream f(badPath);
        f << "version: 1\n"
          << "weights: [2.0, 0.5, 1.0]\n"   // 3 weights vs 1 signal → must reject
          << "signal:\n"
          << "  - { type: ema_slope_bps, fast_sec: 5 }\n";
    }

    WTSVariant* cfg = WTSVariant::createObject();
    cfg->append("model_file", goodPath.c_str());
    cfg->append("warmup_sec", 0.0);
    cfg->append("min_samples", 10);
    cfg->append("min_confidence", 0.5);
    cfg->append("max_abs_bps", 4.0);
    auto pred = DirectionPredictor::create("linear_model");
    ASSERT_TRUE(pred != nullptr);
    ASSERT_TRUE(pred->init(cfg));

    double t = 500.0;
    for (int i = 0; i < 40; ++i) { t += 1.0; pred->onUnderlyingTick(t, 100.0 * (1.0 + 0.0001 * i)); }
    auto fc = pred->forecast(t);
    ASSERT_TRUE(fc.ready && fc.expected_move_bps > 0.0 && fc.expected_move_bps <= 4.0 + 1e-12);

    // Mismatched weights vs signal must refuse to load
    WTSVariant* badCfg = WTSVariant::createObject();
    badCfg->append("model_file", badPath.c_str());
    auto badPred = DirectionPredictor::create("linear_model");
    ASSERT_TRUE(badPred != nullptr);
    ASSERT_TRUE(badPred->init(badCfg) == false);

    badCfg->release(); cfg->release();
    std::cout << "  PASS" << std::endl;
}

int main()
{
    std::cout << "WtOptionCore config-driven signal/predictor tests\n";
    test_linear_combo_from_config();
    test_custom_predictor_registration();
    test_atmsig_signal_from_config();
    test_linear_model_file();
    std::cout << "All signal/predictor config tests passed\n";
    return 0;
}
