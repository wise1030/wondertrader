// 2026-12-01 regressions for the 11-30 live-pressure-test fixes
// (analysis/live-pressure-test-review-20261130.md):
//   ④ send-time cancel counting + sweep accounted
//   ④c resetGuards keeps per-DAY counters (resetCounters clears them)
//   ③ presumed-dead sweep bookkeeping (attribution kept, live-size excluded,
//     fill re-activates, TTL purges)
//   ⑩ permanent reject exhausts the retry budget
//   ⑧ hedge in-flight latch expiry
#include "../OptionQuoteManager.h"
#include "../OptionHedgeCoordinator.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "========================================" << std::endl;
    std::cout << "WtOptionCore live-pressure-test fix tests" << std::endl;
    std::cout << "========================================" << std::endl;

    // ---------------------------------------------------------------
    // ④: send-time counting; sweep counted even though it bypasses canCancel
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.max_cancels_allowed = 4;
        cfg.cancel_buffer = 0;
        cfg.cancel_ack_timeout_ms = 5000;
        cfg.cancel_max_retries = 3;
        cfg.presumed_dead_ttl_sec = 5.0;
        OptionQuoteManager oqm("T1", cfg);

        double now = 0;
        oqm.setGetTimeFn([&]() { return now; });
        oqm.setCancelOrderFn([](uint32_t) { return true; });
        oqm.setCancelAllFn([]() -> uint32_t { return 3; });

        oqm.trackOrder(true, 100.0, 1, 1);
        oqm.trackOrder(true, 101.0, 1, 2);
        oqm.trackOrder(false, 110.0, 1, 3);

        ASSERT_EQ(oqm.cancelSide(true), 2);
        ASSERT_EQ(oqm.getNumCancel(), 2);   // counted on SEND, not confirm

        oqm.sendCancelAll();                // marks 3 presumed-dead, sends 3
        ASSERT_EQ(oqm.getNumCancel(), 5);   // 2 + 3 — sweep counted
        ASSERT_TRUE(!oqm.canCancel());      // 5 >= trueMax 4
        ASSERT_EQ(oqm.presumedDeadCount(), 3);
    }

    // ---------------------------------------------------------------
    // ④c: resetGuards keeps day counters; resetCounters clears them
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.max_cancels_allowed = 3;
        cfg.presumed_dead_ttl_sec = 5.0;
        OptionQuoteManager oqm("T2", cfg);

        double now = 0;
        oqm.setGetTimeFn([&]() { return now; });
        oqm.setCancelOrderFn([](uint32_t) { return true; });
        oqm.setCancelAllFn([]() -> uint32_t { return 0; });

        oqm.trackOrder(false, 120.0, 1, 20);
        oqm.trackOrder(false, 121.0, 1, 21);
        oqm.trackOrder(false, 122.0, 1, 22);
        ASSERT_EQ(oqm.cancelSide(false), 3);
        ASSERT_TRUE(!oqm.canCancel());

        oqm.resetGuards();
        ASSERT_EQ(oqm.getNumCancel(), 3);   // day mirror survives reconnect
        ASSERT_TRUE(!oqm.canCancel());

        oqm.resetCounters();
        ASSERT_EQ(oqm.getNumCancel(), 0);   // session begin still clears
        ASSERT_TRUE(oqm.canCancel());
    }

    // ---------------------------------------------------------------
    // ③ presumed-dead: excluded from live size, fill re-activates, TTL purges
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.presumed_dead_ttl_sec = 5.0;
        OptionQuoteManager oqm("T3", cfg);

        double now = 0;
        oqm.setGetTimeFn([&]() { return now; });
        oqm.setCancelOrderFn([](uint32_t) { return true; });
        oqm.setCancelAllFn([]() -> uint32_t { return 1; });

        oqm.trackOrder(true, 100.0, 2, 10);
        oqm.sendCancelAll();
        ASSERT_EQ(oqm.presumedDeadCount(), 1);
        ASSERT_EQ(oqm.getMissingPriceLevelSize(100.0, 1, true), 1);   // ghost not live

        oqm.onFill(10, true, 100.0, 1);     // late fill on the swept order
        ASSERT_EQ(oqm.presumedDeadCount(), 0);
        ASSERT_EQ(oqm.getMissingPriceLevelSize(100.0, 1, true), 0);   // 1 lot still live

        // TTL purge only touches presumed-dead entries: sweep both, then the
        // watchdog must remove them so cancelSide finds nothing live.
        oqm.trackOrder(true, 102.0, 1, 12);
        oqm.sendCancelAll();                // re-sweep: 10 (reactivated) + 12
        ASSERT_EQ(oqm.presumedDeadCount(), 2);
        ASSERT_EQ(oqm.getNumCancel(), 2);   // sweep1(1) + sweep2(1), send-time
        now = 6.0;                          // sweep stamped at t=0, ttl 5s
        oqm.scanCancelTimeouts(now);
        ASSERT_EQ(oqm.presumedDeadCount(), 0);
        ASSERT_EQ(oqm.cancelSide(true), 0); // purged — nothing live to cancel
    }

    // ---------------------------------------------------------------
    // ⑩: permanent reject exhausts the retry budget; transient stays pending
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.presumed_dead_ttl_sec = 5.0;
        OptionQuoteManager oqm("T4", cfg);

        double now = 0;
        oqm.setGetTimeFn([&]() { return now; });
        oqm.trackOrder(false, 130.0, 1, 30);

        ASSERT_TRUE(oqm.onOrderRejected(30));
        ASSERT_TRUE(oqm.isRetryPending());

        oqm.notePermanentReject();
        ASSERT_TRUE(!oqm.isRetryPending());
        ASSERT_EQ(oqm.getRetryDelayRemaining(), 0.0);
    }

    // ---------------------------------------------------------------
    // ⑧: hedge in-flight latch expiry releases a leg with a lost terminal
    // ---------------------------------------------------------------
    {
        DeltaHedgeExecutor::Config cfg;
        cfg.thresholdDelta = 10.0;
        cfg.maxOrderSize = 5;
        cfg.cooldownSec = 3.0;

        int sent = 0;
        uint32_t next_id = 100;
        OptionHedgeCoordinator hc;
        hc.configure(cfg, 300.0, "IF",
            [&](const std::string&, bool, double, uint32_t) {
                ++sent; return std::vector<uint32_t>{next_id++};
            },
            [](const std::string&) { return 4000.0; });
        hc.setInflightTimeout(5.0);

        ASSERT_TRUE(hc.check(100.0, 150.0));
        ASSERT_EQ(sent, 1);

        // t=101: in-flight age 1s < 5s — still latched.
        ASSERT_TRUE(!hc.check(101.0, 150.0));
        ASSERT_EQ(sent, 1);

        // t=106: age 6s > 5s — latch expired, leg fires again.
        ASSERT_TRUE(hc.check(106.0, 150.0));
        ASSERT_EQ(sent, 2);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
