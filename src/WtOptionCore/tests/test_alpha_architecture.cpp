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
#include "pricing/CompositeOptionPricer.h"
#include "Signals/AlphaSignals.h"
#include "Signals/AlphaMode.h"
#include "Signals/DirectionPredictor.h"
#include "data/OptionData.h"
#include "data/OptionGrid.h"
#include "config/OptionConfigLoader.h"   // transitive WTSVariant.hpp (test_enhancements parity)
#include <iostream>
#include <cstdlib>
#include <cmath>
#include <limits>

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

// ---------------------------------------------------------------------------
// P0-1a (framework-alignment-upgrade-plan-20261204.md §3.4): flow signals
// gate on freshness — a stalled trade feed must zero the output instead of
// emitting the frozen warmup-passed EMA value forever.
// ---------------------------------------------------------------------------
void test_flow_staleness_gate()
{
    std::cout << "=== test_flow_staleness_gate ===" << std::endl;
    auto od = makeOption(0.5, 10.0);

    // VegaFlow: stale_sec=10, warmup off (min_samples=2).
    VegaFlowSignal sig;
    auto* cfg = flowParams(0.001, 2, 0.0);
    cfg->append("stale_sec", 10.0);
    ASSERT_TRUE(sig.init(cfg));
    sig.setSignalTime(100.0);
    sig.onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    sig.onTradeTick("TEST.OPT", 12.0, 3.0, od.get(), SignalContext{});

    SignalContext fresh;
    fresh.time = 105.0;                       // 5s after last update
    ASSERT_NEAR(sig.getVegaAdjust(od.get(), fresh), 0.0025, 1e-12);

    SignalContext stale;
    stale.time = 111.0;                        // 11s > stale_sec=10 -> zero
    ASSERT_NEAR(sig.getVegaAdjust(od.get(), stale), 0.0, 1e-12);

    // Boundary: exactly stale_sec (10s) is still fresh (strictly-greater test).
    stale.time = 110.0;
    ASSERT_NEAR(sig.getVegaAdjust(od.get(), stale), 0.0025, 1e-12);

    // Default config (no stale_sec key) keeps the 300s default: 150s is fresh.
    VegaFlowSignal sig2;
    auto* cfg2 = flowParams(0.001, 2, 0.0);
    ASSERT_TRUE(sig2.init(cfg2));
    sig2.setSignalTime(100.0);
    sig2.onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    sig2.onTradeTick("TEST.OPT", 12.0, 3.0, od.get(), SignalContext{});
    SignalContext mid;
    mid.time = 250.0;
    ASSERT_NEAR(sig2.getVegaAdjust(od.get(), mid), 0.0025, 1e-12);
    mid.time = 500.0;                          // 400s > 300s default -> zero
    ASSERT_NEAR(sig2.getVegaAdjust(od.get(), mid), 0.0, 1e-12);

    // DeltaFlow: same gate on the delta channel (needs frontForward for output).
    DeltaFlowSignal dsig;
    auto* dcfg = flowParams(0.5, 2, 0.0);
    dcfg->append("stale_sec", 10.0);
    ASSERT_TRUE(dsig.init(dcfg));
    dsig.setSignalTime(100.0);
    dsig.onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    dsig.onTradeTick("TEST.OPT", 12.0, 3.0, od.get(), SignalContext{});

    SignalContext dfresh;
    dfresh.time = 105.0;
    dfresh.frontForward = 4000.0;
    ASSERT_NEAR(dsig.getDeltaAdjust(od.get(), dfresh), 0.5, 1e-9);
    SignalContext dstale = dfresh;
    dstale.time = 150.0;
    ASSERT_NEAR(dsig.getDeltaAdjust(od.get(), dstale), 0.0, 1e-12);

    // EMAFilter accessor: last update timestamp round-trip.
    EMAFilter ema;
    ASSERT_NEAR(ema.getLastTv(), 0.0, 1e-12);
    ema.update(1234.5, 1.0);
    ASSERT_NEAR(ema.getLastTv(), 1234.5, 1e-9);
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
    // P0-4: mixed case must parse (was silently treated as junk -> alpha off).
    ASSERT_TRUE(parseAlphaMode("Signals", m) && m == AlphaMode::Signals);
    ASSERT_TRUE(parseAlphaMode("LEGACY", m) && m == AlphaMode::Legacy);
    ASSERT_TRUE(parseAlphaMode("oFF", m) && m == AlphaMode::Off);
    ASSERT_TRUE(!parseAlphaMode("", m));
    ASSERT_TRUE(!parseAlphaMode("auto", m));
    ASSERT_TRUE(!parseAlphaMode("signal", m));   // prefix is not enough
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
// P1/§2.4: per-time normalisation makes the flow output split-INVARIANT —
// the same total flow gives the same output whether it arrives as one big
// print or many small ones (the default per-print mean does NOT have this
// property).  Default (off) preserves the legacy per-print-mean behaviour.
// ---------------------------------------------------------------------------
void test_flow_per_time_norm()
{
    std::cout << "=== test_flow_per_time_norm ===" << std::endl;
    auto od = makeOption(0.5, 10.0);

    // per_time_norm=true, tiny kappa to stay below the vol-shift cap.
    // min_samples=1 so a single big print also passes the warmup gate.
    auto mk = [](bool perTime) {
        auto* cfg = flowParams(0.001, 1, 0.0);
        cfg->append("max_vol_shift", 1.0);   // cap high so it does not bind
        if (perTime) cfg->append("per_time_norm", true);
        return cfg;
    };

    // Signal A: total flow 4 split into 4 prints of size 1 (same timestamp).
    VegaFlowSignal sigA;
    ASSERT_TRUE(sigA.init(mk(true)));
    sigA.setSignalTime(100.0);
    for (int i = 0; i < 4; i++)
        sigA.onTradeTick("TEST.OPT", 12.0, 1.0, od.get(), SignalContext{});

    // Signal B: same total flow 4 as ONE print.
    VegaFlowSignal sigB;
    ASSERT_TRUE(sigB.init(mk(true)));
    sigB.setSignalTime(100.0);
    sigB.onTradeTick("TEST.OPT", 12.0, 4.0, od.get(), SignalContext{});

    SignalContext ctx;
    ctx.time = 100.0;
    const double a = sigA.getVegaAdjust(od.get(), ctx);
    const double b = sigB.getVegaAdjust(od.get(), ctx);
    ASSERT_TRUE(a > 0);
    // per-time: split-invariant — 4x1 prints == 1x4 print (same decayed sum).
    ASSERT_NEAR(a, b, 1e-9);

    // Default (per-print mean): NOT split-invariant — mean of 4x1 is 1,
    // mean of 1x4 is 4, so B's output is ~4x A's.
    VegaFlowSignal sigC;
    ASSERT_TRUE(sigC.init(mk(false)));
    sigC.setSignalTime(100.0);
    for (int i = 0; i < 4; i++)
        sigC.onTradeTick("TEST.OPT", 12.0, 1.0, od.get(), SignalContext{});
    VegaFlowSignal sigD;
    ASSERT_TRUE(sigD.init(mk(false)));
    sigD.setSignalTime(100.0);
    sigD.onTradeTick("TEST.OPT", 12.0, 4.0, od.get(), SignalContext{});
    const double c = sigC.getVegaAdjust(od.get(), ctx);
    const double d = sigD.getVegaAdjust(od.get(), ctx);
    ASSERT_NEAR(d, 4.0 * c, 1e-9);   // legacy mean couples to print splitting

    // EMAFilter decay-rate accessor sanity: window 120s -> alpha = ln2/120.
    EMAFilter ema;
    ema.setWindow(120.0);
    ASSERT_NEAR(ema.getDecayRate(), std::log(2.0) / 120.0, 1e-12);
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
    ctx.time = 1000.0;   // forecast validity is checked against ctx.time

    // no forecast published -> slot empty -> 0 (pre-P3 production behaviour)
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 0.0, 1e-12);

    // within horizon: signal flows through, clamped by max_pred_bps
    grid.setAtmSigForecast(5.0, /*issuedAt*/ 995.0, /*horizon*/ 30.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 4000.0 * 5e-4, 1e-9);

    grid.setAtmSigForecast(500.0, 995.0, 30.0);   // clamped to 10 bps
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 4000.0 * 10e-4, 1e-9);

    grid.setAtmSigForecast(-500.0, 995.0, 30.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), -4000.0 * 10e-4, 1e-9);

    // expired forecast (issued before now-horizon) -> 0 (stalled-feed guard)
    grid.setAtmSigForecast(5.0, /*issuedAt*/ 900.0, /*horizon*/ 30.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, ctx), 0.0, 1e-12);

    // no forward -> no alpha
    SignalContext noFwd;
    noFwd.grid = &grid;
    noFwd.frontForward = NAN;
    noFwd.time = 1000.0;
    grid.setAtmSigForecast(5.0, 995.0, 30.0);
    ASSERT_NEAR(sig.getDeltaAdjust(nullptr, noFwd), 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
void test_grid_forecast_slot_expiry()
{
    std::cout << "=== test_grid_forecast_slot_expiry ===" << std::endl;
    OptionGrid grid("TEST_O", "TEST_F", nullptr, nullptr);
    ASSERT_TRUE(!grid.hasAtmSigForecast());
    ASSERT_NEAR(grid.getAtmSigForecast(12345.0), 0.0, 1e-12);

    grid.setAtmSigForecast(3.0, /*issuedAt*/ 100.0, /*horizon*/ 30.0);
    ASSERT_TRUE(grid.hasAtmSigForecast());
    ASSERT_NEAR(grid.getAtmSigForecast(100.0), 3.0, 1e-12);
    ASSERT_NEAR(grid.getAtmSigForecast(129.9), 3.0, 1e-12);
    ASSERT_NEAR(grid.getAtmSigForecast(130.0), 3.0, 1e-12);   // horizon inclusive
    ASSERT_NEAR(grid.getAtmSigForecast(130.1), 0.0, 1e-12);   // expired
    ASSERT_NEAR(grid.getAtmSigForecast(500.0), 0.0, 1e-12);

    // midnight rollover: issued 86395, read at 00:00:05 next day (5.0)
    grid.setAtmSigForecast(-2.0, /*issuedAt*/ 86395.0, /*horizon*/ 30.0);
    ASSERT_NEAR(grid.getAtmSigForecast(5.0), -2.0, 1e-12);
    ASSERT_NEAR(grid.getAtmSigForecast(40.0), 0.0, 1e-12);    // expired
}

// ---------------------------------------------------------------------------
void test_direction_predictor_ema_slope()
{
    std::cout << "=== test_direction_predictor_ema_slope ===" << std::endl;
    auto pred = createDirectionPredictor("ema_slope");
    ASSERT_TRUE(pred != nullptr);
    ASSERT_TRUE(createDirectionPredictor("no_such_type") == nullptr);

    auto* cfg = wtp::WTSVariant::createObject();
    cfg->append("fast_sec", 20.0);
    cfg->append("warmup_sec", 0.0);      // tests: no time warmup
    cfg->append("min_samples", 50);
    cfg->append("max_abs_bps", 5.0);
    cfg->append("min_confidence", 0.6);
    cfg->append("min_signal_bps", 1.0);
    cfg->append("noise_floor_bps", 1.0);
    cfg->append("stale_sec", 10.0);
    cfg->append("horizon_sec", 30.0);
    ASSERT_TRUE(pred->init(cfg));

    // warmup: below min_samples -> not ready, zero forecast
    double t = 100.0;
    for (int i = 0; i < 40; i++, t += 1.0)
        pred->onUnderlyingTick(t, 40000.0);
    {
        const auto fc = pred->forecast(t);
        ASSERT_TRUE(!fc.ready);
        ASSERT_NEAR(fc.expected_move_bps, 0.0, 1e-12);
        ASSERT_NEAR(fc.horizon_sec, 30.0, 1e-12);
    }

    // uptrend: fast EMA above slow EMA -> positive bounded bps
    for (int i = 0; i < 120; i++, t += 1.0)
        pred->onUnderlyingTick(t, 40000.0 + 8.0 * i);   // +2bps per second
    {
        const auto fc = pred->forecast(t);
        ASSERT_TRUE(fc.ready);
        ASSERT_TRUE(fc.expected_move_bps > 0.5);
        ASSERT_TRUE(fc.expected_move_bps <= 5.0 + 1e-9);   // bounded
        ASSERT_TRUE(fc.confidence >= 0.6);
    }

    // downtrend: sign flips, still bounded
    for (int i = 0; i < 200; i++, t += 1.0)
        pred->onUnderlyingTick(t, 42960.0 - 12.0 * i);
    {
        const auto fc = pred->forecast(t);
        ASSERT_TRUE(fc.ready);
        ASSERT_TRUE(fc.expected_move_bps < -0.5);
        ASSERT_TRUE(fc.expected_move_bps >= -5.0 - 1e-9);
    }

    // staleness: no updates for > stale_sec -> not ready -> 0
    const auto staleFc = pred->forecast(t + 60.0);
    ASSERT_TRUE(!staleFc.ready);
    ASSERT_NEAR(staleFc.expected_move_bps, 0.0, 1e-12);

    // choppy noise around a flat level -> drift ~ 0 -> magnitude gate -> 0
    auto pred2 = createDirectionPredictor("ema_slope");
    ASSERT_TRUE(pred2->init(cfg));
    double t2 = 100.0;
    // deterministic zig-zag: zero net drift
    for (int i = 0; i < 400; i++, t2 += 1.0)
        pred2->onUnderlyingTick(t2, 40000.0 + ((i % 2) ? 4.0 : -4.0));
    {
        const auto fc = pred2->forecast(t2);
        ASSERT_TRUE(fc.ready);
        ASSERT_NEAR(fc.expected_move_bps, 0.0, 1e-9);   // gated to zero
    }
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

// ---------------------------------------------------------------------------
// 2026-12-12 signal audit: output scope + batch cache + health gate
// ---------------------------------------------------------------------------
class CountingSignal : public IAlphaSignal {
public:
    explicit CountingSignal(SignalScope scope, std::string name = "Counting")
        : m_scope(scope), m_name(std::move(name)) {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant*) override { return true; }
    double getWeight() const override { return m_weight; }
    void setWeight(double w) override { m_weight = w; }
    SignalScope outputScope() const override { return m_scope; }
    double getVegaAdjust(const OptionData* od, const SignalContext&) const override {
        ++m_vCalls;
        if (!od) ++m_nullCalls;      // the production Global path passes nullptr
        return m_v;
    }
    double getDeltaAdjust(const OptionData*, const SignalContext&) const override {
        ++m_dCalls; return m_d;
    }
    SignalScope m_scope;
    std::string m_name;
    double m_weight = 1.0;
    double m_v = 0.0;
    double m_d = 0.0;
    mutable int m_vCalls = 0;
    mutable int m_dCalls = 0;
    mutable int m_nullCalls = 0;
};

void test_builtin_signal_scopes()
{
    std::cout << "=== test_builtin_signal_scopes ===" << std::endl;
    ASSERT_TRUE(VegaFlowSignal().outputScope() == SignalScope::Global);
    ASSERT_TRUE(DeltaFlowSignal().outputScope() == SignalScope::Global);
    ASSERT_TRUE(AtmSigSignal().outputScope() == SignalScope::Global);
    ASSERT_TRUE(RollEmaSignal().outputScope() == SignalScope::Global);
    ASSERT_TRUE(ForwardSpreadSignal().outputScope() == SignalScope::PerExpiry);
    ASSERT_TRUE(FrontFutSkewSignal().outputScope() == SignalScope::PerExpiry);
    ASSERT_TRUE(FrontAtmvFlowSignal().outputScope() == SignalScope::PerExpiry);
    // Safe default for unclassified external signals: per contract.
    ASSERT_TRUE(TestSignal().outputScope() == SignalScope::PerOption);
}

void test_batch_signal_cache()
{
    std::cout << "=== test_batch_signal_cache ===" << std::endl;
    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    OptionGrid::TickDataRef opt;
    opt.price = 100; opt.bid = 99; opt.ask = 101;
    // 2 expiries x 2 strikes = 8 option contracts.
    grid->onTick("SHFE.cu2607.C.100000", opt);
    grid->onTick("SHFE.cu2607.P.100000", opt);
    grid->onTick("SHFE.cu2607.C.101000", opt);
    grid->onTick("SHFE.cu2607.P.101000", opt);
    grid->onTick("SHFE.cu2608.C.100000", opt);
    grid->onTick("SHFE.cu2608.P.100000", opt);
    grid->onTick("SHFE.cu2608.C.101000", opt);
    grid->onTick("SHFE.cu2608.P.101000", opt);
    OptionGrid::TickDataRef fut;
    fut.price = 71000; fut.bid = 70990; fut.ask = 71010;
    grid->onTick("SHFE.cu.2607", fut);

    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    cfg.slow_compute_interval = 1.0;
    CompositeOptionPricer pricer(cfg, grid.get(), nullptr);
    // N2-A: the load-time scope canary probes each non-PerOption signal with
    // two real contracts, which would add calls to the exact counts below.
    pricer.setScopeCanaryEnabled(false);

    auto g = std::make_shared<CountingSignal>(SignalScope::Global, "G");
    g->m_weight = 2.0; g->m_v = 0.01; g->m_d = 0.5;
    auto e = std::make_shared<CountingSignal>(SignalScope::PerExpiry, "E");
    e->m_weight = 1.0; e->m_v = 0.02; e->m_d = -0.25;
    pricer.setAlphaSignals({g, e});

    // Batch 1 (SLOW): Global evaluated ONCE, PerExpiry ONCE per expiry (2).
    pricer.setTime(1000.0);
    grid->computeValues(&pricer);
    ASSERT_TRUE(g->m_vCalls == 1 && g->m_dCalls == 1);
    ASSERT_TRUE(e->m_vCalls == 2 && e->m_dCalls == 2);

    // Batch 2 (SLOW, +2s): each batch refreshes once, still independent of
    // contract count (8 contracts never multiply the calls).
    pricer.setTime(1002.0);
    grid->computeValues(&pricer);
    ASSERT_TRUE(g->m_vCalls == 2 && g->m_dCalls == 2);
    ASSERT_TRUE(e->m_vCalls == 4 && e->m_dCalls == 4);

    // Numerical equivalence on a priced contract:
    // vega_total = 2*0.01 + 1*0.02 = 0.04; delta_total = 2*0.5 + 1*(-0.25) = 0.75.
    auto od = grid->get("SHFE.cu2607.C.100000");
    ASSERT_TRUE(od != nullptr);
    pricer.computeAlphaOnly(od.get());
    const double expAlpha = od->values(0).greeks().vega() * 0.04
                          + od->values(0).greeks().delta() * 0.75;
    ASSERT_NEAR(od->values(0).alpha().total, expAlpha, 1e-9);
}

void test_signal_health_gate()
{
    std::cout << "=== test_signal_health_gate ===" << std::endl;
    auto od = makeOption(0.5, 10.0);
    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    CompositeOptionPricer pricer(cfg, nullptr, nullptr);

    auto bad = std::make_shared<CountingSignal>(SignalScope::Global, "BadGlobal");
    bad->m_v = std::nan("");
    pricer.setAlphaSignals({bad});

    // Two isolated non-finite evaluations do not trip the breaker yet.
    pricer.computeAlphaOnly(od.get());
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(bad->isOK());
    ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);

    // Third consecutive non-finite evaluation latches Fault and excludes it.
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(!bad->isOK());
    ASSERT_TRUE(bad->health() == SignalHealth::Fault);
    ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);
    const int callsAtFault = bad->m_vCalls;
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(bad->m_vCalls == callsAtFault + 1);   // half-open probe ran
    ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);   // NaN still blocked

    // Recovery: a valid evaluation clears Fault and restores contribution.
    bad->m_v = 0.01;
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(bad->isOK());
    ASSERT_NEAR(od->values(0).alpha().total, 10.0 * 0.01, 1e-12);

    // Stale (not Fault): an EMA flow signal with no fresh prints is marked
    // Stale for observability while remaining eligible (output gated to 0).
    auto flow = std::make_shared<VegaFlowSignal>();
    auto* p = flowParams(0.001, 2, 0.0);
    p->append("stale_sec", 10.0);
    flow->init(p);
    pricer.setAlphaSignals({flow});
    pricer.setTime(100.0);
    pricer.computeAlphaOnly(od.get());
    flow->setSignalTime(100.0);
    flow->onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    flow->onTradeTick("TEST.OPT", 12.0, 3.0, od.get(), SignalContext{});

    pricer.setTime(105.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(flow->health() != SignalHealth::Stale);
    ASSERT_NEAR(od->values(0).alpha().total, 10.0 * 0.0025, 1e-12);

    pricer.setTime(111.0);   // 11s > stale_sec=10
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(flow->health() == SignalHealth::Stale);
    ASSERT_TRUE(flow->isOK());
    ASSERT_NEAR(od->values(0).alpha().total, 0.0, 1e-12);
}

// ---------------------------------------------------------------------------
// N3 (2026-12-12): event-time per-signal attribution counters
// ---------------------------------------------------------------------------
void test_alpha_signal_stats()
{
    std::cout << "=== test_alpha_signal_stats ===" << std::endl;
    auto od = makeOption(0.5, 10.0);   // delta 0.5, vega 10
    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    CompositeOptionPricer pricer(cfg, nullptr, nullptr);

    auto g = std::make_shared<CountingSignal>(SignalScope::Global, "G");
    g->m_weight = 1.0; g->m_v = 0.01; g->m_d = 0.5;
    pricer.setAlphaSignals({g});

    // Flushing disabled: counters only grow, so the arithmetic is checkable.
    // One evaluation: price contribution = vega*0.01 + delta*0.5 = 0.35.
    pricer.setAlphaStatsIntervalSec(0.0);
    pricer.setTime(1000.0);
    pricer.computeAlphaOnly(od.get());
    pricer.computeAlphaOnly(od.get());
    const auto& st = pricer.alphaSignalStats();
    ASSERT_TRUE(st.size() == 1);
    ASSERT_TRUE(st.count("G") == 1);
    const auto& s = st.at("G");
    ASSERT_TRUE(s.evals == 2 && s.nonzero == 2);
    ASSERT_NEAR(s.maxAbsV, 0.01, 1e-12);
    ASSERT_NEAR(s.maxAbsD, 0.5, 1e-12);
    ASSERT_NEAR(s.maxAbsPx, 10.0 * 0.01 + 0.5 * 0.5, 1e-12);
    ASSERT_NEAR(s.sumAbsPx, 2.0 * (10.0 * 0.01 + 0.5 * 0.5), 1e-12);

    // Flushing enabled: the first evaluation flushes immediately (the window
    // starts at -1e9), so an early sample is always emitted.
    pricer.setAlphaStatsIntervalSec(300.0);
    pricer.setTime(1100.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(pricer.alphaSignalStats().empty());

    // No flush before the interval elapses on the EVENT clock.
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(pricer.alphaSignalStats().at("G").evals == 1);

    // Interval elapsed -> flush emits + resets.
    pricer.setTime(1400.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(pricer.alphaSignalStats().empty());

    // A clock rollback also flushes (never silently drops a window).
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(pricer.alphaSignalStats().at("G").evals == 1);
    pricer.setTime(1200.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(pricer.alphaSignalStats().empty());
}


// ---------------------------------------------------------------------------
// N1 (2026-12-12, §8.2.2): a healthy signal must leave WarmingUp, and a
// signal that is genuinely still warming up must NOT be promoted.
// ---------------------------------------------------------------------------
void test_signal_warmup_promotion()
{
    std::cout << "=== test_signal_warmup_promotion ===" << std::endl;
    auto od = makeOption(0.5, 10.0);
    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    CompositeOptionPricer pricer(cfg, nullptr, nullptr);

    // No warmup phase at all -> promoted on the first valid evaluation.
    auto healthy = std::make_shared<CountingSignal>(SignalScope::Global, "Healthy");
    healthy->m_v = 0.01;
    pricer.setAlphaSignals({healthy});
    pricer.setTime(100.0);
    ASSERT_TRUE(healthy->health() == SignalHealth::WarmingUp);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(healthy->health() == SignalHealth::Ok);
    ASSERT_TRUE(healthy->isOK());

    // EMA signal below min_samples -> stays WarmingUp (warmup is NOT lost).
    auto flow = std::make_shared<VegaFlowSignal>();
    auto* fp = flowParams(0.001, 5, 0.0);
    ASSERT_TRUE(flow->init(fp));
    pricer.setAlphaSignals({flow});
    pricer.setTime(100.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(flow->health() == SignalHealth::WarmingUp);

    flow->setSignalTime(100.0);
    for (int i = 0; i < 5; i++)
        flow->onTradeTick("TEST.OPT", 12.0, 2.0, od.get(), SignalContext{});
    pricer.setTime(101.0);
    pricer.computeAlphaOnly(od.get());
    ASSERT_TRUE(flow->health() == SignalHealth::Ok);
}

// ---------------------------------------------------------------------------
// N3' (2026-12-12, §8.2.4): fault accounting is de-duplicated per batch, so a
// PerOption signal evaluated on many contracts cannot trip the breaker inside
// one batch — it needs 3 batches, exactly like a Global signal.
// ---------------------------------------------------------------------------
void test_fault_dedup_per_batch()
{
    std::cout << "=== test_fault_dedup_per_batch ===" << std::endl;
    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    OptionGrid::TickDataRef opt;
    opt.price = 100; opt.bid = 99; opt.ask = 101;
    grid->onTick("SHFE.cu2607.C.100000", opt);
    grid->onTick("SHFE.cu2607.P.100000", opt);
    grid->onTick("SHFE.cu2607.C.101000", opt);
    grid->onTick("SHFE.cu2607.P.101000", opt);
    grid->onTick("SHFE.cu2608.C.100000", opt);
    grid->onTick("SHFE.cu2608.P.100000", opt);
    grid->onTick("SHFE.cu2608.C.101000", opt);
    grid->onTick("SHFE.cu2608.P.101000", opt);
    OptionGrid::TickDataRef fut;
    fut.price = 71000; fut.bid = 70990; fut.ask = 71010;
    grid->onTick("SHFE.cu.2607", fut);

    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    cfg.slow_compute_interval = 1.0;
    CompositeOptionPricer pricer(cfg, grid.get(), nullptr);
    pricer.setScopeCanaryEnabled(false);

    // PerExpiry is evaluated once per expiry, i.e. TWICE in this batch —
    // the cheapest observable multi-evaluation-per-batch case (per-contract
    // alpha_adjustment needs priced contracts, which this fixture has not).
    auto bad = std::make_shared<CountingSignal>(SignalScope::PerExpiry, "BadPerExpiry");
    bad->m_v = std::nan("");
    pricer.setAlphaSignals({bad});

    pricer.setTime(1000.0);
    grid->computeValues(&pricer);
    ASSERT_TRUE(bad->m_vCalls == 2);            // two expiries evaluated
    // Two non-finite evaluations in ONE batch must count as ONE fault,
    // otherwise the breaker would trip inside a single batch.
    ASSERT_TRUE(bad->consecutiveFaults() == 1);
    ASSERT_TRUE(bad->isOK());

    pricer.setTime(1002.0);
    grid->computeValues(&pricer);
    ASSERT_TRUE(bad->consecutiveFaults() == 2);
    ASSERT_TRUE(bad->isOK());

    pricer.setTime(1004.0);
    grid->computeValues(&pricer);
    ASSERT_TRUE(bad->consecutiveFaults() == 3);
    ASSERT_TRUE(!bad->isOK());
    ASSERT_TRUE(bad->health() == SignalHealth::Fault);
}

// ---------------------------------------------------------------------------
// N2-A (2026-12-12, §8.2.3): differential scope canary.  A signal that
// DECLARES Global but reads `od` is demoted to PerOption before the
// production Global path can hand it a nullptr.
// ---------------------------------------------------------------------------
class ContractReadingSignal : public IAlphaSignal {
public:
    explicit ContractReadingSignal(std::string name) : m_name(std::move(name)) {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant*) override { return true; }
    double getWeight() const override { return 1.0; }
    void setWeight(double) override {}
    SignalScope outputScope() const override { return SignalScope::Global; }
    double getVegaAdjust(const OptionData* od, const SignalContext&) const override {
        ++m_vCalls;
        if (!od) { ++m_nullCalls; return -1.0; }     // production Global path
        return od->getCode().find("101000") != std::string::npos ? 0.02 : 0.01;
    }
    double getDeltaAdjust(const OptionData*, const SignalContext&) const override {
        return 0.0;
    }
    std::string m_name;
    mutable int m_vCalls = 0;
    mutable int m_nullCalls = 0;
};

void test_scope_canary_demotes_violator()
{
    std::cout << "=== test_scope_canary_demotes_violator ===" << std::endl;
    auto grid = std::make_shared<OptionGrid>("cu", "SHFE.cu.2607", nullptr, nullptr);
    OptionGrid::TickDataRef opt;
    opt.price = 100; opt.bid = 99; opt.ask = 101;
    grid->onTick("SHFE.cu2607.C.100000", opt);
    grid->onTick("SHFE.cu2607.P.100000", opt);
    grid->onTick("SHFE.cu2607.C.101000", opt);
    grid->onTick("SHFE.cu2607.P.101000", opt);
    OptionGrid::TickDataRef fut;
    fut.price = 71000; fut.bid = 70990; fut.ask = 71010;
    grid->onTick("SHFE.cu.2607", fut);

    CompositeOptionPricerConfig cfg;
    cfg.alpha_mode = static_cast<int>(AlphaMode::Signals);
    cfg.slow_compute_interval = 1.0;
    CompositeOptionPricer pricer(cfg, grid.get(), nullptr);   // canary ENABLED

    auto violator = std::make_shared<ContractReadingSignal>("Violator");
    auto compliant = std::make_shared<CountingSignal>(SignalScope::Global, "Compliant");
    compliant->m_v = 0.01;
    pricer.setAlphaSignals({violator, compliant});

    pricer.setTime(1000.0);
    grid->computeValues(&pricer);

    // The canary probed the violator with REAL contracts ...
    ASSERT_TRUE(violator->m_vCalls >= 2);
    // ... and demoted it, so the production Global path never handed it the
    // nullptr it would have dereferenced.
    ASSERT_TRUE(violator->m_nullCalls == 0);
    // The compliant Global signal keeps the batch cache: the production
    // Global path evaluates it exactly ONCE per batch — and that evaluation
    // is the nullptr one.  (Its total call count is higher because the
    // canary itself probes it with real contracts.)
    ASSERT_TRUE(compliant->m_nullCalls == 1);
    ASSERT_TRUE(compliant->m_vCalls > compliant->m_nullCalls);   // canary used real contracts
}

// ---------------------------------------------------------------------------
// N4 (2026-12-12, §8.2.5): risk-signal widen factor validation.
// NaN used to be swallowed by std::max (protection silently gone); +inf used
// to reach our_cost and trip QuoteInputGuard (quote cleared + contract off).
// ---------------------------------------------------------------------------
class FakeRiskSignal : public IRiskSignal {
public:
    FakeRiskSignal(std::string name, double f, RiskAction a)
        : m_name(std::move(name)), m_f(f), m_action(a) {}
    const std::string& getName() const override { return m_name; }
    bool init(wtp::WTSVariant*) override { return true; }
    RiskAction getAction() const override { return m_action; }
    double getWidenFactor() const override { return m_f; }
    double getWidenFactorByCode(const std::string&) const override { return m_f; }
    std::string m_name;
    double m_f;
    RiskAction m_action;
};

void test_risk_widen_sanitization()
{
    std::cout << "=== test_risk_widen_sanitization ===" << std::endl;
    CompositeOptionPricerConfig cfg;
    CompositeOptionPricer pricer(cfg, nullptr, nullptr);

    // NaN -> conservative widen at the cap (never fail open).
    auto nanSig = std::make_shared<FakeRiskSignal>("NaNRisk", std::nan(""), RiskAction::Widen);
    pricer.setRiskSignals({nanSig});
    ASSERT_NEAR(pricer.getRiskWidenFactorByCode("X"), 5.0, 1e-12);

    // +inf -> clamped to the cap (no more QuoteInputGuard quote-clearing).
    auto infSig = std::make_shared<FakeRiskSignal>("InfRisk",
        std::numeric_limits<double>::infinity(), RiskAction::Widen);
    pricer.setRiskSignals({infSig});
    ASSERT_NEAR(pricer.getRiskWidenFactorByCode("X"), 5.0, 1e-12);

    // Finite but unbounded -> clamped.
    auto hugeSig = std::make_shared<FakeRiskSignal>("HugeRisk", 100.0, RiskAction::Widen);
    pricer.setRiskSignals({hugeSig});
    ASSERT_NEAR(pricer.getRiskWidenFactorByCode("X"), 5.0, 1e-12);

    // A widen factor can never NARROW the spread.
    auto narrowSig = std::make_shared<FakeRiskSignal>("NarrowRisk", 0.5, RiskAction::Widen);
    pricer.setRiskSignals({narrowSig});
    ASSERT_NEAR(pricer.getRiskWidenFactorByCode("X"), 1.0, 1e-12);

    // A legal factor passes through AND the signal gets real health (N1).
    auto okSig = std::make_shared<FakeRiskSignal>("OkRisk", 2.0, RiskAction::Widen);
    pricer.setRiskSignals({okSig});
    ASSERT_NEAR(pricer.getRiskWidenFactorByCode("X"), 2.0, 1e-12);
    ASSERT_TRUE(okSig->health() == SignalHealth::Ok);

    // The cap is configurable.
    CompositeOptionPricerConfig cfg2;
    cfg2.risk_widen_max = 3.0;
    CompositeOptionPricer pricer2(cfg2, nullptr, nullptr);
    pricer2.setRiskSignals({std::make_shared<FakeRiskSignal>("Big", 9.0, RiskAction::Widen)});
    ASSERT_NEAR(pricer2.getRiskWidenFactorByCode("X"), 3.0, 1e-12);
}
} // namespace

int main()
{
    test_alpha_mode_parsing();
    test_ema_warmup_accessors();
    test_flow_staleness_gate();
    test_vegaflow_bounded_and_dimensionless();
    test_flow_per_time_norm();
    test_deltaflow_bounded_df();
    test_atmsig_clamp();
    test_grid_forecast_slot_expiry();
    test_direction_predictor_ema_slope();
    test_pricer_alpha_mode_isolation();
    test_builtin_signal_scopes();
    test_batch_signal_cache();
    test_signal_health_gate();
    test_alpha_signal_stats();
    test_signal_warmup_promotion();
    test_fault_dedup_per_batch();
    test_scope_canary_demotes_violator();
    test_risk_widen_sanitization();
    std::cout << "ALL alpha-architecture tests PASSED" << std::endl;
    return 0;
}
