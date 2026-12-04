/*!
 * \file test_alpha_architecture.cpp
 * \brief Tests for the explicit alpha architecture
 *        (alpha-dimension-design-revision-20261204.md, P1+P2):
 *
 *   1. AlphaMode parse / auto resolution rules.
 *   2. EMAFilter warmup accessors (count / span).
 *   3. Flow signals: bounded, dimension-clean outputs + warmup gating.
 *      - VegaFlow outputs vol points; the SOURCE trade's vega must not leak
 *        into the unit (no source-vega × target-vega cross term).
 *      - DeltaFlow outputs bounded underlying ΔF (bps pressure).
 *      - AtmSig clamps the predictor bps before converting to ΔF.
 *   4. CompositeOptionPricer alpha_adjustment mode isolation:
 *      - signals mode with an empty signal set MUST produce alpha == 0 even
 *        when legacy wgt_* are non-zero (the 12-04 silent-fallback trap);
 *      - legacy mode ignores plugin signals;
 *      - off mode hard-zeros everything;
 *      - per-channel caps clamp runaway contributions.
 */
#include "../CompositeOptionPricer.h"
#include "../Signals/AlphaSignals.h"
#include "../Signals/AlphaMode.h"
#include "../OptionData.h"
#include "../OptionGrid.h"
#include "../OptionConfigLoader.h"   // transitive WTSVariant.hpp (test_enhancements parity)
#include <iostream>
#include <cstdlib>
#include <cmath>

using namespace wt_option;

#define ASSERT_TRUE(a) do { \
    if (!(a)) { std::cerr << "FAIL: " #a " @line " << __LINE__ << std::endl; std::exit(1); } \
} while (0)
#define ASSERT_NEAR(a, b, eps) do { \
    if (std::fabs((a) - (b)) > (eps)) { \
        std::cerr << "FAIL: " #a "==" << (a) << " vs " #b "==" << (b) \
                  << " eps=" << (eps) << " @line " << __LINE__ << std::endl; \
        std::exit(1); } \
} while (0)

namespace {

std::shared_ptr<OptionData> makeOption(double delta, double vega,
                                       double bid = 9.0, double ask = 11.0,
                                       double theo = 10.0)
{
    OptionInfo info;
    info.code = "TEST.OPT";
    info.expiry = 202612;
    info.multiplier = 1;
    auto od = std::make_shared<OptionData>(info);
    OptionMarket m;
    m.bid = bid;
    m.ask = ask;
    m.last = (bid + ask) * 0.5;
    od->updateMarket(m);
    od->values(0).setTheo(theo);
    od->values(0).setPriced(true);
    od->values(0).greeks().delta() = delta;
    od->values(0).greeks().vega() = vega;
    return od;
}

wtp::WTSVariant* flowParams(double kappa, int32_t minSamples, double warmup)
{
    auto cfg = wtp::WTSVariant::createObject();
    cfg->append("weight", 1.0);
    cfg->append("kappa", kappa);
    cfg->append("min_samples", minSamples);
    cfg->append("warmup_sec", warmup);
    return cfg;   // caller keeps ownership via WTSVariant refcount
}

class TestSignal : public IAlphaSignal {
public:
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant*) override { return true; }
    double getWeight() const override { return 1.0; }
    void setWeight(double) override {}
    double getVegaAdjust(const OptionData*, const SignalContext&) const override { return m_v; }
    double getDeltaAdjust(const OptionData*, const SignalContext&) const override { return m_d; }
    double m_v = 0.0;
    double m_d = 0.0;
    std::string m_name = "TestSig";
};

// ---------------------------------------------------------------------------
void test_alpha_mode_parsing()
{
    std::cout << "=== test_alpha_mode_parsing ===" << std::endl;
    AlphaMode m = AlphaMode::Off;
    ASSERT_TRUE(parseAlphaMode("off", m) && m == AlphaMode::Off);
    ASSERT_TRUE(parseAlphaMode("signals", m) && m == AlphaMode::Signals);
    ASSERT_TRUE(parseAlphaMode("legacy", m) && m == AlphaMode::Legacy);
    ASSERT_TRUE(!parseAlphaMode("", m));
    ASSERT_TRUE(!parseAlphaMode("auto", m));
    ASSERT_TRUE(!parseAlphaMode(nullptr, m));

    // auto (0): signals.alpha section present -> Signals (all-disabled MUST
    // be off, never legacy); absent -> Legacy (old-style wgt_* configs).
    ASSERT_TRUE(resolveAlphaMode(0, true) == AlphaMode::Signals);
    ASSERT_TRUE(resolveAlphaMode(0, false) == AlphaMode::Legacy);
    // explicit always wins
    ASSERT_TRUE(resolveAlphaMode(1, true) == AlphaMode::Off);
    ASSERT_TRUE(resolveAlphaMode(2, false) == AlphaMode::Signals);
    ASSERT_TRUE(resolveAlphaMode(3, true) == AlphaMode::Legacy);
}

// ---------------------------------------------------------------------------
void test_ema_warmup_accessors()
{
    std::cout << "=== test_ema_warmup_accessors ===" << std::endl;
    EMAFilter ema;
    ASSERT_TRUE(!ema.isOK());
    ASSERT_TRUE(ema.getCount() == 0);
    ASSERT_NEAR(ema.getSpanSec(), 0.0, 1e-12);

    ema.setWindow(120.0);
    ema.update(100.0, 4.0);
    ema.update(100.0, 6.0);   // same ts -> no decay, plain mean
    ASSERT_TRUE(ema.isOK());
    ASSERT_TRUE(ema.getCount() == 2);
    ASSERT_NEAR(ema.getSpanSec(), 0.0, 1e-12);
    ASSERT_NEAR(ema.getMean(), 5.0, 1e-12);

    ema.update(200.0, 6.0);
    ASSERT_NEAR(ema.getSpanSec(), 100.0, 1e-9);
}

// ---------------------------------------------------------------------------
void test_vegaflow_bounded_and_dimensionless()
{
    std::cout << "=== test_vegaflow_bounded_and_dimensionless ===" << std::endl;
    // kappa=0.01, cap=0.02 vol pts, warmup off (min_samples=2).
    VegaFlowSignal sig;
    auto* cfg = flowParams(0.01, 2, 0.0);
    cfg->append("max_vol_shift", 0.02);
    ASSERT_TRUE(sig.init(cfg));

    // warmup gate: below min_samples -> 0
    auto odA = makeOption(0.5, 10.0);
    sig.setSignalTime(100.0);
    sig.onTradeTick("TEST.OPT", 12.0, 2.0, odA.get(), SignalContext{});
    ASSERT_NEAR(sig.getVegaAdjust(odA.get(), SignalContext{}), 0.0, 1e-12);

    sig.onTradeTick("TEST.OPT", 12.0, 3.0, odA.get(), SignalContext{});
    // mean flow = (2+3)/2 = 2.5 -> 0.01*2.5 = 0.025 -> clamped to 0.02
    ASSERT_NEAR(sig.getVegaAdjust(odA.get(), SignalContext{}), 0.02, 1e-12);

    // below-cap case: kappa=0.001, mean 2.5 -> 0.0025 vol pts
    VegaFlowSignal sig2;
    auto* cfg2 = flowParams(0.001, 2, 0.0);
    cfg2->append("max_vol_shift", 0.02);
    ASSERT_TRUE(sig2.init(cfg2));
    sig2.setSignalTime(100.0);
    sig2.onTradeTick("TEST.OPT", 12.0, 2.0, odA.get(), SignalContext{});
    sig2.onTradeTick("TEST.OPT", 12.0, 3.0, odA.get(), SignalContext{});
    ASSERT_NEAR(sig2.getVegaAdjust(odA.get(), SignalContext{}), 0.0025, 1e-12);

    // sign: prints BELOW theo are selling pressure -> negative vol shift
    VegaFlowSignal sig3;
    auto* cfg3 = flowParams(0.001, 2, 0.0);
    cfg3->append("max_vol_shift", 0.02);
    ASSERT_TRUE(sig3.init(cfg3));
    sig3.setSignalTime(100.0);
    sig3.onTradeTick("TEST.OPT", 8.0, 2.0, odA.get(), SignalContext{});
    sig3.onTradeTick("TEST.OPT", 8.0, 3.0, odA.get(), SignalContext{});
    ASSERT_NEAR(sig3.getVegaAdjust(odA.get(), SignalContext{}), -0.0025, 1e-12);

    // DIMENSION: source-vega must not leak into the unit.  A 1000x vega
    // contract with the same prints produces the identical vol shift,
    // because the flow is normalised by the reference (own) vega.
    auto odBig = makeOption(0.5, 10000.0);
    VegaFlowSignal sig4;
    auto* cfg4 = flowParams(0.001, 2, 0.0);
    cfg4->append("max_vol_shift", 0.02);
    ASSERT_TRUE(sig4.init(cfg4));
    sig4.setSignalTime(100.0);
    sig4.onTradeTick("TEST.OPT", 12.0, 2.0, odBig.get(), SignalContext{});
    sig4.onTradeTick("TEST.OPT", 12.0, 3.0, odBig.get(), SignalContext{});
    ASSERT_NEAR(sig4.getVegaAdjust(odBig.get(), SignalContext{}),
                sig2.getVegaAdjust(odA.get(), SignalContext{}), 1e-12);

    // mid prints carry no direction -> skipped
    VegaFlowSignal sig5;
    auto* cfg5 = flowParams(0.001, 2, 0.0);
    sig5.init(cfg5);
    sig5.setSignalTime(100.0);
    sig5.onTradeTick("TEST.OPT", 10.0, 50.0, odA.get(), SignalContext{});
    ASSERT_NEAR(sig5.getVegaAdjust(odA.get(), SignalContext{}), 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
void test_deltaflow_bounded_df()
{
    std::cout << "=== test_deltaflow_bounded_df ===" << std::endl;
    // kappa=0.5 bps per unit flow, cap 5 bps, warmup off (min_samples=2).
    DeltaFlowSignal sig;
    auto* cfg = flowParams(0.5, 2, 0.0);
    cfg->append("max_pressure_bps", 5.0);
    ASSERT_TRUE(sig.init(cfg));

    auto od = makeOption(0.5, 10.0);
    SignalContext ctx;
    ctx.frontForward = 4000.0;

    // warmup gate
    sig.setSignalTime(100.0);
    sig.onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    ASSERT_NEAR(sig.getDeltaAdjust(od.get(), ctx), 0.0, 1e-12);

    // raw flow = size*(|delta|/0.5) = 2, 3 -> mean 2.5 -> 1.25 bps
    // ΔF = 4000 * 1.25e-4 = 0.5
    sig.onTradeTick("TEST.OPT", 12.0, 3.0, od.get(), SignalContext{});
    ASSERT_NEAR(sig.getDeltaAdjust(od.get(), ctx), 0.5, 1e-9);

    // cap: mean 1000 -> 500 bps -> clamped to 5 bps -> ΔF = 2.0
    DeltaFlowSignal sig2;
    auto* cfg2 = flowParams(0.5, 2, 0.0);
    cfg2->append("max_pressure_bps", 5.0);
    ASSERT_TRUE(sig2.init(cfg2));
    sig2.setSignalTime(100.0);
    for (int i = 0; i < 5; i++)
        sig2.onTradeTick("TEST.OPT", 12.0, 1000.0, od.get(), SignalContext{});
    ASSERT_NEAR(sig2.getDeltaAdjust(od.get(), ctx), 2.0, 1e-9);

    // sign: sells below theo -> negative pressure
    DeltaFlowSignal sig3;
    auto* cfg3 = flowParams(0.5, 2, 0.0);
    sig3.init(cfg3);
    sig3.setSignalTime(100.0);
    sig3.onTradeTick("TEST.OPT", 8.0, 2.0, od.get(), SignalContext{});
    sig3.onTradeTick("TEST.OPT", 8.0, 3.0, od.get(), SignalContext{});
    ASSERT_NEAR(sig3.getDeltaAdjust(od.get(), ctx), -0.5, 1e-9);

    // no forward in context -> no alpha (defensive)
    ASSERT_NEAR(sig3.getDeltaAdjust(od.get(), SignalContext{}), 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
void test_atmsig_clamp()
{
    std::cout << "=== test_atmsig_clamp ===" << std::endl;
    OptionGrid grid("TEST_O", "TEST_F", nullptr, nullptr);
    AtmSigSignal sig;
    auto* cfg = wtp::WTSVariant::createObject();
    cfg->append("weight", 1.0);
    cfg->append("max_pred_bps", 10.0);
    ASSERT_TRUE(sig.init(cfg));

    SignalContext ctx;
    ctx.grid = &grid;
    ctx.frontForward = 4000.0;

    grid.setAtmSig(0.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 0.0, 1e-12);

    grid.setAtmSig(5.0);   // 5 bps
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 4000.0 * 5e-4, 1e-9);

    grid.setAtmSig(500.0); // clamped to 10 bps
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 4000.0 * 10e-4, 1e-9);

    grid.setAtmSig(-500.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), -4000.0 * 10e-4, 1e-9);

    // no forward -> no alpha
    SignalContext noFwd;
    noFwd.grid = &grid;
    noFwd.frontForward = NAN;
    grid.setAtmSig(5.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, noFwd), 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
void test_pricer_alpha_mode_isolation()
{
    std::cout << "=== test_pricer_alpha_mode_isolation ===" << std::endl;
    auto od = makeOption(0.5, 10.0);   // delta 0.5, vega 10
    const double delta = 0.5, vega = 10.0;

    // Legacy weights are NON-ZERO — the no-fallback assertion below only has
    // teeth if the legacy path would have produced a non-zero alpha.
    CompositeOptionPricerConfig cfg;
    cfg.wgt_vegaflow = 5.0;
    cfg.wgt_rollema = 5.0;
    cfg.wgt_deltaflow = 5.0;
    cfg.wgt_atmsig = 5.0;
    cfg.wgt_frontfut_skew = 5.0;

    // --- signals mode, EMPTY signal set -> alpha MUST be 0 (no fallback) ---
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    {
        CompositeOptionPricer pricer(cfg, nullptr, nullptr);
        pricer.setAlphaSignals({});
        ASSERT_TRUE(pricer.effectiveAlphaMode() == AlphaMode::Signals);
        pricer.computeAlphaOnly(od.get());
        ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);
    }

    // --- signals mode + plugin signal: only the plugin contributes --------
    {
        CompositeOptionPricer pricer(cfg, nullptr, nullptr);
        auto ts = std::make_shared<TestSignal>();
        ts->m_v = 0.01;   // vol points
        ts->m_d = 0.2;    // underlying price units
        pricer.setAlphaSignals({ts});
        pricer.computeAlphaOnly(od.get());
        const double expected = vega * 0.01 + delta * 0.2;
        ASSERT_NEAR(od->values(0).alpha().total, expected, 1e-9);
    }

    // --- legacy mode: plugin signals are IGNORED --------------------------
    {
        cfg.alpha_mode = static_cast<int>(AlphaMode::Legacy);
        CompositeOptionPricer pricer(cfg, nullptr, nullptr);
        auto ts = std::make_shared<TestSignal>();
        ts->m_v = 0.01;
        ts->m_d = 0.2;
        pricer.setAlphaSignals({ts});
        ASSERT_TRUE(pricer.effectiveAlphaMode() == AlphaMode::Legacy);
        pricer.computeAlphaOnly(od.get());
        // legacy internal state (m_ema_*/m_prop_*) is all-zero here, so the
        // legacy formula itself contributes 0 — crucially the TestSignal
        // values must NOT leak in.
        ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);
    }

    // --- forced off: even a loaded signal set contributes nothing ---------
    {
        CompositeOptionPricer pricer(cfg, nullptr, nullptr);
        auto ts = std::make_shared<TestSignal>();
        ts->m_v = 0.01;
        ts->m_d = 0.2;
        pricer.setAlphaSignals({ts});
        pricer.forceAlphaOff();
        ASSERT_TRUE(pricer.effectiveAlphaMode() == AlphaMode::Off);
        pricer.computeAlphaOnly(od.get());
        ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);
    }

    // --- per-channel caps clamp runaway contributions ---------------------
    {
        cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
        CompositeOptionPricer pricer(cfg, nullptr, nullptr);
        pricer.setAlphaCaps(50.0, 10.0, 55.0);
        auto ts = std::make_shared<TestSignal>();
        ts->m_v = 1e6;   // vega channel raw: 10 * 1e6 = 1e7  -> cap 50
        ts->m_d = 100.0; // delta channel raw: 0.5 * 100 = 50 -> cap 10
        pricer.setAlphaSignals({ts});
        pricer.computeAlphaOnly(od.get());
        // vega 50 + delta 10 = 60 -> total cap 55
        ASSERT_NEAR(od->values(0).alpha().total, 55.0, 1e-9);
        // negative direction is clamped symmetrically
        ts->m_v = -1e6;
        ts->m_d = -100.0;
        pricer.computeAlphaOnly(od.get());
        ASSERT_NEAR(od->values(0).alpha().total, -55.0, 1e-9);
    }
}

} // namespace

int main()
{
    test_alpha_mode_parsing();
    test_ema_warmup_accessors();
    test_vegaflow_bounded_and_dimensionless();
    test_deltaflow_bounded_df();
    test_atmsig_clamp();
    test_pricer_alpha_mode_isolation();
    std::cout << "ALL alpha-architecture tests PASSED" << std::endl;
    return 0;
}
