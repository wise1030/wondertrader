// 2026-12-17: native quote pair lifecycle regression tests.
//
// Covers the hard pair invariants: complete two-leg submission, no fallback,
// cancel-before-requote, per-leg terminal + one pair reject retry, partial
// cancel-sweep success, explicit CloseOnly waiting, and new-attempt retries.

#include "quote/OptionQuoteManager.h"
#include "trading/OptionTradingGrid.h"
#include "data/OptionGrid.h"
#include "data/OptionData.h"
#include "data/ExpiryData.h"

#include <map>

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

    explicit Harness(bool quoteMode = true, bool rfqEnabled = false)
        : om("SHFE.cu2701.C.94000", makeCfg(quoteMode, rfqEnabled)) {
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

    static OptionQuoteManager::Config makeCfg(bool quoteMode, bool rfqEnabled = false) {
        OptionQuoteManager::Config cfg;
        cfg.quote_style = quoteMode ? OptionQuoteManager::Config::QS_PAIRED
                                    : OptionQuoteManager::Config::QS_BUYSELL;
        cfg.enable_quote_api = quoteMode;
        cfg.enable_rfq_response = rfqEnabled;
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

void testRfqResponseArbitration()
{
    std::printf("=== P3: OQM embedded RFQ arbitration ===\n");
    const std::string key1 = "20261221|SHFE.cu2701.C.94000|RFQ-1";
    {
        // buy_sell 模式职责隔离：即使误开开关也不接受 RFQ 入队
        Harness bs(false, true);
        CHECK(!bs.om.submitRfq(key1, "RFQ-1", 100.0));
    }
    {
        Harness h(true, true);
        int rfqCalls = 0;
        std::string lastRfqId;
        std::vector<std::pair<std::string, RfqState>> states;
        h.om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string& id) {
            ++rfqCalls;
            lastRfqId = id;
            return std::make_pair(2000u, 2001u);
        });
        h.om.setRfqStateNotifyFn([&](const std::string& k, RfqState st, uint32_t, uint32_t, const char*) {
            states.emplace_back(k, st);
        });

        // 先挂连续 pair（1000/1001）
        const auto mkt = Harness::market(1900, 2, 1910, 2);
        CHECK(h.om.updateOrders(mkt) == 1);
        CHECK(h.quoteCalls == 1);
        CHECK(h.om.submitRfq(key1, "RFQ-1", h.now));
        CHECK(!h.om.submitRfq(key1, "RFQ-1", h.now));   // 同合约同键幂等
        CHECK(h.om.submitRfq("k-rfq-2", "RFQ-2", h.now));
        CHECK(h.om.prioritizeRfq("k-rfq-2"));           // P4: 人工优先移至队首
        CHECK(h.om.ignoreRfq("k-rfq-2"));               // P4: 人工忽略停止自动回应
        CHECK(!h.om.ignoreRfq("k-rfq-2"));

        // 旧连续 pair 未终态前只撤不叠
        h.sweep.requestCount = 1;
        h.sweep.sentLocalIds = {1000, 1001};
        h.om.updateOrders(mkt);
        CHECK(rfqCalls == 0);
        h.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
        h.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);

        // 安全终态后发出带 RFQ-1 的回应 pair，且不走连续 sendQuote
        h.om.updateOrders(mkt);
        CHECK(rfqCalls == 1);
        CHECK(lastRfqId == "RFQ-1");
        CHECK(h.quoteCalls == 1);
        CHECK(h.om.hasActiveRfqPair());
        CHECK(!states.empty() && states.back().second == RfqState::Quoted);

        // F3: 最小留存时长（默认 3000ms）内即使连续目标偏离也不撤
        h.sweep.requestCount = 0;
        h.sweep.sentLocalIds.clear();
        h.now += 1.0;
        const int cancelsBefore = h.om.getNumCancel();
        h.om.updateOrders(Harness::market(1905, 2, 1915, 2));
        CHECK(h.om.hasActiveRfqPair());
        CHECK(h.om.getNumCancel() == cancelsBefore);   // minHold 内未发撤单

        // minHold 过后（heldMs=3.5s > 3s）且目标偏离：撤旧 RFQ pair，终态后回落连续报价
        h.sweep.requestCount = 1;
        h.sweep.sentLocalIds = {2000, 2001};
        h.now += 2.5;
        h.om.updateOrders(Harness::market(1905, 2, 1915, 2));
        CHECK(h.om.hasActiveRfqPair());   // 仅发撤单，未收真实终态前仍保守视为活跃阻塞
        h.om.onOrderStatusChange(2000, true, 2, 2, 1900, true);
        h.om.onOrderStatusChange(2001, false, 2, 2, 1910, true);
        CHECK(!h.om.hasActiveRfqPair());  // 双腿真实终态后才清除活跃 RFQ pair
        bool sawCanceled = false;
        for (const auto& s : states) if (s.first == key1 && s.second == RfqState::Canceled) sawCanceled = true;
        CHECK(sawCanceled);
        h.om.updateOrders(Harness::market(1905, 2, 1915, 2));
        CHECK(h.quoteCalls == 2);
    }
    {
        // 过期禁发 + 风控拦截禁发 + 连续义务复用
        Harness h(true, true);
        int rfqCalls = 0;
        std::vector<RfqState> states;
        h.om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string&) {
            ++rfqCalls;
            return std::make_pair(2000u, 2001u);
        });
        h.om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        CHECK(h.om.submitRfq(key1, "RFQ-1", h.now));
        h.now += 6.0;   // > 5s 默认回应窗口
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(rfqCalls == 0);
        CHECK(!states.empty() && states.back() == RfqState::Expired);

        // 风控拦截（cautious_flipping：持多 2，卖 2 不翻转；max_position=2 时 potentialPos 超限）
        Harness risk(true, true);
        risk.om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string&) {
            ++rfqCalls;
            return std::make_pair(2000u, 2001u);
        });
        risk.om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        risk.om.setPosition(2);
        // max_position 默认 50，通过 preTradeCheck 拒绝卖腿触发 blockAsk
        risk.om.setPreTradeCheckFn([](const std::string&, bool isBuy, double, uint32_t, int32_t, std::string&) {
            return isBuy;
        });
        CHECK(risk.om.submitRfq("k-risk", "RFQ-R", risk.now));
        risk.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(rfqCalls == 0);
        CHECK(states.back() == RfqState::BlockedByRisk);
    }
}

void testRfqP41GatesAndBackoff()
{
    std::printf("=== P4.1: RFQ channel gate, local backoff, obligation caps ===\n");
    // 1) 通道未就绪：保持队列，不误标 Unsupported；窗口到期按 Expired 处理
    {
        Harness h(true, true);
        bool chReady = false;
        int rfqCalls = 0;
        std::vector<RfqState> states;
        h.om.setRfqChannelReadyFn([&]() { return chReady; });
        h.om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string&) {
            ++rfqCalls;
            return std::make_pair(2000u, 2001u);
        });
        h.om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        CHECK(h.om.submitRfq("k-ch", "RFQ-CH", h.now));
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(rfqCalls == 0);
        CHECK(h.om.pendingRfqCount() == 1);
        CHECK(states.empty() || states.back() != RfqState::Unsupported);

        h.now += 6.0;   // 超时后过期
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(!states.empty() && states.back() == RfqState::Expired);
        CHECK(h.om.pendingRfqCount() == 0);
    }
    {
        // 2) 网关同步失败：标 Unsupported 但绝不触发连续报价 noteSendFailure 退避
        Harness h(true, true);
        h.om.setRfqChannelReadyFn([]() { return true; });
        h.om.setSendRfqQuoteFn([](double, uint32_t, double, uint32_t, const std::string&) {
            return std::make_pair(0u, 0u);
        });
        std::vector<RfqState> states;
        h.om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        CHECK(h.om.submitRfq("k-fail", "RFQ-F", h.now));
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(!states.empty() && states.back() == RfqState::Unsupported);
        CHECK(h.om.pendingRfqCount() == 0);
        // 连续报价仍应立即正常发出（未被 RFQ 失败注入 m_sendFailPending）
        CHECK(h.om.updateOrders(Harness::market(1901, 2, 1911, 2)) == 1);
        CHECK(h.quoteCalls == 1);
    }
    {
        // 3) 全局每秒发送预算回调：预算不足时保留队列下拍再发，不丢弃
        Harness h(true, true);
        bool budgetOk = false;
        int rfqCalls = 0;
        h.om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string&) {
            ++rfqCalls;
            return std::make_pair(2000u, 2001u);
        });
        h.om.setRfqSendBudgetFn([&]() { return budgetOk; });
        CHECK(h.om.submitRfq("k-bud", "RFQ-B", h.now));
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(rfqCalls == 0 && h.om.pendingRfqCount() == 1);
        budgetOk = true;
        h.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(rfqCalls == 1 && h.om.pendingRfqCount() == 0);
    }
    {
        // 4) F8 价差/最小数量义务：超出 rfq_max_spread 判 BlockedByRisk，不发出
        OptionQuoteManager::Config cfg = Harness::makeCfg(true, true);
        cfg.rfq_max_spread = 5.0;   // 目标价差 10 > 5
        OptionQuoteManager om("SHFE.cu2701.C.94000", cfg);
        om.setActive(true);
        int calls = 0;
        std::vector<RfqState> states;
        om.setSendRfqQuoteFn([&](double, uint32_t, double, uint32_t, const std::string&) {
            ++calls; return std::make_pair(1u, 2u);
        });
        om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        CHECK(om.submitRfq("k-spr", "RFQ-S", 100.0));
        om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(calls == 0);
        CHECK(!states.empty() && states.back() == RfqState::BlockedByRisk);
    }
    {
        // 5) resetRfqPending：清空队列并同步通知账本终态，不残留 Queued
        Harness h(true, true);
        std::vector<RfqState> states;
        h.om.setSendRfqQuoteFn([](double, uint32_t, double, uint32_t, const std::string&) {
            return std::make_pair(1u, 2u);
        });
        h.om.setRfqStateNotifyFn([&](const std::string&, RfqState st, uint32_t, uint32_t, const char*) {
            states.push_back(st);
        });
        CHECK(h.om.submitRfq("k-rst", "RFQ-RST", h.now));
        h.om.resetRfqPending();
        CHECK(h.om.pendingRfqCount() == 0);
        CHECK(!states.empty() && states.back() == RfqState::Canceled);
    }
}

void testRfqCffexContinuousCoverage()
{
    std::printf("=== v6.3: CFFEX continuous quote coverage ===\n");
    struct Ctx {
        OptionQuoteManager om;
        double now = 100.0;
        int quoteCalls = 0;
        uint32_t nextId = 1000;
        int rfqCalls = 0;
        std::string lastRfqId;
        int budgetCalls = 0;
        bool chReady = true;
        CancelSweepResult sweep;
        std::vector<std::pair<RfqState, std::pair<uint32_t, uint32_t>>> events;

        Ctx(const std::string& code, OptionQuoteManager::Config cfg) : om(code, cfg) {
            om.setGetTimeFn([this]() { return now; });
            om.setActive(true);
            om.setSendQuoteFn([this](double, uint32_t, double, uint32_t) {
                ++quoteCalls;
                const uint32_t b = nextId++;
                return std::make_pair(b, nextId++);
            });
            om.setCancelAllFn([this]() { return sweep; });
            om.setCancelOrderFn([this](uint32_t) { return true; });
            om.setSendRfqQuoteFn([this](double, uint32_t, double, uint32_t, const std::string& id) {
                ++rfqCalls;
                lastRfqId = id;
                const uint32_t b = nextId++;
                return std::make_pair(b, nextId++);
            });
            om.setRfqStateNotifyFn([this](const std::string&, RfqState st,
                                          uint32_t b, uint32_t a, const char*) {
                events.emplace_back(st, std::make_pair(b, a));
            });
            om.setRfqChannelReadyFn([this]() { return chReady; });
            om.setRfqSendBudgetFn([this]() { ++budgetCalls; return true; });
        }
    };

    // 1) CFFEX 已有健康连续 pair：直接 CoveredByContinuous，不撤旧、不发新、不占发送预算
    {
        Ctx c("CFFEX.IO2606-C-4000", Harness::makeCfg(true, true));
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.quoteCalls == 1);   // 连续 pair id=1000/1001
        CHECK(c.om.submitRfq("20261222|CFFEX.IO2606-C-4000|FQ-C1", "FQ-C1", c.now));
        const int cancelsBefore = c.om.getNumCancel();
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.rfqCalls == 0);
        CHECK(c.quoteCalls == 1);
        CHECK(c.om.getNumCancel() == cancelsBefore);
        CHECK(c.budgetCalls == 0);
        CHECK(c.om.pendingRfqCount() == 0);
        CHECK(!c.events.empty() && c.events.back().first == RfqState::CoveredByContinuous);
        CHECK(c.events.back().second.first == 1000 && c.events.back().second.second == 1001);
        const size_t evCount = c.events.size();
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.quoteCalls == 1 && c.events.size() == evCount);   // 不重复覆盖/发单
    }

    // 2) 开关关闭：CFFEX 回落专用 RFQ pair（wire 上 ForQuoteSysID 由网关留空）
    {
        auto cfg = Harness::makeCfg(true, true);
        cfg.rfq_cffex_continuous_covers = false;
        Ctx c("CFFEX.IO2606-C-4000", cfg);
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        c.sweep.requestCount = 2;
        c.sweep.sentLocalIds = {1000, 1001};
        CHECK(c.om.submitRfq("k-c2", "FQ-C2", c.now));
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.rfqCalls == 0);   // 旧连续 pair 未真实终态前不发新 pair
        c.om.onOrderStatusChange(1000, true, 2, 2, 4000, true);
        c.om.onOrderStatusChange(1001, false, 2, 2, 4010, true);
        c.sweep.requestCount = 0;
        c.sweep.sentLocalIds.clear();
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.rfqCalls == 1 && c.lastRfqId == "FQ-C2");
        CHECK(!c.events.empty() && c.events.back().first == RfqState::Quoted);
    }

    // 3) 通道未就绪：绝不以连续覆盖结清，保持排队；恢复后再覆盖
    {
        Ctx c("CFFEX.IO2606-C-4000", Harness::makeCfg(true, true));
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        c.chReady = false;
        CHECK(c.om.submitRfq("k-c3", "FQ-C3", c.now));
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(c.rfqCalls == 0 && c.om.pendingRfqCount() == 1 && c.events.empty());
        c.chReady = true;
        c.om.updateOrders(Harness::market(4000, 2, 4010, 2));
        CHECK(!c.events.empty() && c.events.back().first == RfqState::CoveredByContinuous);
    }

    // 4) 非 CFFEX（SHFE）：不触发连续覆盖，走标准撤旧后发专用 RFQ pair 流程
    {
        Ctx c("SHFE.cu2701C70000", Harness::makeCfg(true, true));
        c.om.updateOrders(Harness::market(1900, 2, 1910, 2));   // id=1000/1001
        c.sweep.requestCount = 2;
        c.sweep.sentLocalIds = {1000, 1001};
        CHECK(c.om.submitRfq("k-shfe", "FQ-SH", c.now));
        c.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(c.rfqCalls == 0);   // 先撤旧，未标记 CoveredByContinuous
        for (const auto& ev : c.events)
            CHECK(ev.first != RfqState::CoveredByContinuous);
        c.om.onOrderStatusChange(1000, true, 2, 2, 1900, true);
        c.om.onOrderStatusChange(1001, false, 2, 2, 1910, true);
        c.sweep.requestCount = 0;
        c.sweep.sentLocalIds.clear();
        c.om.updateOrders(Harness::market(1900, 2, 1910, 2));
        CHECK(c.rfqCalls == 1 && c.lastRfqId == "FQ-SH");
    }
}

void testOtgResetRfqPendingAllCoversBothTables()
{
    std::printf("=== final review: OTG resetRfqPendingAll covers option + UTD OQMs ===\n");
    auto grid = std::make_shared<OptionGrid>("TEST", "TEST.UNDER", nullptr, nullptr);
    auto otg = std::make_shared<OptionTradingGrid>(grid);

    auto cfg = Harness::makeCfg(true, true);
    otg->setOptionOQMConfig(cfg);
    otg->setFutureOQMConfig(cfg);

    int sendCalls = 0;
    std::map<std::string, RfqState> lastState;
    otg->setRfqHooks(
        [&](const std::string&, double, uint32_t, double, uint32_t, const std::string&) {
            ++sendCalls;
            return std::make_pair(1u, 2u);
        },
        [&](const std::string& key, RfqState st, uint32_t, uint32_t, const char*) {
            lastState[key] = st;
        },
        []() { return false; },   // 通道未就绪：仅入队不发单
        []() { return true; });

    auto ed = std::make_shared<ExpiryData>(202612, "TEST");
    ed->setHedgeCode("TEST.HEDGE");
    otg->onAddExpiry(ed);

    OptionInfo info1;
    info1.code = "TEST.OPT.C1"; info1.expiry = 202612; info1.multiplier = 100;
    auto od1 = std::make_shared<OptionData>(info1);
    od1->setExpiryData(ed);
    otg->onAddOption(od1);

    OptionInfo info2;
    info2.code = "TEST.OPT.C2"; info2.expiry = 202612; info2.multiplier = 100;
    auto od2 = std::make_shared<OptionData>(info2);
    od2->setExpiryData(ed);
    otg->onAddOption(od2);

    auto utdOm = otg->getUnderlyingTradingData("TEST.HEDGE")->getQuoteManager();
    auto om1 = od1->getTradingData()->getQuoteManager();
    auto om2 = od2->getTradingData()->getQuoteManager();
    CHECK(utdOm && om1 && om2);
    if (!utdOm || !om1 || !om2) return;

    CHECK(utdOm->submitRfq("k-utd", "RFQ-U", 100.0));
    CHECK(om1->submitRfq("k-o1", "RFQ-O1", 100.0));
    CHECK(om2->submitRfq("k-o2", "RFQ-O2", 100.0));
    CHECK(utdOm->pendingRfqCount() == 1 && om1->pendingRfqCount() == 1 && om2->pendingRfqCount() == 1);

    const size_t n = otg->resetRfqPendingAll();
    CHECK(n == 3);   // 1 个期货/UTD OQM + 2 个期权 OQM（两表并集去重）
    CHECK(utdOm->pendingRfqCount() == 0 && om1->pendingRfqCount() == 0 && om2->pendingRfqCount() == 0);
    CHECK(sendCalls == 0);
    CHECK(lastState["k-utd"] == RfqState::Canceled
          && lastState["k-o1"] == RfqState::Canceled
          && lastState["k-o2"] == RfqState::Canceled);
}

void testRfqSharedPolicyPropagationToAllOqms()
{
    std::printf("=== P4.2: OTG setRfqSharedPolicy covers existing & future OQMs ===\n");
    auto grid = std::make_shared<OptionGrid>("TEST", "TEST.UNDER", nullptr, nullptr);
    auto otg = std::make_shared<OptionTradingGrid>(grid);

    auto futCfg = Harness::makeCfg(true, false);   // future 本地 initially enable=false, minHold 6000
    futCfg.rfq_min_hold_ms = 6000.0;
    futCfg.rfq_max_spread = 2.5;
    otg->setFutureOQMConfig(futCfg);
    otg->setOptionOQMConfig(Harness::makeCfg(true, false));

    otg->setRfqHooks(
        [](const std::string&, double, uint32_t, double, uint32_t, const std::string&) {
            return std::make_pair(11u, 12u);
        },
        [](const std::string&, RfqState, uint32_t, uint32_t, const char*) {},
        []() { return true; },
        []() { return true; });

    // 先建 UTD（已存在 OQM），随后再 setRfqSharedPolicy；再建 option（后续新建 OQM）
    auto ed = std::make_shared<ExpiryData>(202612, "TEST");
    ed->setHedgeCode("TEST.HEDGE");
    otg->onAddExpiry(ed);
    auto utdOm = otg->getUnderlyingTradingData("TEST.HEDGE")->getQuoteManager();
    CHECK(utdOm != nullptr);
    if (!utdOm) return;

    otg->setRfqSharedPolicy(4000.0, true);   // master window 4000ms, enable=true

    // 已存在的 future OQM：window/enable 被 master 同步，minHold 从 6000 收敛到 <4000，本地 maxSpread 保留
    CHECK(utdOm->getConfig().rfq_response_window_ms == 4000.0);
    CHECK(utdOm->getConfig().enable_rfq_response);
    CHECK(utdOm->getConfig().rfq_min_hold_ms < utdOm->getConfig().rfq_response_window_ms);
    CHECK(utdOm->getConfig().rfq_max_spread == 2.5);
    CHECK(utdOm->rfqResponseEnabled());
    CHECK(utdOm->submitRfq("k-fut-p", "RFQ-FP", 100.0));   // 此前因本地 enable=false 会失败，现在成功入队

    // 后续新建的 option OQM（local enable=false 在创建时配置）经 applyRfqHooks 自动获得 master 政策
    OptionInfo info1;
    info1.code = "TEST.OPT.C9"; info1.expiry = 202612; info1.multiplier = 100;
    auto od1 = std::make_shared<OptionData>(info1);
    od1->setExpiryData(ed);
    otg->onAddOption(od1);
    auto om1 = od1->getTradingData()->getQuoteManager();
    CHECK(om1 != nullptr);
    if (!om1) return;
    CHECK(om1->getConfig().rfq_response_window_ms == 4000.0);
    CHECK(om1->getConfig().enable_rfq_response);
    CHECK(om1->rfqResponseEnabled());
    CHECK(om1->submitRfq("k-opt-p", "RFQ-OP", 100.0));

    // 若某 OQM 自身 quoting_mode != quote（buy_sell），即使 master enable=true 也不承接（rfqResponseEnabled=false）
    OptionQuoteManager::Config bsCfg = Harness::makeCfg(false, true);
    OptionQuoteManager bsOm("SHFE.cu2701C70000", bsCfg);
    bsOm.applyRfqSharedPolicy(4000.0, true);
    bsOm.setSendRfqQuoteFn([](double, uint32_t, double, uint32_t, const std::string&) {
        return std::make_pair(1u, 2u);
    });
    CHECK(!bsOm.rfqResponseEnabled());   // buy_sell 标的保持职责隔离，不因全局开关误开
    CHECK(!bsOm.submitRfq("k-bs", "RFQ-BS", 100.0));

    // rewireOqmSenders 重接后政策仍保持一致
    otg->rewireOqmSenders();
    CHECK(utdOm->getConfig().rfq_response_window_ms == 4000.0 && utdOm->rfqResponseEnabled());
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
    testRfqResponseArbitration();
    testRfqP41GatesAndBackoff();
    testRfqCffexContinuousCoverage();
    testOtgResetRfqPendingAllCoversBothTables();
    testRfqSharedPolicyPropagationToAllOqms();
    testLateFillAlwaysAccounted();
    testQuoteSendFailureNoFallback();

    if (g_failures == 0) {
        std::printf("ALL QUOTE PAIR LIFECYCLE TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
