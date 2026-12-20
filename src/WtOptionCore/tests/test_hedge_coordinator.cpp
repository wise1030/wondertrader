// Phase 2: DeltaHedgeCoordinator in-flight/cooldown acceptance.
#include "trading/OptionHedgeCoordinator.h"
#include "trading/IHedgeExecuteUnit.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "========================================" << std::endl;
    std::cout << "WtOptionCore Hedge Coordinator Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    DeltaHedgeExecutor::Config cfg;
    cfg.thresholdDelta = 10.0;
    cfg.maxOrderSize = 5;
    cfg.cooldownSec = 3.0;

    int sent = 0;
    uint32_t next_id = 100;
    uint32_t last_qty = 0;
    OptionHedgeCoordinator hc;
    hc.configure(cfg, 300.0, "IF",
        [&](const std::string&, bool, double, uint32_t qty) {
            ++sent; last_qty = qty; return std::vector<uint32_t>{next_id++};
        },
        [](const std::string&) { return 4000.0; });

    // 150 delta / 300 per lot = 1 lot (not 150).
    ASSERT_TRUE(hc.check(100.0, 150.0));
    ASSERT_EQ(sent, 1);
    ASSERT_EQ(last_qty, 1u);

    // In-flight: no second batch.
    ASSERT_TRUE(!hc.check(101.0, 150.0));
    ASSERT_EQ(sent, 1);

    // Terminal releases the latch, but cooldown still blocks.
    hc.onTerminal(100);
    ASSERT_TRUE(!hc.check(101.5, 150.0));
    ASSERT_EQ(sent, 1);

    // Cooldown elapsed -> next batch allowed.
    ASSERT_TRUE(hc.check(104.0, 150.0));
    ASSERT_EQ(sent, 2);

    // Below threshold: no fire.
    hc.onTerminal(101);
    ASSERT_TRUE(!hc.check(200.0, 5.0));

    // ---------------------------------------------------------------
    // L1 (live-pressure-test-review 12-01): fire price aligned to the
    // instrument tick, away from the mid in the order direction. SHFE
    // rejected the raw mid (92435 vs tick 10) and the bail-out disposal
    // stalled 6s+ until the mid drifted onto a tick.
    // ---------------------------------------------------------------
    {
        DeltaHedgeExecutor::Config cfg2;
        cfg2.thresholdDelta = 10.0;
        cfg2.maxOrderSize = 5;
        cfg2.cooldownSec = 0.0;

        double mid = 92435.0;                 // half tick (tick = 10)
        double sentPx = 0.0;
        bool sentBuy = false;
        uint32_t nid = 500;
        OptionHedgeCoordinator hc2;
        hc2.configure(cfg2, 300.0, "cu",
            [&](const std::string&, bool isBuy, double px, uint32_t) {
                sentBuy = isBuy; sentPx = px;
                return std::vector<uint32_t>{nid++};
            },
            [&](const std::string&) { return mid; });
        hc2.setTickSizeFn([](const std::string&) { return 10.0; });

        // BUY: negative excess fires; half-tick mid rounds UP.
        ASSERT_TRUE(hc2.check(0.0, -150.0));
        ASSERT_TRUE(sentBuy);
        ASSERT_EQ(sentPx, 92440.0);

        // SELL: positive excess; half-tick mid rounds DOWN.
        hc2.onTerminal(nid - 1);
        ASSERT_TRUE(hc2.check(1.0, 150.0));
        ASSERT_TRUE(!sentBuy);
        ASSERT_EQ(sentPx, 92430.0);
        hc2.onTerminal(nid - 1);

        // An already-aligned mid must not move.
        mid = 92440.0;
        ASSERT_TRUE(hc2.check(2.0, -150.0));
        ASSERT_EQ(sentPx, 92440.0);
        hc2.onTerminal(nid - 1);
    }

    // §1.2: TWAP execute unit — fires a FRACTION of the excess per call
    // (time-sliced), vs delta_threshold's full-excess single shot.
    {
        int sent2 = 0;
        uint32_t lastQty2 = 0;
        OptionHedgeCoordinator hc3;
        hc3.configure(cfg, 300.0, "IF",
            [&](const std::string&, bool, double, uint32_t qty) {
                ++sent2; lastQty2 = qty; return std::vector<uint32_t>{900 + sent2};
            },
            [](const std::string&) { return 4000.0; });
        auto twap = std::make_shared<TwapHedgeExecuteUnit>(0.5);
        hc3.setExecuteUnit(twap);
        // excess 1500 delta = 5 lots full; TWAP slice 0.5 -> 750 delta -> ceil(2.5)=3 lots.
        ASSERT_TRUE(hc3.check(100.0, 1500.0));
        ASSERT_EQ(sent2, 1);
        ASSERT_EQ(lastQty2, 3u);   // delta_threshold would fire 5 (capped)
        // Factory: "twap" resolves to a TwapHedgeExecuteUnit.
        auto u = createHedgeExecuteUnit("twap");
        ASSERT_TRUE(u && u->getName() == "twap");
        auto d = createHedgeExecuteUnit("delta_threshold");
        ASSERT_TRUE(d && d->getName() == "delta_threshold");
        ASSERT_TRUE(createHedgeExecuteUnit("nope") == nullptr);
    }

    // §1.2 follow-up: MinImpactHedgeExecuteUnit — spread-adaptive slicing.
    {
        DeltaHedgeExecutor::Config cfg2;
        cfg2.thresholdDelta = 300; cfg2.deltaPerLot = 300.0;
        cfg2.maxOrderSize = 100; cfg2.cooldownSec = 0;
        MinImpactHedgeExecuteUnit mi(5.0, 15.0, 0.5);

        // Tight spread (2bps < wide 5): base decision unchanged (1500 delta = 5 lots).
        HedgeContext tight; tight.hedgeSpreadBps = 2.0;
        auto d1 = mi.decide(cfg2, 1500.0, 100.0, 0.0, &tight);
        ASSERT_TRUE(d1.fire);
        ASSERT_EQ(d1.qty, 5u);

        // Wide spread (8bps >= 5): qty halved (5 -> 2).
        HedgeContext wide; wide.hedgeSpreadBps = 8.0;
        auto d2 = mi.decide(cfg2, 1500.0, 100.0, 0.0, &wide);
        ASSERT_TRUE(d2.fire);
        ASSERT_EQ(d2.qty, 2u);

        // Extreme spread (20bps >= 15): no fire.
        HedgeContext extreme; extreme.hedgeSpreadBps = 20.0;
        auto d3 = mi.decide(cfg2, 1500.0, 100.0, 0.0, &extreme);
        ASSERT_TRUE(!d3.fire);

        // Unknown spread (nullptr ctx / negative): degrades to base.
        auto d4 = mi.decide(cfg2, 1500.0, 100.0, 0.0, nullptr);
        ASSERT_TRUE(d4.fire);
        ASSERT_EQ(d4.qty, 5u);
        HedgeContext unk;   // fields default -1
        auto d5 = mi.decide(cfg2, 1500.0, 100.0, 0.0, &unk);
        ASSERT_TRUE(d5.fire);
        ASSERT_EQ(d5.qty, 5u);

        // Factory resolution.
        auto u = createHedgeExecuteUnit("min_impact");
        ASSERT_TRUE(u && u->getName() == "min_impact");
    }

    // §1.2 follow-up: ExpiryFlattenHedgeExecuteUnit — in-window full excess.
    {
        DeltaHedgeExecutor::Config cfg3;
        cfg3.thresholdDelta = 300; cfg3.deltaPerLot = 300.0;
        cfg3.maxOrderSize = 100; cfg3.cooldownSec = 0;
        ExpiryFlattenHedgeExecuteUnit ef(300.0);

        // Outside the window (1h > 300s): base decision — 150 delta < 300 threshold -> no fire.
        HedgeContext far; far.secondsToExpiry = 3600.0;
        auto d1 = ef.decide(cfg3, 150.0, 100.0, 0.0, &far);
        ASSERT_TRUE(!d1.fire);

        // Inside the window (120s <= 300s): threshold bypassed — 150 delta = 1 lot fires.
        HedgeContext near; near.secondsToExpiry = 120.0;
        auto d2 = ef.decide(cfg3, 150.0, 100.0, 0.0, &near);
        ASSERT_TRUE(d2.fire);
        ASSERT_EQ(d2.qty, 1u);
        ASSERT_TRUE(d2.isBuy == false);   // positive delta -> sell hedge

        // In-window full excess: 1500 delta = 5 lots in one shot.
        auto d3 = ef.decide(cfg3, 1500.0, 100.0, 0.0, &near);
        ASSERT_TRUE(d3.fire);
        ASSERT_EQ(d3.qty, 5u);

        // In-window but flat: no fire.
        auto d4 = ef.decide(cfg3, 0.0, 100.0, 0.0, &near);
        ASSERT_TRUE(!d4.fire);

        // Unknown expiry (nullptr): degrades to base.
        auto d5 = ef.decide(cfg3, 150.0, 100.0, 0.0, nullptr);
        ASSERT_TRUE(!d5.fire);

        // Factory resolution.
        auto u = createHedgeExecuteUnit("expiry_flatten");
        ASSERT_TRUE(u && u->getName() == "expiry_flatten");
    }

    // §1.2 follow-up: coordinator populates the HedgeContext from the
    // strategy-provided spread/expiry callbacks.
    {
        DeltaHedgeExecutor::Config cfg4;
        cfg4.thresholdDelta = 300; cfg4.deltaPerLot = 300.0;
        cfg4.maxOrderSize = 100; cfg4.cooldownSec = 0;
        OptionHedgeCoordinator hc4;
        int sent4 = 0;
        hc4.configure(cfg4, 300.0, "cu2607",
            [&](const std::string&, bool, double, uint32_t) {
                ++sent4; return std::vector<uint32_t>{700 + sent4};
            },
            [](const std::string&) { return 90000.0; });
        hc4.setExecuteUnit(std::make_shared<MinImpactHedgeExecuteUnit>(5.0, 15.0, 0.5));
        hc4.setSpreadFn([](const std::string&) { return 20.0; });   // extreme
        hc4.setExpiryFn([]() { return 3600.0; });
        // Spread 20bps >= max 15 -> coordinator passes the context -> no fire.
        ASSERT_TRUE(!hc4.check(100.0, 1500.0));
        ASSERT_EQ(sent4, 0);
        // Spread tightens -> fires.
        hc4.setSpreadFn([](const std::string&) { return 2.0; });
        ASSERT_TRUE(hc4.check(200.0, 1500.0));
        ASSERT_EQ(sent4, 1);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
