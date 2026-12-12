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
#include "../SignalHost.h"
#include "../Sha256.h"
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

// ============================================================================
// Tests (T4.1/T4.5, remediation): SignalHost must not swallow predictor init
// failures; model artifact fingerprint (sha256) via the audit trail.
// ============================================================================
static void test_signalhost_load_error_states()
{
    std::cout << "=== test_signalhost_load_error_states ===" << std::endl;

    // a) unknown predictor type → explicit load_error, no instance
    {
        WTSVariant* root = WTSVariant::createObject();
        WTSVariant* pred = WTSVariant::createObject();
        WTSVariant* ud = WTSVariant::createObject();
        ud->append("enable", true);
        ud->append("type", "no_such_predictor");
        pred->append("underlying_direction", ud);
        root->append("predictor", pred);

        SignalHost host;
        host.setupPredictor(root);
        ASSERT_TRUE(!host.hasPredictor());
        ASSERT_TRUE(host.dirPredictorLoadError().find("unknown predictor type")
                    != std::string::npos);
        ud->release(); pred->release(); root->release();
    }

    // b) linear_model with a MISSING model_file → init fails → load_error
    //    (regression: pre-T4.1 the instance was kept and logged as loaded)
    {
        WTSVariant* root = WTSVariant::createObject();
        WTSVariant* pred = WTSVariant::createObject();
        WTSVariant* ud = WTSVariant::createObject();
        ud->append("enable", true);
        ud->append("type", "linear_model");
        WTSVariant* params = WTSVariant::createObject();
        params->append("model_file", "/tmp/opencode/no_such_model_file.yaml");
        ud->append("params", params);
        pred->append("underlying_direction", ud);
        root->append("predictor", pred);

        SignalHost host;
        host.setupPredictor(root);
        ASSERT_TRUE(!host.hasPredictor());
        ASSERT_TRUE(host.dirPredictorLoadError().find("init failed")
                    != std::string::npos);
        params->release(); ud->release(); pred->release(); root->release();
    }

    // c) valid ema_slope config → loaded, no error
    {
        WTSVariant* root = WTSVariant::createObject();
        WTSVariant* pred = WTSVariant::createObject();
        WTSVariant* ud = WTSVariant::createObject();
        ud->append("enable", true);
        ud->append("type", "ema_slope");
        WTSVariant* params = WTSVariant::createObject();
        params->append("fast_sec", 5.0);
        params->append("warmup_sec", 0.0);
        params->append("min_samples", 3);
        ud->append("params", params);
        pred->append("underlying_direction", ud);
        root->append("predictor", pred);

        SignalHost host;
        host.setupPredictor(root);
        ASSERT_TRUE(host.hasPredictor());
        ASSERT_TRUE(host.dirPredictorLoadError().empty());
        params->release(); ud->release(); pred->release(); root->release();
    }

    std::cout << "  PASS" << std::endl;
}

static void test_sha256_vectors()
{
    std::cout << "=== test_sha256_vectors ===" << std::endl;
    // FIPS 180-4 test vectors via file digests (incl. the 56-byte block
    // boundary edge and a multi-block input).
    const char* emptyP = "/tmp/opencode/sha_vec_empty.bin";
    const char* abcP   = "/tmp/opencode/sha_vec_abc.bin";
    const char* b56P   = "/tmp/opencode/sha_vec_56.bin";
    const char* a1kP   = "/tmp/opencode/sha_vec_1k.bin";
    { std::ofstream f(emptyP); }
    { std::ofstream f(abcP);   f << "abc"; }
    { std::ofstream f(b56P);   f << "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"; }
    { std::ofstream f(a1kP);   for (int i = 0; i < 1000; ++i) f << 'a'; }

    ASSERT_TRUE(Sha256::hexOfFile(emptyP)
        == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    ASSERT_TRUE(Sha256::hexOfFile(abcP)
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    ASSERT_TRUE(Sha256::hexOfFile(b56P)
        == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    ASSERT_TRUE(Sha256::hexOfFile(a1kP)
        == "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
    ASSERT_TRUE(Sha256::hexOfFile("/tmp/opencode/sha_vec_missing.bin").empty());
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test (T4.4, remediation): linear_model STRICT validation — a bad model
// file or out-of-range runtime gate is a hard load failure, never a silent
// default substitution or skipped factor.
// ============================================================================
static void test_linear_model_strict_validation()
{
    std::cout << "=== test_linear_model_strict_validation ===" << std::endl;

    auto loadModel = [](const std::string& body,
                        const std::string& runtimeParams = "") -> bool {
        static int caseId = 0;
        const std::string path = "/tmp/opencode/test_lm_strict_" + std::to_string(++caseId) + ".yaml";
        { std::ofstream f(path); f << body; }
        WTSVariant* cfg = WTSVariant::createObject();
        cfg->append("model_file", path.c_str());
        // runtimeParams: "key:value;" pairs appended as numeric gates
        if (!runtimeParams.empty()) {
            size_t pos = 0;
            while (pos < runtimeParams.size()) {
                size_t semi = runtimeParams.find(';', pos);
                if (semi == std::string::npos) semi = runtimeParams.size();
                const std::string kv = runtimeParams.substr(pos, semi - pos);
                const size_t colon = kv.find(':');
                if (colon != std::string::npos)
                    cfg->append(kv.substr(0, colon).c_str(),
                                std::atof(kv.substr(colon + 1).c_str()));
                pos = semi + 1;
            }
        }
        auto pred = DirectionPredictor::create("linear_model");
        const bool ok = pred && pred->init(cfg);
        cfg->release();
        return ok;
    };

    const std::string goodFactors =
        "version: 1\n"
        "signal:\n"
        "  - { type: ema_slope_bps, fast_sec: 5, scale_bps: 4.0, clip_abs: 3.0 }\n"
        "weights: [1.0]\n";

    // 1) missing scale_bps → refuse (was silently defaulted to 5.0)
    ASSERT_TRUE(!loadModel(
        "version: 1\nsignal:\n"
        "  - { type: ema_slope_bps, fast_sec: 5, clip_abs: 3.0 }\nweights: [1.0]\n"));

    // 2) negative clip_abs → refuse (was silently clamped to 3.0)
    ASSERT_TRUE(!loadModel(
        "version: 1\nsignal:\n"
        "  - { type: ema_slope_bps, fast_sec: 5, scale_bps: 4.0, clip_abs: -1.0 }\n"
        "weights: [1.0]\n"));

    // 3) missing fast_sec → refuse (was silently defaulted to 20.0)
    ASSERT_TRUE(!loadModel(
        "version: 1\nsignal:\n"
        "  - { type: ema_slope_bps, scale_bps: 4.0, clip_abs: 3.0 }\nweights: [1.0]\n"));

    // 4) unknown factor type → refuse (was silently skipped in linear_combo)
    ASSERT_TRUE(!loadModel(
        "version: 1\nsignal:\n"
        "  - { type: no_such_factor, fast_sec: 5, scale_bps: 4.0, clip_abs: 3.0 }\n"
        "weights: [1.0]\n"));

    // 5) unknown model-file key (runtime gate misplaced into the model file)
    //    must refuse — a silently-ignored key is the D3/D5 drift class.
    ASSERT_TRUE(!loadModel(goodFactors +
        "min_confidence: 1.5\n"));

    // 5b) out-of-range runtime gate on the MAIN config: min_confidence > 1
    //     must refuse (strict gate validation).
    ASSERT_TRUE(!loadModel(goodFactors, "min_confidence:1.5;"));

    // 6) max_abs_bps <= 0 (runtime gate) must refuse.
    ASSERT_TRUE(!loadModel(goodFactors, "max_abs_bps:0.0;"));

    // 7) a fully-specified valid model + in-range gates still load.
    ASSERT_TRUE(loadModel(goodFactors, "min_confidence:0.5;"));

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test (T4.7, remediation): linear_model must be tick-for-tick equivalent to
// an explicit linear_combo with the same factors/weights/bias/gates.
// ============================================================================
static void test_linear_model_equals_linear_combo()
{
    std::cout << "=== test_linear_model_equals_linear_combo ===" << std::endl;
    const std::string path = "/tmp/opencode/test_lm_equiv.yaml";
    {
        std::ofstream f(path);
        f << "version: 1\n"
          << "bias_bps: 0.5\n"
          << "output_ema_sec: 3.0\n"
          << "weights: [2.0, 1.0]\n"
          << "signal:\n"
          << "  - { type: ema_slope_bps, fast_sec: 5, scale_bps: 4.0, clip_abs: 3.0 }\n"
          << "  - { type: vol_change_bps, fast_sec: 5, scale_bps: 10.0, clip_abs: 5.0 }\n";
    }

    // linear_model via model file (runtime gates on the params)
    WTSVariant* mcfg = WTSVariant::createObject();
    mcfg->append("model_file", path.c_str());
    mcfg->append("warmup_sec", 0.0);
    mcfg->append("min_samples", 10);
    mcfg->append("min_confidence", 0.5);
    mcfg->append("max_abs_bps", 6.0);
    auto m = DirectionPredictor::create("linear_model");
    ASSERT_TRUE(m != nullptr);
    ASSERT_TRUE(m->init(mcfg));

    // equivalent explicit linear_combo
    WTSVariant* ccfg = WTSVariant::createObject();
    WTSVariant* factors = WTSVariant::createArray();
    const char* types[] = {"ema_slope_bps", "vol_change_bps"};
    const double fasts[] = {5.0, 5.0};
    const double scales[] = {4.0, 10.0};
    const double clips[] = {3.0, 5.0};
    const double weights[] = {2.0, 1.0};
    for (int i = 0; i < 2; ++i) {
        WTSVariant* f = WTSVariant::createObject();
        f->append("type", types[i]);
        f->append("fast_sec", fasts[i]);
        f->append("scale_bps", scales[i]);
        f->append("clip_abs", clips[i]);
        f->append("weight", weights[i]);
        factors->append(f);
        f->release();
    }
    ccfg->append("factors", factors);   // ccfg owns it
    ccfg->append("bias_bps", 0.5);
    ccfg->append("output_ema_sec", 3.0);
    ccfg->append("warmup_sec", 0.0);
    ccfg->append("min_samples", 10);
    ccfg->append("min_confidence", 0.5);
    ccfg->append("max_abs_bps", 6.0);
    auto c = DirectionPredictor::create("linear_combo");
    ASSERT_TRUE(c != nullptr);
    ASSERT_TRUE(c->init(ccfg));

    // identical deterministic price path — forecasts must match every tick
    double t = 1000.0;
    double price = 100.0;
    int compared = 0;
    for (int i = 0; i < 300; ++i) {
        t += 1.0;
        price *= 1.0 + 0.0004 * (((i % 9) - 4) / 9.0);
        m->onUnderlyingTick(t, price);
        c->onUnderlyingTick(t, price);
        const auto fm = m->forecast(t);
        const auto fc = c->forecast(t);
        ASSERT_TRUE(fm.ready == fc.ready);
        ASSERT_TRUE(std::fabs(fm.expected_move_bps - fc.expected_move_bps) < 1e-12);
        ASSERT_TRUE(std::fabs(fm.confidence - fc.confidence) < 1e-12);
        ASSERT_TRUE(fm.horizon_sec == fc.horizon_sec);
        ++compared;
    }
    ASSERT_TRUE(compared == 300);
    std::cout << "  compared " << compared << " ticks: forecasts identical" << std::endl;

    mcfg->release();
    ccfg->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test (Ch.19 #6, finalized): vol_change_bps is REAL 1s log-return volatility
// change — steady drift has zero return-std diff (decollinear with slope),
// vol expansion is positive, vol contraction is negative.
// ============================================================================
static void test_vol_change_bps_real_volatility()
{
    std::cout << "=== test_vol_change_bps_real_volatility ===" << std::endl;

    auto runPath = [](const std::vector<double>& prices) -> DirectionForecast {
        WTSVariant* cfg = WTSVariant::createObject();
        cfg->append("warmup_sec", 0.0);
        cfg->append("min_samples", 4);
        cfg->append("min_confidence", 0.0);
        cfg->append("min_signal_bps", 0.0);
        cfg->append("output_ema_sec", 1.0);
        cfg->append("max_abs_bps", 10.0);
        WTSVariant* factors = WTSVariant::createArray();
        WTSVariant* f = WTSVariant::createObject();
        f->append("type", "vol_change_bps");
        f->append("fast_sec", 5.0);
        f->append("scale_bps", 2.0);
        f->append("clip_abs", 5.0);
        f->append("weight", 1.0);
        factors->append(f);
        cfg->append("factors", factors);

        auto pred = DirectionPredictor::create("linear_combo");
        const bool ok = pred && pred->init(cfg);
        ASSERT_TRUE(ok);
        double t = 2000.0;
        for (double p : prices) {
            t += 1.0;
            pred->onUnderlyingTick(t, p);
        }
        auto fc = pred->forecast(t);
        f->release(); factors->release(); cfg->release();
        return fc;
    };

    // 1) Steady log-drift: every 1s return identical → std=0 → ~0 feature.
    {
        std::vector<double> px;
        double p = 100.0;
        for (int i = 0; i < 50; ++i) { px.push_back(p); p *= std::exp(0.0006); }
        auto fc = runPath(px);
        ASSERT_TRUE(fc.ready);
        ASSERT_TRUE(std::fabs(fc.expected_move_bps) < 1e-6);   // decollinear with slope
    }

    // 2) Vol expansion: quiet slow regime then large alternating fast steps.
    {
        std::vector<double> px;
        double p = 100.0;
        for (int i = 0; i < 40; ++i) { p *= std::exp((i % 2 ? 1 : -1) * 0.00002); px.push_back(p); }
        for (int i = 0; i < 5; ++i)  { p *= std::exp((i % 2 ? 1 : -1) * 0.0020);  px.push_back(p); }
        auto fc = runPath(px);
        ASSERT_TRUE(fc.ready);
        ASSERT_TRUE(fc.expected_move_bps > 0.5);   // fast std >> slow std → positive
    }

    // 3) Vol contraction: large slow-regime swings then quiet fast steps.
    {
        std::vector<double> px;
        double p = 100.0;
        for (int i = 0; i < 40; ++i) { p *= std::exp((i % 2 ? 1 : -1) * 0.0020);  px.push_back(p); }
        for (int i = 0; i < 5; ++i)  { p *= std::exp((i % 2 ? 1 : -1) * 0.00002); px.push_back(p); }
        auto fc = runPath(px);
        ASSERT_TRUE(fc.ready);
        ASSERT_TRUE(fc.expected_move_bps < -0.5);  // fast std << slow std → negative
    }

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// 2026-12-12 signal audit: O(1) prefix-sum windowStd matches the two-pass
// reference over the most recent n 1s log returns.
// ============================================================================
static void test_vol_change_bps_window_reference()
{
    std::cout << "=== test_vol_change_bps_window_reference ===" << std::endl;
    WTSVariant* cfg = WTSVariant::createObject();
    cfg->append("warmup_sec", 0.0);
    cfg->append("min_samples", 6);
    cfg->append("min_confidence", 0.0);
    cfg->append("min_signal_bps", 0.0);
    cfg->append("output_ema_sec", 0.001);   // converges to raw in one 1s step
    cfg->append("max_abs_bps", 1000.0);
    WTSVariant* factors = WTSVariant::createArray();
    WTSVariant* f = WTSVariant::createObject();
    f->append("type", "vol_change_bps");
    f->append("fast_sec", 4.0);     // fastRetCap=4, slowRetCap=16
    f->append("scale_bps", 100.0);
    f->append("clip_abs", 100.0);
    f->append("weight", 1.0);
    factors->append(f);
    cfg->append("factors", factors);

    auto pred = DirectionPredictor::create("linear_combo");
    ASSERT_TRUE(pred && pred->init(cfg));

    // Non-uniform tick path across 40s (> slowRetCap=16, exercising ring
    // wraparound).  Reference returns follow the exact 1s-bucket rule:
    // last price in each bucket is kept; bucket close emits log(p / prevClose).
    double p = 100.0;
    const double steps[] = {0.0004, -0.0011, 0.0009, 0.0002, -0.0020, 0.0015,
                            0.0007, -0.0003, 0.0012, -0.0018, 0.0005, 0.0009};
    std::vector<std::pair<double, double>> ticks;
    double t = 5000.0;
    ticks.emplace_back(t, p);
    for (int i = 0; i < 40; ++i) {
        t += 1.0;
        p *= std::exp(steps[i % 12]);
        ticks.emplace_back(t - 0.4, p * 1.0007);   // same-bucket earlier print
        ticks.emplace_back(t, p);                  // bucket-opening print
    }
    std::vector<double> rets;
    uint64_t lastBucket = 0;
    double lastCloseLog = 0.0;
    for (const auto& [ts, px] : ticks) {
        pred->onUnderlyingTick(ts, px);
        const uint64_t b = static_cast<uint64_t>(std::floor(ts));
        if (lastBucket == 0) {
            lastBucket = b;
            lastCloseLog = std::log(px);
        } else if (b > lastBucket) {
            rets.push_back(std::log(px) - lastCloseLog);
            lastBucket = b;
            lastCloseLog = std::log(px);
        } else {
            lastCloseLog = std::log(px);
        }
    }
    // `rets` holds one entry per completed bucket (the final bucket has not
    // closed yet); drop the oldest entries if >16 just like the ring buffer.
    if (rets.size() > 16) rets.erase(rets.begin(), rets.end() - 16);
    const auto fc = pred->forecast(t);
    ASSERT_TRUE(fc.ready);

    auto sampleStd = [](const std::vector<double>& r, size_t n) {
        const size_t base = r.size() - n;
        double sum = 0.0;
        for (size_t i = base; i < r.size(); ++i) sum += r[i];
        const double mean = sum / n;
        double acc = 0.0;
        for (size_t i = base; i < r.size(); ++i) {
            const double d = r[i] - mean;
            acc += d * d;
        }
        return std::sqrt(acc / (n - 1));
    };
    const double sdFast = sampleStd(rets, 4);
    const double sdSlow = sampleStd(rets, 6);
    const double expectedBps = (sdFast - sdSlow) * 1e4 / 100.0;
    ASSERT_NEAR(fc.expected_move_bps, expectedBps);

    f->release(); factors->release(); cfg->release();
    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// 2026-12-12 signal audit: publishForecast throttles evaluator sampling while
// keeping the grid forecast slot refreshed on every tick.
// ============================================================================
static void test_publish_forecast_eval_throttle()
{
    std::cout << "=== test_publish_forecast_eval_throttle ===" << std::endl;
    WTSVariant* root = WTSVariant::createObject();
    WTSVariant* pred = WTSVariant::createObject();
    WTSVariant* ud = WTSVariant::createObject();
    ud->append("enable", true);
    ud->append("type", "ema_slope");
    WTSVariant* params = WTSVariant::createObject();
    params->append("fast_sec", 2.0);
    params->append("warmup_sec", 0.0);
    params->append("min_samples", 2);
    params->append("min_confidence", 0.0);
    params->append("min_signal_bps", 0.0);
    params->append("horizon_sec", 1.0);
    ud->append("params", params);
    pred->append("underlying_direction", ud);
    root->append("predictor", pred);

    OptionGrid grid("cu", "SHFE.cu.2607", nullptr, nullptr);
    OptionGrid::TickDataRef fut;
    fut.price = 71000; fut.bid = 70990; fut.ask = 71010;
    grid.onTick("SHFE.cu.2607", fut);

    PredictionEvaluator eval;
    double clockSec = 100.0;
    eval.setGetTimeFn([&]() { return clockSec; });

    // Default 200ms throttle: 6 ticks 50ms apart -> only t=100.00 and t=100.20
    // recorded (2 samples instead of 6).
    {
        SignalHost host;
        host.setupPredictor(root);
        host.setPredictionEvaluator(&eval);
        for (int i = 0; i < 6; ++i) {
            const double t = 100.0 + 0.05 * i;
            host.onUnderlyingTick(t, 71000.0 + i * 10.0);
            host.publishForecast(t, &grid);
        }
        ASSERT_TRUE(grid.getAtmSigForecast(100.25) != 0.0);   // slot still fresh
        clockSec = 102.0;
        eval.onRealized(71100.0);
        ASSERT_EQ(eval.resolvedCount(), 2u);
    }

    // Throttle disabled (<=0): every tick records.
    {
        PredictionEvaluator evalAll;
        clockSec = 200.0;
        evalAll.setGetTimeFn([&]() { return clockSec; });
        SignalHost host;
        host.setupPredictor(root);
        host.setPredictionEvaluator(&evalAll);
        host.setEvalSampleIntervalSec(0.0);
        for (int i = 0; i < 6; ++i) {
            const double t = 200.0 + 0.05 * i;
            host.onUnderlyingTick(t, 71000.0 + i * 10.0);
            host.publishForecast(t, &grid);
        }
        clockSec = 202.0;
        evalAll.onRealized(71100.0);
        ASSERT_EQ(evalAll.resolvedCount(), 6u);
    }

    params->release(); ud->release(); pred->release(); root->release();
    std::cout << "  PASS" << std::endl;
}

int main()
{
    std::cout << "WtOptionCore config-driven signal/predictor tests\n";
    test_linear_combo_from_config();
    test_custom_predictor_registration();
    test_atmsig_signal_from_config();
    test_linear_model_file();
    test_signalhost_load_error_states();
    test_sha256_vectors();
    test_linear_model_strict_validation();
    test_linear_model_equals_linear_combo();
    test_vol_change_bps_real_volatility();
    test_vol_change_bps_window_reference();
    test_publish_forecast_eval_throttle();
    std::cout << "All signal/predictor config tests passed\n";
    return 0;
}
