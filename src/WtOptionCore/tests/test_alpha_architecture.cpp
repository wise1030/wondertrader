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
#include "../Signals/DirectionPredictor.h"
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
    std::cout << "ALL alpha-architecture tests PASSED" << std::endl;
    return 0;
}
