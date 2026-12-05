// Phase 2: DeltaHedgeCoordinator in-flight/cooldown acceptance.
#include "../OptionHedgeCoordinator.h"
#include "../IHedgeExecuteUnit.h"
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

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
