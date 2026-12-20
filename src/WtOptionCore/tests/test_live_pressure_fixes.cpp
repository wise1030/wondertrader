// 2026-12-01 regressions for the 11-30 live-pressure-test fixes
// (analysis/live-pressure-test-review-20261130.md):
//   ④ send-time cancel counting + sweep accounted
//   ④c resetGuards keeps per-DAY counters (resetCounters clears them)
//   ③ presumed-dead sweep bookkeeping (attribution kept, live-size excluded,
//     fill re-activates, TTL purges)
//   ⑩ permanent reject exhausts the retry budget
//   ⑧ hedge in-flight latch expiry
//   L2 TTL cancel gated by canCancel (12-01: C/P .92000 hit 609/590 vs the
//     470 gate via the ungated TTL loop)
//   L3 PnlLimit per-batch latch (idempotent onBatchEnd callable outside the
//     pricer compute pass)
#include "quote/OptionQuoteManager.h"
#include "trading/OptionHedgeCoordinator.h"
#include "Signals/RiskSignals.h"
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
        oqm.setCancelAllFn([]() {
            CancelSweepResult r;
            r.sentLocalIds = {1, 2, 3};
            r.requestCount = 3;
            return r;
        });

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
        oqm.setCancelAllFn([]() { return CancelSweepResult{}; });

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
        oqm.setCancelAllFn([]() {
            CancelSweepResult r;
            r.sentLocalIds = {10, 12};   // re-sweep returns both live legs
            r.requestCount = 2;
            return r;
        });

        oqm.trackOrder(true, 100.0, 2, 10);
        oqm.sendCancelAll();
        ASSERT_EQ(oqm.presumedDeadCount(), 1);
        ASSERT_EQ(oqm.getMissingPriceLevelSize(100.0, 1, true), 1);   // ghost not live

        oqm.onFill(10, true, 100.0, 1);     // late fill on the swept order
        ASSERT_EQ(oqm.presumedDeadCount(), 0);
        ASSERT_EQ(oqm.getMissingPriceLevelSize(100.0, 1, true), 0);   // 1 lot still live

        // 2026-12-04 multilayer fix: TTL does NOT purge a presumed-dead order
        // into quote-eligible state.  It remains unknown-live, keeps
        // activeSideCount blocking, and only a terminal can retire it.
        oqm.trackOrder(true, 102.0, 1, 12);
        oqm.sendCancelAll();                // re-sweep: 10 (reactivated) + 12
        ASSERT_EQ(oqm.presumedDeadCount(), 2);
        ASSERT_EQ(oqm.getNumCancel(), 4);   // sweep1 request=2 + sweep2 request=2
        now = 6.0;                          // sweep stamped at t=0, ttl 5s
        oqm.scanCancelTimeouts(now);
        ASSERT_EQ(oqm.presumedDeadCount(), 2);        // unknown-live, not purged
        ASSERT_EQ(oqm.activeSideCount(true), 2);      // max_side_orders must block
        ASSERT_EQ(oqm.cancelSide(true), 0); // normal path excludes presumed-dead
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

    // ---------------------------------------------------------------
    // L2: TTL cancel gated by canCancel — the 12-01 hole where ATM strikes
    // cycled "send → TTL-cancel" straight through the daily gate (C/P
    // .92000 → 609/590 vs the 470 hard gate).
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.time_in_force_ms = 1000;      // 1s TTL
        cfg.max_cancels_allowed = 1;      // trueMax = 1
        cfg.cancel_buffer = 0;
        OptionQuoteManager oqm("T5", cfg);
        oqm.setActive(true);

        double now = 0;
        oqm.setGetTimeFn([&]() { return now; });
        uint32_t cancelsSent = 0;
        oqm.setCancelOrderFn([&](uint32_t) { ++cancelsSent; return true; });

        oqm.trackOrder(true, 100.0, 1, 1);   // issueTime stamped at t=0
        ASSERT_EQ(oqm.cancelSide(true), 1);  // burn the budget on the requote path
        ASSERT_EQ(oqm.getNumCancel(), 1);
        ASSERT_TRUE(!oqm.canCancel());

        oqm.trackOrder(true, 101.0, 1, 2);   // fresh order, will age past TTL
        now = 2.0;                           // 2s > 1s TTL
        MultiMarket desired;                 // empty: TTL pass, then gated diff
        oqm.updateOrders(desired, false);
        ASSERT_EQ(cancelsSent, 1);           // TTL send blocked by the gate
        ASSERT_EQ(oqm.getNumCancel(), 1);    // and NOT counted

        oqm.resetCounters();                 // session begin frees the gate
        ASSERT_TRUE(oqm.canCancel());
        oqm.updateOrders(desired, false);
        ASSERT_EQ(cancelsSent, 2);           // TTL cancel now flows again
    }

    // ---------------------------------------------------------------
    // L3: PnlLimit latch is idempotent and callable outside the pricer
    // compute pass — the strategy now evaluates it every gated batch.
    // ---------------------------------------------------------------
    {
        PnlLimitSignal sig;
        ASSERT_TRUE(sig.init(nullptr));      // defaults: max_daily_loss=100000
        sig.setPortfolioPnl(-50000.0);
        sig.onBatchEnd();
        ASSERT_TRUE(sig.getAction() != RiskAction::Panic);

        sig.setPortfolioPnl(-150000.0);
        sig.onBatchEnd();
        sig.onBatchEnd();                    // idempotent re-evaluation
        ASSERT_TRUE(sig.getAction() == RiskAction::Panic);

        sig.reset();                         // B20: latch cleared per session
        ASSERT_TRUE(sig.getAction() == RiskAction::None);
    }

    // ---------------------------------------------------------------
    // 2026-12-16: intentional OQM cancel (repricing / purge) must NOT arm
    // the reject-retry latch; unexpected zero-fill cancel still does.
    // ---------------------------------------------------------------
    {
        OptionQuoteManager::Config cfg;
        cfg.quote_style = OptionQuoteManager::Config::QS_PAIRED;
        OptionQuoteManager oqm("T6", cfg);
        oqm.setActive(true);
        double now = 100.0;
        oqm.setGetTimeFn([&]() { return now; });
        uint32_t nextPair = 11;
        oqm.setSendQuoteFn([&](double, uint32_t, double, double) {
            uint32_t b = nextPair; nextPair += 2;
            return std::make_pair(b, b + 1);
        });
        oqm.setCancelOrderFn([](uint32_t) { return true; });
        oqm.setCancelAllFn([&]() {
            CancelSweepResult r;
            // One quoteAction covers both current legs.
            r.sentLocalIds = {nextPair - 2, nextPair - 1};
            r.requestCount = 1;
            return r;
        });

        MultiMarket mm;
        mm.setBest(0, PriceSize(100.0, 1)); mm.setBest(1, PriceSize(101.0, 1));
        // Native quote mode sends ONE pair: tracked ids are 11 (bid), 12 (ask)
        oqm.updateOrders(mm, false);
        oqm.onOrderStatusChange(11, true, 1.0, 1.0, 100.0, false);
        oqm.onOrderStatusChange(12, false, 1.0, 1.0, 101.0, false);

        // Intentional cancel: OQM clears desired -> physical sweep -> terminal
        oqm.updateOrders(MultiMarket{}, false);
        oqm.onOrderStatusChange(11, true, 1.0, 1.0, 100.0, true);
        oqm.onOrderStatusChange(12, false, 1.0, 1.0, 101.0, true);
        ASSERT_TRUE(!oqm.isRetryPending());  // no churn latch on intentional cancel

        // Pair entrust reject waits for BOTH legs, then arms exactly one retry.
        MultiMarket mm2;
        mm2.setBest(0, PriceSize(102.0, 1)); mm2.setBest(1, PriceSize(103.0, 1));
        oqm.updateOrders(mm2, false);        // pair 2 ids = 13 (bid), 14 (ask)
        ASSERT_TRUE(oqm.onOrderRejected(13));
        ASSERT_TRUE(!oqm.isRetryPending());  // first leg must not trigger retry
        ASSERT_TRUE(oqm.onOrderRejected(14));
        ASSERT_TRUE(oqm.isRetryPending());
        ASSERT_EQ(oqm.getNumReject(), 1);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
