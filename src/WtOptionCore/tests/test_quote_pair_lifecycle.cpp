// 2026-12-17: native quote pair lifecycle regression tests.
//
// Covers the hard pair invariants: complete two-leg submission, no fallback,
// cancel-before-requote, per-leg terminal + one pair reject retry, partial
// cancel-sweep success, explicit CloseOnly waiting, and new-attempt retries.

#include "quote/OptionQuoteManager.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using namespace wt_option;

static int g_failures = 0;
#define CHECK(expr) do { if (!(expr)) { \
    std::printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); ++g_failures; } \
    else { std::printf("  OK   %s\n", #expr); } } while (false)

namespace {

struct Harness {
    OptionQuoteManager om;
    double now = 100.0;
    int quoteCalls = 0;
    int closeCalls = 0;
    int cancelCalls = 0;
    int retryCalls = 0;
    uint32_t nextId = 1000;
    bool quoteResult = true;
    bool cancelResult = true;
    bool retryResult = true;
    CancelSweepResult sweep;
    std::vector<std::pair<double, uint32_t>> closes;

    explicit Harness(bool quoteMode = true) : om("SHFE.cu2701.C.94000", makeCfg(quoteMode)) {
        om.setGetTimeFn([this]() { return now; });
        om.setActive(true);
        om.setSendQuoteFn([this](double, uint32_t, double, uint32_t) {
            ++quoteCalls;
            if (!quoteResult) return std::make_pair(0u, 0u);
            const uint32_t bid = nextId++;
            const uint32_t ask = nextId++;
            return std::make_pair(bid, ask);
        });
        om.setSendCloseFn([this](bool isBuy, double px, uint32_t qty) {
            ++closeCalls;
            closes.emplace_back(px, qty);
            return nextId++;
        });
        om.setCancelOrderFn([this](uint32_t) { ++cancelCalls; return cancelResult; });
        om.setCancelRetryFn([this](uint32_t) { ++retryCalls; return retryResult; });
        om.setCancelAllFn([this]() { return sweep; });
    }

    static OptionQuoteManager::Config makeCfg(bool quoteMode) {
        OptionQuoteManager::Config cfg;
        cfg.quote_style = quoteMode ? OptionQuoteManager::Config::QS_PAIRED
                                    : OptionQuoteManager::Config::QS_BUYSELL;
        cfg.enable_quote_api = quoteMode;
        cfg.max_side_orders = 1;
        cfg.avoid_trade = false;
        cfg.wait_for_cancels = false;
        cfg.cancel_ack_timeout_ms = 1000;
        cfg.cancel_max_retries = 2;
        cfg.enable_send_fail_retry = false;
        return cfg;
    }

    static MultiMarket market(double bidPx, int bidQty, double askPx, int askQty) {
        MultiMarket m;
        if (bidQty > 0) m.setBid(PriceSize(bidPx, bidQty));
        if (askQty > 0) m.setAsk(PriceSize(askPx, askQty));
        return m;
    }
};

void testCompletePairAndNoFallback()
{
    std::printf("=== complete pair, no single-leg/zero-qty fallback ===\n");
    Harness h;
    const auto desired = Harness::market(1900, 2, 1910, 2);
    CHECK(h.om.updateOrders(desired) == 1);
    CHECK(h.quoteCalls == 1);
    CHECK(h.om.getNumNewOrders() == 1);   // one physical quote request
    CHECK(h.om.getCurrentMarket().getBestBid().sz() == 2);
    CHECK(h.om.getCurrentMarket().getBestAsk().sz() == 2);

    Harness invalid;
    CHECK(invalid.om.updateOrders(Harness::market(1900, 2, 0, 0)) == 0);
    CHECK(invalid.quoteCalls == 0);
    CHECK(invalid.closeCalls == 0);
}

void testConservativeRequote()
{
    std::printf("=== changed pair cancels old generation and waits before resend ===\n");
    Harness h;
    h.sweep.requestCount = 1;
    h.sweep.sentLocalIds = {1000, 1001};
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    CHECK(h.quoteCalls == 1);

    // New desired pair: cancel the old pair, do NOT stack a second quote.
    h.om.updateOrders(Harness::market(1901, 2, 1911, 2));
    CHECK(h.quoteCalls == 1);
    CHECK(h.om.getNumCancel() == 1);

    // Terminal both legs -> next pass may send the new generation.
    h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
    h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
    h.om.updateOrders(Harness::market(1901, 2, 1911, 2));
    CHECK(h.quoteCalls == 2);
}

void testPairRejectWaitsForBothLegs()
{
    std::printf("=== pair reject retries only after BOTH legs terminal ===\n");
    Harness h;
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    const uint32_t bid = 1000;
    const uint32_t ask = 1001;

    CHECK(h.om.onOrderRejected(bid));
    CHECK(h.om.getNumReject() == 0);
    CHECK(!h.om.isRetryPending());
    CHECK(h.om.onOrderRejected(bid));          // duplicate leg remains owned
    CHECK(h.om.getNumReject() == 0);

    CHECK(h.om.onOrderRejected(ask));
    CHECK(h.om.getNumReject() == 1);           // one logical pair reject
    CHECK(h.om.isRetryPending());
    CHECK(h.om.onOrderRejected(ask));          // duplicate cannot double count
    CHECK(h.om.getNumReject() == 1);
}

void testPartialCancelSweep()
{
    std::printf("=== partial cancel sweep marks only sent legs ===\n");
    Harness h;
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    // Ordinary id 2000 plus quote leg 1001 were sent; quote leg 1000 was not.
    h.sweep.requestCount = 2;
    h.sweep.sentLocalIds = {2000, 1001};
    CHECK(h.om.sendCancelAll() == 2);
    CHECK(h.om.getNumCancel() == 2);
    CHECK(h.om.cancelPendingCount() == 0);     // sweep uses presumed-dead state

    // The unsent pair remains unresolved and blocks a replacement quote.
    const int before = h.quoteCalls;
    h.om.updateOrders(Harness::market(1902, 2, 1912, 2));
    CHECK(h.quoteCalls == before);

    // A later sweep sends the missing leg; only then may the pair resolve.
    h.sweep.requestCount = 1;
    h.sweep.sentLocalIds = {1000, 1001};
    CHECK(h.om.sendCancelAll() == 1);
    h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
    h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
    h.om.updateOrders(Harness::market(1902, 2, 1912, 2));
    CHECK(h.quoteCalls == before + 1);
}

void testCloseOnlyWaitsForAllState()
{
    std::printf("=== CloseOnly waits for every unresolved pair generation ===\n");
    Harness h;
    h.sweep.requestCount = 1;
    h.sweep.sentLocalIds = {1000, 1001};
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));

    CHECK(h.om.updateOrders(Harness::market(1900, 2, 0, 0), false, true) == 1);
    CHECK(h.closeCalls == 0);   // old pair still unresolved

    h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
    h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
    CHECK(h.om.updateOrders(Harness::market(1900, 2, 0, 0), false, true) == 1);
    CHECK(h.closeCalls == 1);
    CHECK(h.closes.size() == 1 && h.closes[0].first == 1900 && h.closes[0].second == 2);

    // An in-flight close owns the reducing flow; no second close generation.
    CHECK(h.om.updateOrders(Harness::market(1900, 2, 0, 0), false, true) == 0);
    CHECK(h.closeCalls == 1);
}

void testCancelAttemptRetry()
{
    std::printf("=== watchdog retry opens a NEW physical cancel attempt ===\n");
    Harness h;
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    h.sweep.requestCount = 1;
    h.sweep.sentLocalIds = {1000, 1001};
    h.om.sendCancelAll();
    CHECK(h.retryCalls == 0);

    h.now += 2.0;
    h.om.scanCancelTimeouts(h.now);
    CHECK(h.retryCalls == 1);   // explicit retry endpoint, not duplicate in-flight
    CHECK(h.om.getNumCancel() == 2);

    // Duplicate same-attempt path does not add another request.
    const int before = h.cancelCalls;
    h.om.cancelSide(true);
    h.om.cancelSide(false);
    CHECK(h.cancelCalls == before);
}

void testAlreadyPendingConvergesToCancelStuck()
{
    std::printf("=== AlreadyPending keeps latch, skips physical count, converges to CancelStuck ===\n");
    Harness h;
    bool pluginInFlight = false;
    h.om.setCancelInFlightFn([&](uint32_t) { return pluginInFlight; });
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    CHECK(h.quoteCalls == 1);
    CHECK(h.om.getNumCancel() == 0);

    // Initial physical cancel sent; terminal report is then lost (plugin stays in flight).
    h.sweep.requestCount = 1;
    h.sweep.sentLocalIds = {1000, 1001};
    CHECK(h.om.sendCancelAll() == 1);
    CHECK(h.om.getNumCancel() == 1);
    pluginInFlight = true;

    // Watchdog retry hits AlreadyPending (retry endpoint returns false, no new physical send).
    h.retryResult = false;
    h.now += 1.1;
    h.om.scanCancelTimeouts(h.now);
    CHECK(h.retryCalls == 1);
    CHECK(h.om.getNumCancel() == 1);      // AlreadyPending must NOT inflate physical cancel count
    CHECK(!h.om.isCancelStuck());         // cancel_max_retries = 2, budget not yet exhausted

    // Next timeout exhausts the wait budget -> CancelStuck + empty sweep keeps frozen.
    h.sweep = CancelSweepResult{};
    h.now += 2.1;
    h.om.scanCancelTimeouts(h.now);
    CHECK(h.om.isCancelStuck());
    CHECK(h.om.getNumCancel() == 1);

    // While stuck: new quotes suppressed and no further retry spin.
    h.now += 10.0;
    h.om.scanCancelTimeouts(h.now);
    CHECK(h.retryCalls == 1);
    CHECK(h.om.updateOrders(Harness::market(1902, 2, 1912, 2)) == 0);
    CHECK(h.quoteCalls == 1);

    // Only real terminal pushes unblock the pair and clear CancelStuck.
    pluginInFlight = false;
    h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
    h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
    CHECK(h.om.updateOrders(Harness::market(1902, 2, 1912, 2)) == 1);
    CHECK(h.quoteCalls == 2);
    CHECK(!h.om.isCancelStuck());
}

void testLateFillAlwaysAccounted()
{
    std::printf("=== late fill on a terminal old leg remains accounted ===\n");
    Harness h;
    h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
    h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
    h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
    const int fills = h.om.getNumFill();
    h.om.onFill(1000, true, 1900, 1);
    CHECK(h.om.getNumFill() == fills + 1);
    CHECK(h.om.getPosition() == 1);
}

void testQuoteSendFailureNoFallback()
{
    std::printf("=== quote failure never falls back to ordinary legs ===\n");
    Harness h;
    h.quoteResult = false;
    CHECK(h.om.updateOrders(Harness::market(1900, 2, 1910, 2)) == 0);
    CHECK(h.quoteCalls == 1);
    CHECK(h.closeCalls == 0);
    CHECK(h.om.getNumNewOrders() == 0);
}

} // namespace

int main()
{
    testCompletePairAndNoFallback();
    testConservativeRequote();
    testPairRejectWaitsForBothLegs();
    testPartialCancelSweep();
    testCloseOnlyWaitsForAllState();
    testCancelAttemptRetry();
    testAlreadyPendingConvergesToCancelStuck();
    testLateFillAlwaysAccounted();
    testQuoteSendFailureNoFallback();

    if (g_failures == 0) {
        std::printf("ALL QUOTE PAIR LIFECYCLE TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
