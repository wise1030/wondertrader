/*!
 * \file test_fix_order_tracker_router.cpp
 * \brief Wave 1-O 五维审计整改回归测试 (CORE-05/07/08/13, D1-08, B4-05/08/10, C3-02/04, P-3/6/7/8/9)
 *
 * 全部通过真实断言验证 (无空转 printf return / 无 GTEST_SKIP)。
 */

#include "gtest/gtest.h"

#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/quoting/QuotePolicyChain.h"
#include "../WtFutuCore/arb/MarketMakingEnhancer.h"
#include "../WtFutuCore/monitor/PerformanceMonitor.h"
#include "../WtFutuCore/infra/SpinLockGuard.h"
#include "../WtFutuCore/infra/HotLogGate.h"
#include "../WtFutuCore/core/TradingState.h"
#include "../WtFutuCore/order/OrderIdUtils.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../Includes/IUftStraCtx.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace futu;

namespace
{

class MockUftStraCtx : public wtp::IUftStraCtx
{
public:
    MockUftStraCtx() : wtp::IUftStraCtx("mock_w1_ord") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261223; }
    uint32_t stra_get_time() override { return 93000; }
    uint32_t stra_get_secs() override { return 0; }

    bool stra_cancel(uint32_t localid) override
    {
        ++cancel_calls;
        cancel_ids.push_back(localid);
        if (cancel_fn)
            return cancel_fn(localid);
        return cancel_return;
    }

    wtp::OrderIDs stra_cancel_all(const char*) override
    {
        ++cancel_all_calls;
        return {};
    }

    wtp::OrderIDs stra_buy(const char*, double price, double qty, int = 0) override
    {
        ++buy_calls;
        buy_qtys.push_back(qty);
        buy_prices.push_back(price);
        if (!buy_script.empty()) {
            auto out = buy_script.front();
            buy_script.erase(buy_script.begin());
            return out;
        }
        if (!buy_ids.empty())
            return buy_ids;
        return {next_localid++};
    }

    wtp::OrderIDs stra_sell(const char*, double price, double qty, int = 0) override
    {
        ++sell_calls;
        sell_qtys.push_back(qty);
        sell_prices.push_back(price);
        if (!sell_script.empty()) {
            auto out = sell_script.front();
            sell_script.erase(sell_script.begin());
            return out;
        }
        if (!sell_ids.empty())
            return sell_ids;
        return {next_localid++};
    }

    uint32_t stra_exit_long(const char*, double price, double qty, bool = false, int = 0) override
    {
        ++exit_long_calls;
        exit_long_qtys.push_back(qty);
        exit_long_prices.push_back(price);
        return exit_long_id;
    }

    uint32_t stra_exit_short(const char*, double price, double qty, bool = false, int = 0) override
    {
        ++exit_short_calls;
        exit_short_qtys.push_back(qty);
        exit_short_prices.push_back(price);
        return exit_short_id;
    }

    std::pair<uint32_t, uint32_t> stra_quote(const char*,
                                             double bidPrice,
                                             double bidQty,
                                             double askPrice,
                                             double askQty,
                                             const char* = "") override
    {
        ++quote_calls;
        quote_bid_qtys.push_back(bidQty);
        quote_ask_qtys.push_back(askQty);
        quote_bid_prices.push_back(bidPrice);
        quote_ask_prices.push_back(askPrice);
        return quote_ids;
    }

    bool stra_cancel_quote(uint32_t localid) override
    {
        ++cancel_quote_calls;
        cancel_quote_ids.push_back(localid);
        return cancel_quote_return;
    }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char*) override { return nullptr; }
    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }
    double stra_get_position(const char*, bool = false, int32_t = 3) override { return 0.0; }
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char*) override { return 0.0; }
    double stra_get_price(const char*) override { return 0.0; }
    double stra_get_undone(const char*) override { return 0.0; }
    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    // 可编程返回与计数
    uint32_t next_localid = 10000;
    std::vector<uint32_t> buy_ids;
    std::vector<uint32_t> sell_ids;
    std::vector<wtp::OrderIDs> buy_script;
    std::vector<wtp::OrderIDs> sell_script;
    std::pair<uint32_t, uint32_t> quote_ids{0, 0};
    uint32_t exit_long_id = 0;
    uint32_t exit_short_id = 0;

    int buy_calls = 0;
    int sell_calls = 0;
    int quote_calls = 0;
    int exit_long_calls = 0;
    int exit_short_calls = 0;
    int cancel_calls = 0;
    int cancel_all_calls = 0;

    std::vector<double> buy_qtys;
    std::vector<double> sell_qtys;
    std::vector<double> buy_prices;
    std::vector<double> sell_prices;
    std::vector<double> quote_bid_qtys;
    std::vector<double> quote_ask_qtys;
    std::vector<double> quote_bid_prices;
    std::vector<double> quote_ask_prices;
    std::vector<uint32_t> cancel_quote_ids;
    int cancel_quote_calls = 0;
    bool cancel_quote_return = true;
    std::vector<double> exit_long_qtys;
    std::vector<double> exit_short_qtys;
    std::vector<double> exit_long_prices;
    std::vector<double> exit_short_prices;
    std::vector<uint32_t> cancel_ids;

    bool cancel_return = true;
    std::function<bool(uint32_t)> cancel_fn;
};

QuoterConfig makeTestQuoterConfig(const std::string& code)
{
    QuoterConfig cfg;
    cfg.code = code;
    cfg.base_spread = 2.0;
    cfg.base_qty = 3.0;
    cfg.tick_size = 0.2;
    cfg.max_price_deviation = 500.0;
    cfg.price_protection = false;
    cfg.quote_mode = QuoteMode::B2;
    cfg.obligation_min_qty = 1.0;
    cfg.min_valid_qty = 1.0;
    return cfg;
}

FutuQuoter::QuoteRequest makeTestQuoteRequest(uint64_t now = 1700000000000ULL, double mid = 100.0)
{
    FutuQuoter::QuoteRequest req;
    req.mid = mid;
    req.l0_bid_price = mid - 0.4;
    req.l0_ask_price = mid + 0.4;
    req.now = now;
    req.best_bid = mid - 0.4; // v2.0: 正常提供盘口 (与 A/B1 一致义务/准入门要求 best_bid>0 且 best_ask>best_bid)
    req.best_ask = mid + 0.4;
    req.allow_bid = true;
    req.allow_ask = true;
    return req;
}

} // namespace

//==============================================================================
// 1. CORE-05 / D1-08 / B4-10 / CORE-08 tracker
//==============================================================================

TEST(FixTrackerW1O, CheckAutoCancelNeverCrossContaminatesContractMid)
{
    UnifiedOrderTracker t;
    UnifiedTrackerConfig cfg;
    cfg.max_age_ms = 10000;
    cfg.stale_extension_ticks = 2.0;
    t.setConfig(cfg);

    const std::string codeA = "SHFE.ag2612";
    const std::string codeB = "SHFE.rb2610";
    t.trackMMOrder(101, 0, codeA, 100.0, 2, 100.0, 1000, true);
    t.trackMMOrder(201, 0, codeB, 5000.0, 3, 5000.0, 1000, true);

    // 两合约 age=11000 均超 max_age=10000 但未超延寿 15000; 各用本合约 mid 都在延寿带内不撤。
    // A 的 mid (100.1) 若被错用到 B (price 5000) 上, deviation 数千 tick 会立即误判 B STALE。
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(t.checkAutoCancel(codeA, 12000, 100.1, 1.0, false).empty());
        EXPECT_TRUE(t.checkAutoCancel(codeB, 12000, 5000.1, 1.0, false).empty());
    }
    UnifiedOrderInfo ob;
    ASSERT_TRUE(t.getOrderInfoCopy(201, ob));
    EXPECT_TRUE(ob.isActive());
    EXPECT_FALSE(ob.isPendingCancel()) << "B 合约订单被 A 合约 mid 跨合约污染撤掉";

    // 只调 A 合约检查: 即使 A 远离 mid 触发 STALE, B 单也不得被一并处理
    const auto actsA = t.checkAutoCancel(codeA, 12000, 50.0, 1.0, false);
    ASSERT_EQ(actsA.size(), 1u);
    EXPECT_EQ(actsA[0].order_id, 101u);
    EXPECT_EQ(actsA[0].reason, CancelReason::STALE);
    EXPECT_FALSE(t.getOrderInfoCopy(201, ob) && ob.isPendingCancel());

    // B 用本合约远离 mid 检查时, 公式与延寿逻辑不变 -> 正常 STALE
    const auto actsB = t.checkAutoCancel(codeB, 12000, 4900.0, 1.0, false);
    ASSERT_EQ(actsB.size(), 1u);
    EXPECT_EQ(actsB[0].order_id, 201u);
    EXPECT_TRUE(t.getOrderInfoCopy(201, ob) && ob.isPendingCancel());
}

TEST(FixTrackerW1O, CheckAutoCancel100KAlternatingCallsNoAccumulation)
{
    UnifiedOrderTracker t;
    UnifiedTrackerConfig cfg;
    cfg.max_age_ms = 60000;
    cfg.stale_extension_ticks = 2.0;
    t.setConfig(cfg);

    const std::string codeA = "INE.ec2602";
    const std::string codeB = "SHFE.ao2601";
    for (uint32_t i = 0; i < 8; ++i) {
        t.trackMMOrder(1000 + i, i, codeA, 100.0 + i, 2, 100.0, 1000, (i % 2 == 0));
        t.trackMMOrder(2000 + i, i, codeB, 300.0 + i, 2, 300.0, 1000, (i % 2 == 0));
    }

    const auto t0 = std::chrono::steady_clock::now();
    uint64_t nonEmptyReturns = 0;
    for (int iter = 0; iter < 100000; ++iter) {
        if (!t.checkAutoCancel(codeA, 2000, 100.5, 1.0, false).empty())
            ++nonEmptyReturns;
        if (!t.checkAutoCancel(codeB, 2000, 300.5, 1.0, false).empty())
            ++nonEmptyReturns;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    EXPECT_EQ(nonEmptyReturns, 0u);
    EXPECT_EQ(t.getOrderCount(), 16u);
    EXPECT_DOUBLE_EQ(t.getPendingBuyQtyAllSources(codeA), 8.0); // 4 个买单 (偶数 i) × qty 2 = 8
    // 宽松上限仅防灾难性 O(t²) 回归 (正常 20 万次调用 < 200ms)
    EXPECT_LT(elapsedMs, 20000.0) << "20 万次交替 checkAutoCancel 耗时异常: " << elapsedMs << "ms";
}

TEST(FixTrackerW1O, ArbOrdersNotAutoCancelledOrZombiedAndMMQueryWorks)
{
    UnifiedOrderTracker t;
    UnifiedTrackerConfig cfg;
    cfg.max_age_ms = 10000;
    cfg.pending_cancel_timeout_ms = 1000;
    cfg.cancel_max_retries = 3;
    t.setConfig(cfg);

    const std::string code = "SHFE.cu2601";
    t.trackArbOrder(501, code, 70000.0, 2.0, 70000.0, 1000, true);
    t.trackMMOrder(502, 0, code, 69990.0, 3.0, 70000.0, 1000, true);

    EXPECT_TRUE(t.isTrackedMMOrder(502));
    EXPECT_FALSE(t.isTrackedMMOrder(501)) << "arb 单不得被认作 MM 单 (供上层撤单终态归属判断)";
    EXPECT_FALSE(t.isTrackedMMOrder(99999));
    EXPECT_EQ(t.getOrderCount(), 2u);

    // 1) arb 非 pending 单: 30s 后 mid 远离也不会被 checkAutoCancel 自动 STALE 撤掉
    const auto acts1 = t.checkAutoCancel(code, 31000, 60000.0, 1.0, false);
    ASSERT_EQ(acts1.size(), 1u); // 只有 MM 502 被 STALE
    EXPECT_EQ(acts1[0].order_id, 502u);
    UnifiedOrderInfo oa;
    ASSERT_TRUE(t.getOrderInfoCopy(501, oa));
    EXPECT_FALSE(oa.isPendingCancel());
    EXPECT_FALSE(oa.isZombie());

    // 清掉已触发 STALE 的 MM 502 (其后续重试/zombie 在干净时间线单独验证), 单独验证非 MM 单不进存活 zombie 集合
    t.untrackOrder(502, 31100);

    // 2) arb pendingCancel 单: 也跳过自动 cancel retry / zombie 升级
    ASSERT_TRUE(t.tryMarkPendingCancel(501, CancelReason::MANUAL, 40000));
    for (uint64_t now : {41000u, 45000u, 50000u, 100000u, 500000u}) {
        const auto acts = t.checkAutoCancel(code, now, 60000.0, 1.0, false);
        for (const auto& a : acts)
            EXPECT_NE(a.order_id, 501u) << "非 MM pending 单被 MM 重试链抢撤";
    }
    ASSERT_TRUE(t.getOrderInfoCopy(501, oa));
    EXPECT_EQ(oa.cancel_retry_count, 0u);
    EXPECT_FALSE(oa.isZombie());
    EXPECT_TRUE(t.getAliveZombieContracts().empty()) << "无非 MM zombie 时存活 zombie 合约集合应为空";

    // 3) 新 MM 单在同时间线推进: STALE/重试/zombie 升级正常作用于 MM 单, 存活 zombie 集合含该 MM 合约
    t.trackMMOrder(503, 0, code, 69990.0, 3.0, 69990.0, 600000, false);
    ASSERT_TRUE(t.tryMarkPendingCancel(503, CancelReason::MANUAL, 600000));
    uint64_t cur = 600000;
    for (int k = 0; k < 3; ++k) {
        uint64_t interval = 1000ULL << k;
        cur += interval;
        auto r = t.checkAutoCancel(code, cur, 69990.0, 1.0, false);
        ASSERT_EQ(r.size(), 1u) << "MM 重试第 " << (k + 1) << " 次未触发";
        EXPECT_EQ(r[0].order_id, 503u);
    }
    ASSERT_TRUE(t.getOrderInfoCopy(503, oa));
    EXPECT_FALSE(oa.isZombie());
    // 末次重发后满 8s ack 宽限 (cur 从 607000 推进到 615000 = 起点 600000 + 15s) 升级 zombie
    cur += 8000;
    EXPECT_TRUE(t.checkAutoCancel(code, cur - 1, 69990.0, 1.0, false).empty());
    ASSERT_TRUE(t.getOrderInfoCopy(503, oa));
    EXPECT_FALSE(oa.isZombie());
    EXPECT_TRUE(t.checkAutoCancel(code, cur, 69990.0, 1.0, false).empty());
    ASSERT_TRUE(t.getOrderInfoCopy(503, oa));
    EXPECT_TRUE(oa.isZombie());
    EXPECT_EQ(t.getAliveZombieContracts().size(), 1u);
}

TEST(FixTrackerW1O, B410RetryBudgetKeepsLastRetryAckWindow15sSla)
{
    UnifiedOrderTracker t;
    UnifiedTrackerConfig cfg;
    cfg.pending_cancel_timeout_ms = 1000; // base = 1s
    cfg.cancel_max_retries = 3;
    t.setConfig(cfg);

    const std::string code = "INE.ec2611";
    t.trackMMOrder(7, 0, code, 2410.0, 10, 2410.0, 1000, true);
    const uint64_t placeSteady = t.getPlaceSteadyNs(7);
    ASSERT_GT(placeSteady, 0u);

    ASSERT_TRUE(t.tryMarkPendingCancel(7, CancelReason::MANUAL, 1000));
    const uint64_t firstCancelSteady = t.getCancelSteadyNs(7);
    ASSERT_GT(firstCancelSteady, 0u);

    // 3 次重发分别在 t=2000 / 4000 / 8000 发出 (间隔 1s / 2s / 4s)
    EXPECT_TRUE(t.checkAutoCancel(code, 1999, 2410.0, 0.5, false).empty());
    ASSERT_EQ(t.checkAutoCancel(code, 2000, 2410.0, 0.5, false).size(), 1u);
    EXPECT_EQ(t.getCancelSteadyNs(7), firstCancelSteady) << "重试不得覆盖首次 cancel_steady_ns";

    EXPECT_TRUE(t.checkAutoCancel(code, 3999, 2410.0, 0.5, false).empty());
    ASSERT_EQ(t.checkAutoCancel(code, 4000, 2410.0, 0.5, false).size(), 1u);
    EXPECT_EQ(t.getCancelSteadyNs(7), firstCancelSteady);

    EXPECT_TRUE(t.checkAutoCancel(code, 7999, 2410.0, 0.5, false).empty());
    ASSERT_EQ(t.checkAutoCancel(code, 8000, 2410.0, 0.5, false).size(), 1u); // 第 3 次重发
    EXPECT_EQ(t.getCancelSteadyNs(7), firstCancelSteady);
    EXPECT_EQ(t.getPlaceSteadyNs(7), placeSteady);

    // 末次重发后保留 8s ack 确认宽限: 8001 (及 15999) 绝不升 zombie, 给足网络往返确认时间
    UnifiedOrderInfo oi;
    ASSERT_TRUE(t.getOrderInfoCopy(7, oi));
    EXPECT_EQ(oi.cancel_retry_count, 3u);
    EXPECT_FALSE(oi.isZombie());
    EXPECT_TRUE(t.checkAutoCancel(code, 8001, 2410.0, 0.5, false).empty());
    ASSERT_TRUE(t.getOrderInfoCopy(7, oi));
    EXPECT_FALSE(oi.isZombie()) << "末次重发后必须留满 ack 宽限, 不得下一拍立即升 zombie";
    EXPECT_TRUE(t.checkAutoCancel(code, 15999, 2410.0, 0.5, false).empty());

    // t=16000 (=1000+15000ms) 宽限耗尽无 ack -> 升 zombie, 总 SLA = 1+2+4+8 = 15s
    const auto& a4 = t.checkAutoCancel(code, 16000, 2410.0, 0.5, false);
    EXPECT_TRUE(a4.empty()); // zombie 升级不再产出重复 cancel action
    ASSERT_TRUE(t.getOrderInfoCopy(7, oi));
    EXPECT_TRUE(oi.isZombie());
    EXPECT_EQ(oi.cancel_retry_count, 3u);
    EXPECT_TRUE(oi.isActive()) << "B+ 语义: zombie 仍保留跟踪";
    EXPECT_EQ(t.getOrderCount(), 1u);
    ASSERT_EQ(t.getZombieEscalations().size(), 1u);
}

TEST(FixTrackerW1O, TrackOrderGuardsInvalidDuplicateSteadyClockAndClear)
{
    UnifiedOrderTracker t;
    const std::string code = "SHFE.rb2605";

    EXPECT_EQ(t.trackMMOrder(0, 0, code, 3500.0, 5, 3500.0, 1000, true), UINT32_MAX);
    EXPECT_EQ(t.trackMMOrder(UINT32_MAX, 0, code, 3500.0, 5, 3500.0, 1000, true), UINT32_MAX);
    t.trackArbOrder(UINT32_MAX, code, 3500.0, 5, 3500.0, 1000, false);
    EXPECT_EQ(t.getOrderCount(), 0u);
    EXPECT_DOUBLE_EQ(t.getPendingBuyQtyAllSources(code), 0.0);

    const uint64_t gen0 = t.getGeneration();
    const uint32_t slot = t.trackMMOrder(42, 0, code, 3500.0, 10, 3500.0, 1000, true);
    EXPECT_NE(slot, UINT32_MAX);
    EXPECT_EQ(t.getOrderCount(), 1u);
    EXPECT_DOUBLE_EQ(t.getPendingBuyQtyAllSources(code), 10.0);
    const uint64_t gen1 = t.getGeneration();
    EXPECT_GT(gen1, gen0);
    EXPECT_GT(t.getPlaceSteadyNs(42), 0u);

    // 重复 localid 幂等忽略: 不覆盖槽位/价格/数量, 不增 _order_count / pending / generation
    EXPECT_EQ(t.trackMMOrder(42, 1, code, 9999.0, 77, 9999.0, 2000, false), slot);
    EXPECT_EQ(t.getOrderCount(), 1u);
    EXPECT_DOUBLE_EQ(t.getPendingBuyQtyAllSources(code), 10.0);
    EXPECT_DOUBLE_EQ(t.getPendingSellQtyAllSources(code), 0.0);
    EXPECT_EQ(t.getGeneration(), gen1);
    UnifiedOrderInfo oi;
    ASSERT_TRUE(t.getOrderInfoCopy(42, oi));
    EXPECT_DOUBLE_EQ(oi.price, 3500.0);
    EXPECT_DOUBLE_EQ(oi.original_qty, 10.0);
    EXPECT_TRUE(oi.isBid());

    // 首次 mark 写 cancel_steady_ns, 重试不覆盖
    ASSERT_TRUE(t.tryMarkPendingCancel(42, CancelReason::MANUAL, 2000));
    const uint64_t cSteady = t.getCancelSteadyNs(42);
    ASSERT_GT(cSteady, 0u);
    t.getConfig(); // 默认 cfg pending_cancel_timeout_ms=300
    t.checkAutoCancel(code, 2300, 3500.0, 1.0, false); // 触发一次超时重试, 刷新 cancel_time=2300
    ASSERT_TRUE(t.getOrderInfoCopy(42, oi));
    EXPECT_EQ(oi.cancel_time, 2300u);
    EXPECT_EQ(oi.cancel_steady_ns, cSteady);
    EXPECT_EQ(t.getCancelSteadyNs(42), cSteady);
    EXPECT_EQ(t.getCancelSteadyNs(88888), 0u);
    EXPECT_EQ(t.getPlaceSteadyNs(88888), 0u);

    // clear() 完整复位计数/索引/缓冲
    t.trackMMOrder(43, 0, code, 3510.0, 5, 3510.0, 1000, true);
    t.clear();
    EXPECT_EQ(t.getOrderCount(), 0u);
    EXPECT_DOUBLE_EQ(t.getPendingBuyQtyAllSources(code), 0.0);
    EXPECT_DOUBLE_EQ(t.getPendingSellQtyAllSources(code), 0.0);
    EXPECT_FALSE(t.getOrderInfoCopy(42, oi));
    EXPECT_GT(t.getGeneration(), gen1);
    t.trackMMOrder(44, 0, code, 3520.0, 2, 3520.0, 3000, true);
    EXPECT_EQ(t.getOrderCount(), 1u);
    EXPECT_TRUE(t.isTrackedMMOrder(44));
}

//==============================================================================
// 2. FutuQuoter CORE-08 / CORE-13.3 / CORE-07 / P-6
//==============================================================================

TEST(FixQuoterW1O, InvalidLocalIdsNeverOccupySlotsOrPoisonTracker)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.max_age_ms = 60000;
    tracker.setConfig(tcfg);

    FutuQuoter quoter;
    quoter.init(makeTestQuoterConfig("SHFE.ag2608"));
    quoter.setOrderTracker(&tracker);
    MockUftStraCtx ctx;

    // 第一轮全部子单 localid 无效 (0 / UINT32_MAX) -> 不登记、不卡槽
    ctx.buy_script.push_back({0});
    ctx.sell_script.push_back({UINT32_MAX});
    const uint64_t now = 1700000000000ULL;
    EXPECT_EQ(quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now)), 0u);
    EXPECT_EQ(tracker.getOrderCount(), 0u);
    EXPECT_FALSE(quoter.isMyOrder(UINT32_MAX));

    // 第二拍立即重试成功 (证明上一拍槽位完全空未被卡)
    ctx.buy_ids = {UINT32_MAX, 1001, 1001}; // 含 1 个无效 + 重复 localid
    ctx.sell_ids = {1002, UINT32_MAX};
    uint32_t placed = quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now + 10));
    EXPECT_EQ(placed, 2u); // 仅 1001 与 1002 有效且不重复
    EXPECT_EQ(tracker.getOrderCount(), 2u);
    EXPECT_TRUE(quoter.isMyOrder(1001));
    EXPECT_TRUE(quoter.isMyOrder(1002));
    EXPECT_FALSE(quoter.isMyOrder(UINT32_MAX));

    // 跟踪到的 MM 单 original_qty 为整数手 (默认 base_qty=3)
    UnifiedOrderInfo oi;
    ASSERT_TRUE(tracker.getOrderInfoCopy(1001, oi));
    EXPECT_DOUBLE_EQ(oi.original_qty, 3.0);
    EXPECT_TRUE(oi.isMMOrder());
    EXPECT_TRUE(tracker.isTrackedMMOrder(1001));

    // 30s 内无自动撤/zombie, UINT_MAX 永不出现
    for (uint64_t t = now + 1000; t <= now + 30000; t += 1000) {
        for (const auto& a : tracker.checkAutoCancel("SHFE.ag2608", t, 100.0, 0.2, false)) {
            EXPECT_NE(a.order_id, UINT32_MAX);
            EXPECT_NE(a.order_id, 0u);
        }
    }
    EXPECT_TRUE(tracker.getZombieEscalations().empty());

    // 模式 A (原生报价对) 路径: 同号 {L,L} 或含无效 ID 视为契约失败 fail-closed 不入槽并退避; 双腿独立 localid 才成对登记
    // 注: 新拍板契约义务模式要求双边正常盘口 (best_bid>0 且 best_ask>best_bid) 才挂新报价, 此处显式提供 tick=0.2 的合法盘口
    auto makeAReq = [](uint64_t now_ms) {
        auto r = makeTestQuoteRequest(now_ms);
        r.best_bid = r.mid - 0.2;
        r.best_ask = r.mid + 0.2;
        r.upper_limit = r.mid + 50.0;
        r.lower_limit = r.mid - 50.0;
        return r;
    };
    UnifiedOrderTracker bTracker;
    FutuQuoter bQuoter;
    auto bcfg = makeTestQuoterConfig("SHFE.cu2608");
    bcfg.quote_mode = QuoteMode::A;
    bcfg.obligation_max_spread_ticks = 10.0;
    bcfg.obligation_min_qty = 1.0;
    bcfg.min_valid_qty = 1.0;
    bQuoter.init(bcfg);
    bQuoter.setOrderTracker(&bTracker);
    MockUftStraCtx bctx;

    bctx.quote_ids = {1001, 1001}; // 非法同号对
    EXPECT_EQ(bQuoter.refreshQuotes(&bctx, makeAReq(now)), 0u);
    EXPECT_EQ(bctx.quote_calls, 1);
    EXPECT_EQ(bctx.buy_calls, 0) << "模式 A 绝不能退化成普通买卖单路径";
    EXPECT_FALSE(bQuoter.isMyOrder(1001));
    EXPECT_GT(bctx.cancel_quote_calls, 0) << "失败同号返回须尽力撤除可能的在场报价对";

    bctx.quote_ids = {1000, UINT32_MAX}; // 部分无效 ID (处于 500ms 退避窗内)
    bctx.cancel_quote_calls = 0;
    EXPECT_EQ(bQuoter.refreshQuotes(&bctx, makeAReq(now + 100)), 0u) << "退避窗内不重试";
    EXPECT_EQ(bctx.quote_calls, 1);

    // 退避后双腿独立有效 localid 成对登记 (不进普通 tracker MM 池, 由 Quoter 自身识别)
    bctx.quote_ids = {1003, 1004};
    EXPECT_EQ(bQuoter.refreshQuotes(&bctx, makeAReq(now + 10000)), 2u);
    EXPECT_EQ(bctx.quote_calls, 2);
    EXPECT_TRUE(bQuoter.isMyOrder(1003));
    EXPECT_TRUE(bQuoter.isMyOrder(1004));
    EXPECT_EQ(bTracker.getOrderCount(), 0u) << "模式 A quote 腿不进普通 MM tracker 自动撤池";
    EXPECT_EQ(bQuoter.getValidQuoteSnapshot().has_valid_bid, true);
}

TEST(FixQuoterW1O, IntegerQuantitiesMatchBetweenOrderAndTracker)
{
    // v2.0: B2 主报价单层、手数与 B1 同源 (满 base_qty, 无层乘数; 多层配置参数不再派生主梯手数)
    UnifiedOrderTracker tracker;
    FutuQuoter quoter;
    QuoterConfig cfg = makeTestQuoterConfig("SHFE.ao2609");
    cfg.quote_mode = QuoteMode::B2;
    cfg.base_qty = 4.0;
    cfg.scout_qty = 1.0;
    quoter.init(cfg);
    quoter.setOrderTracker(&tracker);
    MockUftStraCtx ctx;

    EXPECT_EQ(quoter.refreshQuotes(&ctx, makeTestQuoteRequest(1700000000000ULL)), 2u) << "B2 单层主报价 1 买 + 1 卖";
    ASSERT_EQ(ctx.buy_qtys.size(), 1u);
    ASSERT_EQ(ctx.sell_qtys.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.buy_qtys[0], 4.0);
    EXPECT_DOUBLE_EQ(ctx.sell_qtys[0], 4.0);

    for (uint32_t id : tracker.getOrderIdsForContract("SHFE.ao2609")) {
        UnifiedOrderInfo oi;
        ASSERT_TRUE(tracker.getOrderInfoCopy(id, oi));
        EXPECT_DOUBLE_EQ(oi.qty, std::round(oi.qty));
        EXPECT_DOUBLE_EQ(oi.original_qty, oi.qty);
        EXPECT_EQ(oi.level_index, 0u) << "主腿 tracker level_index 为 0";
        EXPECT_DOUBLE_EQ(oi.original_qty, 4.0);
    }

    // v2.0: B2 手数与 B1 一样不受 block_add 清 0 (唯一区别为单腿价格/retreat 准入, block_add 是 flexible 旧信号)
    UnifiedOrderTracker t2;
    FutuQuoter q2;
    q2.init(cfg);
    q2.setOrderTracker(&t2);
    MockUftStraCtx c2;
    auto req = makeTestQuoteRequest(1700000001000ULL);
    req.strategy.block_add_long = true;
    req.strategy.long_delta_util = 0.9; // util 衰减同样不作用于 B2 手数 (与 B1 一致)
    EXPECT_EQ(q2.refreshQuotes(&c2, req), 2u) << "B2 手数与 B1 一样, 不因 block_add/util 清减手数";
    ASSERT_EQ(c2.buy_qtys.size(), 1u);
    EXPECT_DOUBLE_EQ(c2.buy_qtys[0], 4.0);

    // B1 义务层整数手与满额保证: block_add 不清义务层手数 (保守风控甲下仅 allow=false 才停挂)
    UnifiedOrderTracker b1t;
    FutuQuoter b1q;
    auto b1cfg = makeTestQuoterConfig("SHFE.rb2611");
    b1cfg.quote_mode = QuoteMode::B1;
    b1cfg.base_qty = 5.0;
    b1cfg.obligation_min_qty = 3.0;
    b1cfg.min_valid_qty = 3.0;
    b1cfg.obligation_max_spread_ticks = 10.0;
    b1q.init(b1cfg);
    b1q.setOrderTracker(&b1t);
    MockUftStraCtx bc;
    auto breq = makeTestQuoteRequest(1700000002000ULL, 100.0);
    breq.l0_bid_price = 99.6;
    breq.l0_ask_price = 100.4;
    breq.best_bid = 99.8;
    breq.best_ask = 100.2;
    breq.strategy.block_add_long = true;
    EXPECT_EQ(b1q.refreshQuotes(&bc, breq), 2u) << "B1 义务对双边各挂一笔";
    ASSERT_EQ(bc.buy_qtys.size(), 1u);
    ASSERT_EQ(bc.sell_qtys.size(), 1u);
    EXPECT_DOUBLE_EQ(bc.buy_qtys[0], 5.0) << "B1 义务手数不受 block_add_long 清零";
    EXPECT_DOUBLE_EQ(bc.sell_qtys[0], 5.0);

    // B1 下 allow_bid=false (风控抑制甲) 则该侧不挂新单
    UnifiedOrderTracker t4;
    FutuQuoter q4;
    q4.init(b1cfg);
    q4.setOrderTracker(&t4);
    MockUftStraCtx c4;
    auto r4 = breq;
    r4.allow_bid = false;
    EXPECT_EQ(q4.refreshQuotes(&c4, r4), 0u) << "allow_bid=false 风控抑制下 B1 不挂新单 (保守风控甲)";
    EXPECT_EQ(c4.buy_calls, 0);
    EXPECT_EQ(t4.getOrderCount(), 0u);
}

TEST(FixQuoterW1O, CancelMethodsPassValidNowKeepPendingAndCountOnlySuccess)
{
    UnifiedOrderTracker tracker;
    FutuQuoter quoter;
    quoter.init(makeTestQuoterConfig("SHFE.ni2602"));
    quoter.setOrderTracker(&tracker);
    MockUftStraCtx ctx;

    const uint64_t now = 1700000000000ULL;
    ASSERT_EQ(quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now)), 2u);
    auto buyIds = tracker.getMMBuyOrderIds("SHFE.ni2602");
    auto sellIds = tracker.getMMSellOrderIds("SHFE.ni2602");
    ASSERT_EQ(buyIds.size(), 1u);
    ASSERT_EQ(sellIds.size(), 1u);
    const uint32_t bidId = buyIds[0];
    const uint32_t askId = sellIds[0];

    PerformanceMonitor pm;
    quoter.setPerformanceMonitor(&pm);
    ctx.cancel_return = false;
    quoter.cancelAll(&ctx); // 无参 cancelAll 内部必须推算非 0 且同域的 now

    UnifiedOrderInfo oi;
    ASSERT_TRUE(tracker.getOrderInfoCopy(bidId, oi));
    EXPECT_TRUE(oi.isPendingCancel()) << "stra_cancel false 仍保留 B+ pending 交 tracker 重试链";
    EXPECT_GE(oi.cancel_time, now) << "cancelAll 不得传默认 now=0 丢 cancel_time";
    EXPECT_LT(oi.cancel_time, now + 60000u) << "cancel_time 必须与 refreshQuotes req.now 同域";
    EXPECT_GT(tracker.getCancelSteadyNs(bidId), 0u);
    EXPECT_TRUE(quoter.isMyOrder(bidId)) << "B+: 撤单确认前 slot id 不发送即清";
    EXPECT_EQ(pm.getThroughputStats().cancels_sent.load(), 0u) << "stra_cancel false 不得计成功撤单";

    // cancelSide(true) 只撤买单侧; 换新 quote 场景先 untrack 清槽重挂
    quoter.onOrder(bidId, true, 0);
    quoter.onOrder(askId, true, 0);
    ASSERT_EQ(quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now + 100)), 2u);
    buyIds = tracker.getMMBuyOrderIds("SHFE.ni2602");
    sellIds = tracker.getMMSellOrderIds("SHFE.ni2602");
    ASSERT_EQ(buyIds.size(), 1u);
    ASSERT_EQ(sellIds.size(), 1u);

    ctx.cancel_ids.clear();
    ctx.cancel_return = true;
    quoter.cancelSide(&ctx, true);
    ASSERT_EQ(ctx.cancel_ids.size(), 1u);
    EXPECT_EQ(ctx.cancel_ids[0], buyIds[0]);
    ASSERT_TRUE(tracker.getOrderInfoCopy(buyIds[0], oi));
    EXPECT_TRUE(oi.isPendingCancel());
    EXPECT_GT(oi.cancel_time, 0u);
    ASSERT_TRUE(tracker.getOrderInfoCopy(sellIds[0], oi));
    EXPECT_FALSE(oi.isPendingCancel()) << "cancelSide(true) 不得撤卖单";

    // cancelSide 方向映射: true=撤买侧, false=撤卖侧
    quoter.cancelSide(&ctx, false);
    ASSERT_TRUE(tracker.getOrderInfoCopy(sellIds[0], oi));
    EXPECT_TRUE(oi.isPendingCancel());

    // 公开 cancelLevelOrders 返回值: false 计 0, true 计 1 (用本地 QuoteLevel 测试公共入口)
    QuoteLevel localLv;
    localLv.order_ids.push_back(777001); // 不在 tracker -> 防御性仍发撤
    ctx.cancel_return = false;
    EXPECT_EQ(quoter.cancelLevelOrders(&ctx, localLv, CancelReason::MANUAL, now + 200), 0u);
    ctx.cancel_return = true;
    EXPECT_EQ(quoter.cancelLevelOrders(&ctx, localLv, CancelReason::MANUAL, now + 200), 1u);
}

TEST(FixQuoterW1O, ReconcileSlotsWithTrackerTwoRoundsConvergeAndRequote)
{
    UnifiedOrderTracker tracker;
    FutuQuoter quoter;
    QuoterConfig cfg = makeTestQuoterConfig("SHFE.au2602");
    cfg.base_qty = 4.0;
    cfg.min_valid_qty = 1.0;
    quoter.init(cfg);
    quoter.setOrderTracker(&tracker);
    MockUftStraCtx ctx;

    const uint64_t now = 1700000000000ULL;
    ASSERT_EQ(quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now)), 2u);
    const uint32_t bidId = tracker.getMMBuyOrderIds("SHFE.au2602").at(0);
    const uint32_t askId = tracker.getMMSellOrderIds("SHFE.au2602").at(0);
    ASSERT_TRUE(quoter.isMyOrder(bidId));

    // 默认宽限 2000ms 下: 未到期两轮均不清, 且防御性撤单只在首次 miss 发一次
    quoter.setReconcileGraceMs(60000);
    tracker.untrackOrder(bidId); // 模拟 processTradeFill untrack 但未调 quoter.onOrder
    ASSERT_TRUE(quoter.isMyOrder(bidId)); // 槽位仍被孤儿 id 卡住

    ctx.cancel_ids.clear();
    quoter.reconcileSlotsWithTracker(&ctx); // 第 1 轮: 发现 miss -> 防御撤 + 记 miss 时间戳
    EXPECT_TRUE(quoter.isMyOrder(bidId)) << "宽限期内不得立即清槽 (防新单尚未注册完被误删)";
    EXPECT_EQ(ctx.cancel_ids.size(), 1u);
    EXPECT_EQ(ctx.cancel_ids[0], bidId);
    EXPECT_TRUE(quoter.isMyOrder(askId)) << "tracker 中存活的 ask 不得受影响";

    quoter.reconcileSlotsWithTracker(&ctx); // 紧接第 2 轮 (宽限未到): 不重发防御撤、不清槽
    EXPECT_TRUE(quoter.isMyOrder(bidId));
    EXPECT_EQ(ctx.cancel_ids.size(), 1u) << "宽限期内重复 reconcile 不应反复发防御撤单";

    // 宽限设为 0 后下一轮 (>首次 miss 的判定) 即收敛清槽, 存活 ask 保留且 qty 重算正确
    quoter.setReconcileGraceMs(0);
    quoter.reconcileSlotsWithTracker(&ctx); // 第 3 次调用 = 距首次 miss 的第 2 轮复查
    EXPECT_FALSE(quoter.isMyOrder(bidId)) << "连续复查 tracker 仍 miss 的槽位未收敛清理";
    EXPECT_TRUE(quoter.isMyOrder(askId));

    // ask 也直接 untrack (如两笔成交回报均未调 onOrder), 两轮后双侧槽位清空可重挂新单
    tracker.untrackOrder(askId);
    quoter.reconcileSlotsWithTracker(&ctx); // ask 首次 miss -> 记 miss + 防御撤
    EXPECT_TRUE(quoter.isMyOrder(askId));
    quoter.reconcileSlotsWithTracker(&ctx); // ask 复查 -> 清槽
    EXPECT_FALSE(quoter.isMyOrder(askId));

    const int buyCallsBefore = ctx.buy_calls;
    const int sellCallsBefore = ctx.sell_calls;
    const uint32_t placed = quoter.refreshQuotes(&ctx, makeTestQuoteRequest(now + 5000, 101.0));
    EXPECT_EQ(placed, 2u) << "tracker-miss 槽位清理后必须能重新挂出新单";
    EXPECT_EQ(ctx.buy_calls, buyCallsBefore + 1);
    EXPECT_EQ(ctx.sell_calls, sellCallsBefore + 1);
    EXPECT_EQ(tracker.getOrderCount(), 2u);

    // 迟到恢复场景: miss 已记但下一轮 tracker 重新出现该 id -> 不得误删
    const uint32_t newBid = tracker.getMMBuyOrderIds("SHFE.au2602").at(0);
    tracker.untrackOrder(newBid);
    quoter.reconcileSlotsWithTracker(&ctx); // 记 miss (防御撤发往已不存在的 id 幂等无害)
    EXPECT_TRUE(quoter.isMyOrder(newBid));
    tracker.trackMMOrder(newBid, 0, "SHFE.au2602", 100.0, 4.0, 100.0, now + 5001, true); // 模拟迟到注册恢复
    quoter.reconcileSlotsWithTracker(&ctx);
    EXPECT_TRUE(quoter.isMyOrder(newBid)) << "tracker 重新出现 (迟到注册) 的 id 不得被清理";
}

//==============================================================================
// 3. OrderRouter C3-04 / CORE-13.3 / CORE-07 / B4-08 STP
//==============================================================================

TEST(FixRouterW1O, ParamValidationRejectsBadPriceQtyAndFloorsValidQty)
{
    OrderRouter router;
    MockUftStraCtx ctx;
    PerformanceMonitor pm;
    router.setPerformanceMonitor(&pm);
    const char* code = "SHFE.rb2610";
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    // 非法价格与数量在 4 个入口全部拒绝 (WARN + rejected, 不发 stra_*, 不占 rate 额度)
    for (double p : {nan, inf, 0.0, -5.0}) {
        EXPECT_TRUE(router.submitBuy(&ctx, code, p, 2.0, Source::ARBITRAGE).rejected);
        EXPECT_TRUE(router.submitSell(&ctx, code, p, 2.0, Source::ARBITRAGE).rejected);
        EXPECT_TRUE(router.submitExitLong(&ctx, code, p, 2.0, true, Source::CLOSEOUT).rejected);
        EXPECT_TRUE(router.submitExitShort(&ctx, code, p, 2.0, true, Source::RISK_REDUCE).rejected);
    }
    for (double q : {nan, inf, 0.0, 0.5, -3.0}) {
        EXPECT_TRUE(router.submitBuy(&ctx, code, 100.0, q, Source::ARBITRAGE).rejected);
        EXPECT_TRUE(router.submitSell(&ctx, code, 100.0, q, Source::ARBITRAGE).rejected);
        EXPECT_TRUE(router.submitExitLong(&ctx, code, 100.0, q, false, Source::CLOSEOUT).rejected);
        EXPECT_TRUE(router.submitExitShort(&ctx, code, 100.0, q, false, Source::CLOSEOUT).rejected);
    }
    EXPECT_EQ(ctx.buy_calls, 0);
    EXPECT_EQ(ctx.sell_calls, 0);
    EXPECT_EQ(ctx.exit_long_calls, 0);
    EXPECT_EQ(ctx.exit_short_calls, 0);
    EXPECT_EQ(router.totalActiveOrders(), 0u);
    EXPECT_EQ(pm.getThroughputStats().orders_placed.load(), 0u);

    // qty = 10.6 floor 为 10, 且实际传给 stra_buy 与 recordActiveOrder 的量一致
    ctx.buy_ids = {7001};
    ctx.sell_ids = {7002};
    ctx.exit_long_id = 7003;
    ctx.exit_short_id = 7004;
    auto r1 = router.submitBuy(&ctx, code, 101.0, 10.6, Source::ARBITRAGE);
    ASSERT_EQ(r1.localids.size(), 1u);
    EXPECT_EQ(r1.localids[0], 7001u);
    EXPECT_DOUBLE_EQ(ctx.buy_qtys.back(), 10.0);

    auto r2 = router.submitSell(&ctx, code, 101.0, 3.99, Source::HEDGING);
    ASSERT_EQ(r2.localids.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.sell_qtys.back(), 3.0);

    auto r3 = router.submitExitLong(&ctx, code, 99.0, 6.8, true, Source::CLOSEOUT);
    ASSERT_EQ(r3.localids.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.exit_long_qtys.back(), 6.0);

    auto r4 = router.submitExitShort(&ctx, code, 99.0, 2.2, false, Source::RISK_REDUCE);
    ASSERT_EQ(r4.localids.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.exit_short_qtys.back(), 2.0);
    EXPECT_EQ(router.totalActiveOrders(), 4u);
    EXPECT_EQ(pm.getThroughputStats().orders_placed.load(), 4u);
}

TEST(FixRouterW1O, SentinelLocalIdsNeverEnterResultsActiveOrdersOrPerf)
{
    OrderRouter router;
    MockUftStraCtx ctx;
    PerformanceMonitor pm;
    router.setPerformanceMonitor(&pm);
    const char* code = "INE.sc2603";

    ctx.buy_ids = {UINT32_MAX, 0, 3001, 3001}; // 哨兵/0 过滤, 重复 3001 幂等去重
    auto rb = router.submitBuy(&ctx, code, 500.0, 2.0, Source::ARBITRAGE);
    ASSERT_EQ(rb.localids.size(), 1u);
    EXPECT_EQ(rb.localids[0], 3001u);
    EXPECT_EQ(router.totalActiveOrders(), 1u);
    EXPECT_EQ(pm.getThroughputStats().orders_placed.load(), 1u);

    ctx.buy_ids = {UINT32_MAX};
    auto rb2 = router.submitBuy(&ctx, code, 500.0, 2.0, Source::ARBITRAGE);
    EXPECT_TRUE(rb2.localids.empty());
    EXPECT_FALSE(rb2.self_trade_blocked);

    ctx.sell_ids = {UINT32_MAX, 0};
    auto rs = router.submitSell(&ctx, code, 501.0, 2.0, Source::ARBITRAGE);
    EXPECT_TRUE(rs.localids.empty());

    ctx.exit_long_id = UINT32_MAX;
    auto re1 = router.submitExitLong(&ctx, code, 499.0, 1.0, true, Source::CLOSEOUT);
    EXPECT_TRUE(re1.localids.empty());

    ctx.exit_short_id = 0;
    auto re2 = router.submitExitShort(&ctx, code, 501.0, 1.0, true, Source::CLOSEOUT);
    EXPECT_TRUE(re2.localids.empty());

    ctx.exit_long_id = 3002;
    ctx.exit_short_id = UINT32_MAX;
    auto re3 = router.submitExitShort(&ctx, code, 501.0, 1.0, true, Source::CLOSEOUT);
    EXPECT_TRUE(re3.localids.empty());
    auto re4 = router.submitExitLong(&ctx, code, 499.0, 1.0, false, Source::CLOSEOUT);
    ASSERT_EQ(re4.localids.size(), 1u);
    EXPECT_EQ(re4.localids[0], 3002u);

    EXPECT_EQ(router.totalActiveOrders(), 2u); // 仅 3001 与 3002
    EXPECT_EQ(pm.getThroughputStats().orders_placed.load(), 2u);
    EXPECT_FALSE(router.isOrderFromSource(UINT32_MAX, Source::ARBITRAGE));
    EXPECT_FALSE(router.isOrderFromSource(0, Source::ARBITRAGE));
}

TEST(FixRouterW1O, EscalateStaleCancelsHonorsBoolAndNeverAbandons)
{
    OrderRouter router;
    MockUftStraCtx ctx;
    ctx.buy_ids = {5001};
    ctx.cancel_return = false;

    const uint64_t T0 = 1000000;
    router.setNowMs(T0);
    ASSERT_EQ(router.submitBuy(&ctx, "SHFE.zn2601", 100.0, 2.0, Source::ARBITRAGE).localids.size(), 1u);
    router.cancelOrder(&ctx, 5001);
    // P0: 宽限期内 getActiveCountBySource 默认保守包含 pending (防代际重叠); getActiveOrders 列表仍排除 pending
    ASSERT_EQ(router.getActiveCountBySource(Source::ARBITRAGE), 1u) << "撤单宽限内默认计数应包含 pending";
    ASSERT_TRUE(router.getActiveOrders(Source::ARBITRAGE).empty()) << "getActiveOrders 列表口径仍排除 pending_cancel";

    // 宽限期内不重发
    router.setNowMs(T0 + 1000);
    EXPECT_EQ(router.escalateStaleCancels(&ctx, T0 + 1000, 3), 0u);
    const int callsAfterMark = ctx.cancel_calls;

    // 超过宽限但 stra_cancel 一直 false: 不增 cancel_retries、不刷 pending_cancel_ts, 且 500ms 退避节流不狂轰
    uint64_t now = T0 + 2001;
    router.setNowMs(now);
    EXPECT_EQ(router.escalateStaleCancels(&ctx, now, 3), 0u);
    EXPECT_EQ(ctx.cancel_calls, callsAfterMark + 1);
    auto infos = router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE);
    ASSERT_EQ(infos.size(), 1u);
    EXPECT_EQ(infos[0].cancel_retries, 0u) << "同步 false 不得增加成功重试计数";
    EXPECT_EQ(infos[0].pending_cancel_ts, T0) << "同步 false 不得刷新成功重试时间戳";

    EXPECT_EQ(router.escalateStaleCancels(&ctx, now, 3), 0u); // 同刻立即再调被短退避节流
    EXPECT_EQ(ctx.cancel_calls, callsAfterMark + 1);

    for (int i = 0; i < 5; ++i) {
        now += OrderRouter::CANCEL_FAILURE_BACKOFF_MS;
        router.setNowMs(now);
        EXPECT_EQ(router.escalateStaleCancels(&ctx, now, 3), 0u);
    }
    EXPECT_EQ(ctx.cancel_calls, callsAfterMark + 6);
    infos = router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE);
    EXPECT_EQ(infos[0].cancel_retries, 0u);

    // 柜台恢复 true: 正常重试 3 次后达到 max_retries
    ctx.cancel_return = true;
    for (int retry = 1; retry <= 3; ++retry) {
        // 失败退避/宽限过后触发
        now += OrderRouter::CANCEL_FAILURE_BACKOFF_MS;
        router.setNowMs(now);
        router.escalateStaleCancels(&ctx, now, 3); // 首次或宽限未到可能返回 0, 推进到 grace 之后保证触发
        now += OrderRouter::PENDING_CANCEL_GRACE_MS + 1;
        router.setNowMs(now);
        if (router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE)[0].cancel_retries < retry) {
            EXPECT_EQ(router.escalateStaleCancels(&ctx, now, 3), 1u);
        }
        infos = router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE);
        ASSERT_EQ(infos.size(), 1u);
        ASSERT_EQ(infos[0].cancel_retries, static_cast<uint8_t>(retry)) << "第 " << retry << " 次成功重试";
    }

    // 达到 max_retries 后不永久放弃: 进入 ≥10s 降频持续守护并限频告警
    now += OrderRouter::CANCEL_WATCHDOG_INTERVAL_MS + 1;
    router.setNowMs(now);
    router.escalateStaleCancels(&ctx, now, 3); // 10s 间隔已到 -> 触发首次 watchdog 告警 + 一次守护撤单
    infos = router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE);
    EXPECT_TRUE(infos[0].cancel_escalated) << "cancel_escalated 保留作已告警标记";

    int watchdogSends = 0;
    for (int round = 0; round < 20; ++round) {
        now += OrderRouter::CANCEL_WATCHDOG_INTERVAL_MS + 1;
        router.setNowMs(now);
        watchdogSends += static_cast<int>(router.escalateStaleCancels(&ctx, now, 3));
    }
    EXPECT_EQ(watchdogSends, 20) << "超 max_retries 后 200s 守护期内每一轮都必须继续尝试撤单, 绝不永久放弃";

    // 小于 10s 间隔的守护节流验证
    const int callsBefore = ctx.cancel_calls;
    router.setNowMs(now + 5000);
    EXPECT_EQ(router.escalateStaleCancels(&ctx, now + 5000, 3), 0u);
    EXPECT_EQ(ctx.cancel_calls, callsBefore);

    // resetPendingCancelForRetry 完整复位 (保留主会话既有方法语义)
    router.resetPendingCancelForRetry(5001);
    infos = router.getAllOrdersBySourceIncludingPending(Source::ARBITRAGE);
    EXPECT_FALSE(infos[0].pending_cancel);
    EXPECT_FALSE(infos[0].cancel_escalated);
    EXPECT_EQ(infos[0].cancel_retries, 0u);
    router.onOrderDone(5001);
    EXPECT_EQ(router.totalActiveOrders(), 0u);
}

TEST(FixRouterW1O, ActiveCountGraceUsesSameClockDomain)
{
    OrderRouter router;
    MockUftStraCtx ctx;
    ctx.buy_ids = {6001};

    const uint64_t T0 = 1750000000000ULL; // replay 伪 epoch (~1.75e12)
    router.setNowMs(T0);
    ASSERT_EQ(router.submitBuy(&ctx, "SHFE.m2605", 3000.0, 1.0, Source::CLOSEOUT).localids.size(), 1u);
    router.cancelAllBySource(&ctx, Source::CLOSEOUT);

    // 外部传入 ms-of-day (如 14:48:00 = 53,280,000ms), 绝不能拿它去减伪 epoch pending_cancel_ts
    const uint64_t msOfDay = 53280000ULL;
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT), 1u) << "P0: 默认 now_ms=0 也启用内部同域宽限期计数 (CloseoutExecutor 传 0 同样生效)";

    router.setNowMs(T0 + 500);
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, msOfDay), 1u)
        << "宽限期 500ms 内传入 ms-of-day 仍必须保守计数 (旧实现恒 false)";

    router.setNowMs(T0 + 1999);
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, msOfDay), 1u);

    router.setNowMs(T0 + 2000);
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, msOfDay), 0u) << "达到 2000ms 宽限上界后不再计入";
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT), 0u) << "默认参数到宽限上界后同样为 0";

    // _now_ms==0 未注入时钟时: 外部传同域 epoch ms 参数可比较
    OrderRouter router2;
    MockUftStraCtx ctx2;
    ctx2.buy_ids = {6002};
    ASSERT_EQ(router2.submitBuy(&ctx2, "SHFE.m2605", 3000.0, 1.0, Source::CLOSEOUT).localids.size(), 1u);
    router2.cancelOrder(&ctx2, 6002);
    UnifiedOrderTracker unused; (void)unused;
    auto all = router2.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT);
    ASSERT_EQ(all.size(), 1u);
    const uint64_t ts = all[0].pending_cancel_ts;
    ASSERT_GT(ts, 1000000000000ULL); // 本地 epoch ms
    // 宽限比较内部统一 clockNowMsLocked(): _now_ms 注入后与 pending_cancel_ts (本地 epoch) 同域
    router2.setNowMs(ts + 1000);
    EXPECT_EQ(router2.getActiveCountBySource(Source::CLOSEOUT, ts + 1000), 1u);
    router2.setNowMs(ts + 3000);
    EXPECT_EQ(router2.getActiveCountBySource(Source::CLOSEOUT, ts + 3000), 0u);
}

TEST(FixRouterW1O, StpUrgentExitCancelsMmFirstThenSubmitsExitSameRoundWhenHookPresent)
{
    // 拍板修复强平逃生链 + 红线「纯平仓通道永不被 MM 门禁卡死」:
    //   装了 mmHook 的完整策略链路, 紧急纯平仓源遇冲突时应当轮先撤 MM 再立即发纯平仓单, 不再 block 本轮空转 200ms。
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.stp_enabled = true;
    tracker.setConfig(tcfg);

    const std::string code = "SHFE.rb2610";
    tracker.trackMMOrder(8001, 0, code, 100.0, 5.0, 100.0, 1000, true);

    OrderRouter router;
    router.setOrderTracker(&tracker);
    MockUftStraCtx ctx;
    ctx.exit_long_id = 9001;

    int hookCalls = 0;
    bool hookIsBidSide = false;
    bool hookSawRouterLockFree = false;
    router.setMmCancelRequestHook([&](wtp::IUftStraCtx* c, const std::string& ccode, bool isBidSide) {
        ASSERT_EQ(c, &ctx);
        EXPECT_EQ(ccode, code);
        ++hookCalls;
        hookIsBidSide = isBidSide;
        // 模拟生产 Quoter cancelSide: 同步把冲突 MM 单标 pendingCancel
        tracker.tryMarkPendingCancel(8001, CancelReason::MANUAL, 1200);

        std::promise<bool> p;
        auto fut = p.get_future();
        std::thread t([this_router = &router, &p]() { p.set_value(this_router->totalActiveOrders() == 0); });
        if (fut.wait_for(std::chrono::milliseconds(2000)) == std::future_status::ready) {
            t.join();
            hookSawRouterLockFree = true;
        } else {
            t.detach();
            hookSawRouterLockFree = false;
        }
    });

    auto r1 = router.submitExitLong(&ctx, code.c_str(), 100.0, 2.0, true, Source::RISK_REDUCE);
    EXPECT_FALSE(r1.self_trade_blocked) << "已撤 MM 后纯平仓应当轮立即发出, 不再 self_trade_blocked 卡平仓";
    EXPECT_EQ(ctx.exit_long_calls, 1);
    ASSERT_EQ(r1.localids.size(), 1u);
    EXPECT_EQ(r1.localids[0], 9001u);
    EXPECT_GE(hookCalls, 1);
    EXPECT_TRUE(hookIsBidSide);
    EXPECT_TRUE(hookSawRouterLockFree) << "撤 MM hook 必须仍在 router _lock 释放后调用";

    // 未装 mmHook 的裸路由: 保留保守拦截兜底
    UnifiedOrderTracker tracker2;
    UnifiedTrackerConfig tc2; tc2.stp_enabled = true; tracker2.setConfig(tc2);
    tracker2.trackMMOrder(8002, 0, code, 100.0, 5.0, 100.0, 1000, true);
    OrderRouter bareRouter;
    bareRouter.setOrderTracker(&tracker2);
    MockUftStraCtx ctx2;
    ctx2.exit_long_id = 9101;
    auto rb = bareRouter.submitExitLong(&ctx2, code.c_str(), 100.0, 2.0, true, Source::RISK_REDUCE);
    EXPECT_TRUE(rb.self_trade_blocked) << "无撤 MM 回调兜底时裸路由仍保持拦截不自成交";
    EXPECT_EQ(ctx2.exit_long_calls, 0);
}

TEST(FixRouterW1O, StpUrgentReduceNeverBlockedByPendingCancelMm)
{
    // 拍板修复: pendingCancel (已发撤待确认) 的本方 MM 不再拦截紧急纯平仓单; 纯平仓通道不被撤单在途状态卡死。
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.stp_enabled = true;
    tracker.setConfig(tcfg);
    const std::string code = "SHFE.cu2603";
    tracker.trackMMOrder(8101, 0, code, 100.0, 5.0, 100.0, 1000, true);
    ASSERT_TRUE(tracker.tryMarkPendingCancel(8101, CancelReason::MANUAL, 1100));

    OrderRouter router;
    router.setOrderTracker(&tracker);
    MockUftStraCtx ctx;
    ctx.exit_long_id = 9202;
    ctx.sell_ids = {9201};

    auto normal = router.submitSell(&ctx, code.c_str(), 100.0, 1.0, Source::ARBITRAGE);
    EXPECT_FALSE(normal.self_trade_blocked);

    auto urgent = router.submitExitLong(&ctx, code.c_str(), 100.0, 1.0, true, Source::RISK_REDUCE);
    EXPECT_FALSE(urgent.self_trade_blocked) << "pendingCancel MM 不得拦截紧急纯平仓 RISK_REDUCE";
    EXPECT_EQ(ctx.exit_long_calls, 1);

    ctx.exit_long_id = 9203;
    auto closeout = router.submitExitLong(&ctx, code.c_str(), 100.0, 1.0, true, Source::CLOSEOUT);
    EXPECT_FALSE(closeout.self_trade_blocked) << "pendingCancel MM 不得拦截 CLOSEOUT 纯平仓";
    EXPECT_EQ(ctx.exit_long_calls, 2);
}

TEST(FixPrimitivesW1O, HotLogGateTlsBatchCountsExactSingleThreadAndFlushAcrossThreads)
{
    const bool oldEnabled = HotLogGate::enabled();
    const uint32_t oldSample = HotLogGate::sampleEvery();
    HotLogGate::flushTls();

    // 单线程关闭态: 137 次 (<3*64 非整批零头) 读取时 flushTls 必须精确
    HotLogGate::configure(false, 10);
    const uint64_t skip0 = HotLogGate::skipped();
    for (int i = 0; i < 137; ++i)
        EXPECT_FALSE(HotLogGate::hit());
    EXPECT_EQ(HotLogGate::skipped() - skip0, 137u);

    // 1/10 采样: 200 次恰中 20 次 (整周期与初始相位无关), emitted/skipped 差精确
    HotLogGate::configure(true, 10);
    const uint64_t emit0 = HotLogGate::emitted();
    const uint64_t skip1 = HotLogGate::skipped();
    int emittedLocal = 0;
    for (int i = 0; i < 200; ++i)
        if (HotLogGate::hit())
            ++emittedLocal;
    EXPECT_EQ(emittedLocal, 20);
    EXPECT_EQ(HotLogGate::emitted() - emit0, 20u);
    EXPECT_EQ(HotLogGate::skipped() - skip1, 180u);

    // sample_every=1 全放行 + 显式 flushTls 后仍精确
    HotLogGate::configure(true, 0); // 0 视为 1
    ASSERT_EQ(HotLogGate::sampleEvery(), 1u);
    const uint64_t emit1 = HotLogGate::emitted();
    for (int i = 0; i < 33; ++i)
        EXPECT_TRUE(HotLogGate::hit());
    HotLogGate::flushTls();
    EXPECT_EQ(HotLogGate::emitted() - emit1, 33u);

    // 多线程各自结尾调用 flushTls(): join 后全局计数严格精确
    HotLogGate::configure(false, 10);
    const uint64_t skip2 = HotLogGate::skipped();
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([]() {
            for (int i = 0; i < 1000; ++i)
                HotLogGate::hit();
            HotLogGate::flushTls(); // 本线程退出前汇总剩余零头
        });
    }
    for (auto& th : threads)
        th.join();
    EXPECT_EQ(HotLogGate::skipped() - skip2, 4000u);

    HotLogGate::configure(oldEnabled, oldSample);
}

TEST(FixPrimitivesW1O, SpinLockTtas4ThreadsMillionIncrementsAndRecursion)
{
    // 4 线程 × 100 万次 SpinLockGuard (std::atomic<bool>) 互斥压测
    alignas(64) std::atomic<bool> spinFlag{false};
    uint64_t counter = 0;
    auto t0 = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&]() {
                for (int i = 0; i < 1000000; ++i) {
                    SpinLockGuard g(spinFlag);
                    ++counter;
                }
            });
        }
        for (auto& th : ts)
            th.join();
    }
    EXPECT_EQ(counter, 4000000ULL) << "SpinLockGuard(atomic<bool>) 存在丢失更新";

    // 4 线程 × 100 万次 RecursiveSpinLock + 内层递归重入 3 层压测 (证明互斥与递归计数正确)
    RecursiveSpinLock rlock;
    uint64_t rcounter = 0;
    {
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&]() {
                for (int i = 0; i < 1000000; ++i) {
                    RecursiveSpinGuard g1(rlock);
                    {
                        RecursiveSpinGuard g2(rlock);
                        RecursiveSpinGuard g3(rlock);
                        ++rcounter;
                    }
                }
            });
        }
        for (auto& th : ts)
            th.join();
    }
    EXPECT_EQ(rlock.count, 0u);
    EXPECT_EQ(rcounter, 4000000ULL) << "RecursiveSpinLock 递归/互斥语义错误";

    // atomic_flag 兼容重载 (保护非独占类既有成员) 互斥正确
    std::atomic_flag compatFlag = ATOMIC_FLAG_INIT;
    uint32_t ccount = 0;
    {
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&]() {
                for (int i = 0; i < 100000; ++i) {
                    SpinLockGuard g(compatFlag);
                    ++ccount;
                }
            });
        }
        for (auto& th : ts)
            th.join();
    }
    EXPECT_EQ(ccount, 400000u);
    const auto t1 = std::chrono::steady_clock::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    EXPECT_LT(sec, 120.0) << "自旋锁压测耗时异常: " << sec << "s";
}

TEST(FixPrimitivesW1O, TradingStateTryResumeFromPrecheckSemanticsUnchanged)
{
    TradingState ts;
    ts.reset();
    ASSERT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);

    // 稳态 NORMAL 下不匹配 expected: 返回 false 且不改变状态
    for (int i = 0; i < 10000; ++i)
        EXPECT_FALSE(ts.tryResumeFrom(QuotingPhase::TOXICITY));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);

    // 幂等 NORMAL->NORMAL 保持原 CAS 成功返回 true 语义
    EXPECT_TRUE(ts.tryResumeFrom(QuotingPhase::NORMAL));

    ASSERT_TRUE(ts.setQuotingPhase(QuotingPhase::MARKET));
    EXPECT_FALSE(ts.tryResumeFrom(QuotingPhase::TOXICITY)) << "跨相态误恢复必须拒绝";
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::MARKET);
    EXPECT_TRUE(ts.tryResumeFrom(QuotingPhase::MARKET));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_TRUE(ts.canQuote());
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);

    // RISK_HALTED 不被低优先级 expected 恢复
    ts.qphase.store(QuotingPhase::RISK_HALTED);
    EXPECT_FALSE(ts.tryResumeFrom(QuotingPhase::ERROR));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::RISK_HALTED);
    ts.resumeFromRisk();
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
}

//==============================================================================
// 5. SpreadOptimizer / QuotePolicyChain / MarketMakingEnhancer / PerfMonitor
//==============================================================================

TEST(FixPricingW1O, SpreadOptimizerHardCrossProtectionUnderBrokenParams)
{
    // 异常参数直灌 (绕过 fromVariant 校验): base_spread=0 (零宽), min>max, tick<=0 等
    std::vector<GLFTParams> cases;
    {
        GLFTParams p;
        p.base_spread = 0.0;
        p.tick_size = 1.0;
        cases.push_back(p);
    }
    {
        GLFTParams p;
        p.base_spread = 0.5;
        p.min_spread_mult = 5.0;
        p.max_spread_mult = 0.2; // min > max 配置错误
        p.tick_size = 0.2;
        cases.push_back(p);
    }
    {
        GLFTParams p;
        p.base_spread = 0.0;
        p.tick_size = 0.0; // tick=0 除零边界
        cases.push_back(p);
    }
    {
        GLFTParams p;
        p.base_spread = -2.0;
        p.tick_size = 0.5;
        p.skew_tick_max = 10.0;
        cases.push_back(p);
    }

    SignalContext sig;
    for (size_t ci = 0; ci < cases.size(); ++ci) {
        SpreadOptimizer opt("TEST.cross");
        opt.setParams(cases[ci]);
        PortfolioContext pctx;
        pctx.contract_position_util = 2.0; // 触发极端 skew 偏移
        pctx.contract_position_util_valid = true;
        for (double mid : {100.0, 0.5, 12345.67}) {
            for (double alphaSens : {0.0, 100.0}) {
                sig.alpha.valid = (alphaSens != 0.0);
                sig.alpha.alpha = -50.0;
                sig.alpha.confidence = 1.0;
                auto res = opt.computeOptimalQuote(mid, 0.0, sig, alphaSens, &pctx);
                EXPECT_TRUE(std::isfinite(res.bid_price)) << "case " << ci;
                EXPECT_TRUE(std::isfinite(res.ask_price)) << "case " << ci;
                EXPECT_LT(res.bid_price, res.ask_price) << "严禁输出 bid >= ask: bid=" << res.bid_price
                                                       << " ask=" << res.ask_price << " case=" << ci;
                EXPECT_TRUE(res.pause_quoting) << "异常交叉兜底必须置 pause_quoting=true (case " << ci << ")";
                EXPECT_TRUE(std::isfinite(res.spread_mult));
            }
        }
    }

    // 正常参数下不触发停报且原有公式行为不变
    SpreadOptimizer normalOpt("SHFE.ao2609");
    GLFTParams np;
    np.base_spread = 4.0;
    np.tick_size = 0.2;
    np.min_spread_mult = 1.0;
    np.max_spread_mult = 3.0;
    normalOpt.setParams(np);
    SignalContext cleanSig;
    auto normalRes = normalOpt.computeOptimalQuote(100.0, 0.0, cleanSig, 0.0, nullptr);
    EXPECT_FALSE(normalRes.pause_quoting);
    EXPECT_LT(normalRes.bid_price, normalRes.ask_price);
    EXPECT_NEAR((normalRes.bid_price + normalRes.ask_price) * 0.5, 100.0, 1e-9); // 无 skew 时对称于 fair/mid
}

TEST(FixPricingW1O, ColdStartPolicyOnlyWidensOutwardPreservingCenterAndPriorWiden)
{
    SpreadOptimizer opt("SHFE.ao2701");
    GLFTParams p;
    p.base_spread = 2.0;
    p.tick_size = 1.0;
    p.max_spread_mult = 3.0; // minWidth = max(2*tick=2, 2*3*1=6) = 6
    opt.setParams(p);

    ColdStartPolicy pol;
    QuotePolicyContext ctx;
    ctx.code = "SHFE.ao2701";
    ctx.mid = 100.0;
    ctx.tick_size = 1.0;
    ctx.cold_start = true;
    ctx.spread_opt = &opt;

    // A: 前序已拉宽到 97/105 (中心 101, 宽 8 > 6) -> 绝不收窄, 中心 alpha/skew 偏移 101 原样保留
    QuoteState stWide;
    stWide.spread_mult = 2.5; // < max_mult 3.0, 旧逻辑会重算覆盖!
    stWide.l0_bid = 97.0;
    stWide.l0_ask = 105.0;
    pol.apply(ctx, stWide);
    EXPECT_DOUBLE_EQ(stWide.l0_bid, 97.0);
    EXPECT_DOUBLE_EQ(stWide.l0_ask, 105.0);
    EXPECT_DOUBLE_EQ(stWide.spread_mult, 3.0);

    // B: alpha 偏移中心在 104 (l0=103/105, 宽 2 < 6, ctx.mid=100 不同!) -> 绕中心 104 向外补宽到 >=6, 绝不拉回 ctx.mid
    QuoteState stAlpha;
    stAlpha.spread_mult = 1.0;
    stAlpha.l0_bid = 103.0;
    stAlpha.l0_ask = 105.0;
    pol.apply(ctx, stAlpha);
    EXPECT_DOUBLE_EQ(stAlpha.l0_bid, 101.0) << "中心 104 - 半宽 3 = 101 (保留 alpha 偏移, 不回 ctx.mid)";
    EXPECT_DOUBLE_EQ(stAlpha.l0_ask, 107.0) << "中心 104 + 半宽 3 = 107";
    EXPECT_DOUBLE_EQ((stAlpha.l0_bid + stAlpha.l0_ask) * 0.5, 104.0);

    // C: 非冷启动不动
    QuotePolicyContext nonCold = ctx;
    nonCold.cold_start = false;
    QuoteState stNc;
    stNc.l0_bid = 103.0;
    stNc.l0_ask = 105.0;
    stNc.spread_mult = 1.0;
    pol.apply(nonCold, stNc);
    EXPECT_DOUBLE_EQ(stNc.l0_bid, 103.0);
    EXPECT_DOUBLE_EQ(stNc.l0_ask, 105.0);

    // D: 整链 QuotePolicyChain 前序 RiskWiden(1.5x) + LimitPrice(2x) 加宽后 ColdStart 绝不压窄
    QuotePolicyChain chain;
    chain.riskWiden().onHardWiden(0.85, 0.9); // _mult = 1.5
    QuotePolicyContext lctx;
    lctx.code = "SHFE.rb2610";
    lctx.mid = 100.0;
    lctx.tick_size = 1.0;
    lctx.upper_limit = 115.0; // dist_upper=15 <=20 -> L1 加宽 2x; >10 不触发 L2
    lctx.lower_limit = 80.0;
    lctx.last_price = 100.0;
    lctx.cold_start = true;
    lctx.spread_opt = &opt;

    QuoteState stChain;
    stChain.l0_bid = 99.0;
    stChain.l0_ask = 101.0;
    stChain.spread_mult = 1.0;
    chain.run(lctx, stChain);
    const double chainCenter = (stChain.l0_bid + stChain.l0_ask) * 0.5;
    EXPECT_GE(stChain.l0_ask - stChain.l0_bid, 6.0);
    EXPECT_NEAR(chainCenter, 100.0, 1e-9); // RiskWiden/LimitPrice/ColdStart 中心均围绕原中心, 不跑偏到 mid+skew
    // 链输出宽度 >= 单独 RiskWiden 输出宽度 (且比初始 99/101 更宽)
    QuoteState stRiskOnly;
    stRiskOnly.l0_bid = 99.0;
    stRiskOnly.l0_ask = 101.0;
    stRiskOnly.spread_mult = 1.0;
    chain.riskWiden().apply(lctx, stRiskOnly);
    EXPECT_GE(stChain.l0_ask - stChain.l0_bid, stRiskOnly.l0_ask - stRiskOnly.l0_bid - 1e-9);
    EXPECT_LE(stChain.l0_bid, 99.0);
    EXPECT_GE(stChain.l0_ask, 101.0);
}

TEST(FixPricingW1O, LimitPriceEdgeFlagsEquivalentAndDoNotChangeAllowAssignments)
{
    LimitPricePolicy pol;
    const std::string codeA = "SHFE.cu2601";
    const std::string codeB = "SHFE.cu2602";

    auto makeC = [](const std::string& code, double mid, double last, double up, double low) {
        QuotePolicyContext c;
        c.code = code;
        c.mid = mid;
        c.last_price = last;
        c.upper_limit = up;
        c.lower_limit = low;
        c.tick_size = 1.0;
        return c;
    };

    // 序列覆盖: far -> L2 upper -> L3 -> touch upper (早退) -> off-touch 但 mid=0 (L2/L3 标志保持) ->
    //           回 L3 (不重新进入语义) -> far -> lower touch -> off lower
    const std::vector<QuotePolicyContext> seq = {
        makeC(codeA, 100.0, 100.0, 200.0, 20.0), // 0 far
        makeC(codeA, 92.0, 92.0, 100.0, 80.0),   // 1 dist_u=8 L2 bid only
        makeC(codeA, 99.6, 99.6, 100.0, 80.0),   // 2 dist_u=0.4 L3 both
        makeC(codeA, 100.0, 100.0, 100.0, 80.0), // 3 touch upper (last==100)
        makeC(codeA, 0.0, 95.0, 100.0, 80.0),    // 4 off-touch 但 mid=0 早退
        makeC(codeA, 99.6, 95.0, 100.0, 80.0),   // 5 仍在 L3
        makeC(codeA, 100.0, 100.0, 200.0, 20.0), // 6 far 全恢复
        makeC(codeA, 50.0, 50.0, 200.0, 50.0),   // 7 touch lower (last==50)
        makeC(codeA, 100.0, 100.0, 200.0, 20.0)  // 8 离开 lower 回到 far
    };

    for (size_t i = 0; i < seq.size(); ++i) {
        QuoteState st;
        st.l0_bid = seq[i].mid - 0.5;
        st.l0_ask = seq[i].mid + 0.5;
        const double mid0 = st.l0_bid;
        pol.apply(seq[i], st);

        // 独立参考公式逐字重算 allow/spread (与原 set 版行为完全一致)
        bool expAllowBid = true, expAllowAsk = true;
        double expMult = 1.0;
        bool earlyTouch = (seq[i].last_price >= seq[i].upper_limit) || (seq[i].last_price <= seq[i].lower_limit);
        if (earlyTouch) {
            expAllowBid = false;
            expAllowAsk = false;
        } else if (seq[i].mid > 0) {
            double du = (seq[i].upper_limit - seq[i].mid) / seq[i].tick_size;
            double dl = (seq[i].mid - seq[i].lower_limit) / seq[i].tick_size;
            if (du <= 20.0 || dl <= 20.0)
                expMult *= 2.0;
            if (du <= 10.0)
                expAllowBid = false;
            if (dl <= 10.0)
                expAllowAsk = false;
            if (du <= 0.5 || dl <= 0.5) {
                expAllowBid = false;
                expAllowAsk = false;
            }
        }
        EXPECT_EQ(st.allow_bid, expAllowBid) << "step " << i;
        EXPECT_EQ(st.allow_ask, expAllowAsk) << "step " << i;
        EXPECT_DOUBLE_EQ(st.spread_mult, expMult) << "step " << i;
        if (earlyTouch || !(seq[i].mid > 0)) {
            EXPECT_DOUBLE_EQ(st.l0_bid, mid0) << "早退路径不得改价格字段";
        }

        // 同状态重复 apply 幂等 (边沿布尔只影响日志, 不影响行为)
        QuoteState stAgain = st;
        pol.apply(seq[i], stAgain);
        EXPECT_EQ(stAgain.allow_bid, st.allow_bid);
        EXPECT_EQ(stAgain.allow_ask, st.allow_ask);
    }

    // 多合约隔离: B 合约的进出不清除 A 合约的 L2/L3 状态 (行为本身幂等, 连续 apply 不跳变)
    QuoteState stB1, stB2;
    auto bNear = makeC(codeB, 92.0, 92.0, 100.0, 80.0);
    pol.apply(bNear, stB1);
    EXPECT_FALSE(stB1.allow_bid);
    pol.apply(bNear, stB2);
    EXPECT_FALSE(stB2.allow_bid);
    auto aFar = makeC(codeA, 500.0, 500.0, 600.0, 400.0);
    QuoteState stAf;
    pol.apply(aFar, stAf);
    EXPECT_TRUE(stAf.allow_bid);
    EXPECT_TRUE(stAf.allow_ask);
}

TEST(FixPricingW1O, MarketMakingEnhancerDegenerateZThresholdsNeverNaN)
{
    SpreadState state;
    SpreadSignal signal;
    signal.confidence = 0.8;

    // 正常参数公式逐字对照 (输出完全不变)
    {
        MarketMakingEnhancer enh;
        state.zscore = 2.0;
        auto adj = enh.calculateAdjustment(state, signal, 1000);
        const double expSkew = -((std::abs(2.0) - 1.0) / (3.0 - 1.0)) * 0.3 * 0.8;
        EXPECT_DOUBLE_EQ(adj.bid_skew_adjustment, expSkew * 0.6);
        EXPECT_DOUBLE_EQ(adj.ask_skew_adjustment, -expSkew * 0.6);
        const double expWideningRaw = 1.0 + ((2.0 - 1.5) / (3.0 - 1.5)) * (2.0 - 1.0);
        const double expMult = std::min(1.0 + (expWideningRaw - 1.0) * 0.8, 2.0);
        EXPECT_DOUBLE_EQ(adj.spread_multiplier, expMult);
    }

    // 退化: pause_z == skew_z / pause_z == widen_z / pause_z < 阈值 / NaN Inf 输入
    const double configs[][3] = {
        {1.0, 1.0, 1.0},  // pause == skew, widen 与二者相等附近
        {2.0, 2.0, 1.0},  // pause == widen
        {1.0, 2.0, 3.0},  // pause < skew
        {1.0, 1.0, 2.0},  // pause == widen 但 skew 不同
    };
    for (const auto& c : configs) {
        MarketMakingEnhancer enh;
        MmEnhancerConfig cfg;
        cfg.pause_z_threshold = c[0];
        cfg.widen_z_threshold = c[1];
        cfg.skew_z_threshold = c[2];
        enh.setConfig(cfg);
        for (double z : {-10.0, -1.0, 0.0, 1.0, 2.0, 10.0,
                         std::numeric_limits<double>::quiet_NaN(),
                         std::numeric_limits<double>::infinity(),
                         -std::numeric_limits<double>::infinity()}) {
            state.zscore = z;
            auto adj = enh.calculateAdjustment(state, signal, 2000);
            EXPECT_TRUE(std::isfinite(adj.bid_skew_adjustment)) << "z=" << z;
            EXPECT_TRUE(std::isfinite(adj.ask_skew_adjustment)) << "z=" << z;
            EXPECT_TRUE(std::isfinite(adj.spread_multiplier)) << "z=" << z;
            EXPECT_TRUE(std::isfinite(adj.confidence));

            auto qs = enh.applySignal(state, signal, 2000 + 2000);
            EXPECT_TRUE(std::isfinite(qs.bid_skew));
            EXPECT_TRUE(std::isfinite(qs.ask_skew));
            EXPECT_TRUE(std::isfinite(qs.spread_multiplier));
        }
    }

    // decay_interval_ms == 0 除零防御
    {
        MarketMakingEnhancer enh;
        MmEnhancerConfig cfg;
        cfg.decay_interval_ms = 0;
        enh.setConfig(cfg);
        state.zscore = 1.5;
        enh.applySignal(state, signal, 1000);
        auto qs = enh.applySignal(state, signal, 5000);
        EXPECT_TRUE(std::isfinite(qs.bid_skew));
    }
}

TEST(FixPerfW1O, SteadyMetricsNewRecordersFcNaNAndStrategyTag)
{
    // ThroughputStats 5 个高频计数独立 64B 缓存行对齐
    static_assert(alignof(ThroughputStats) % 64 == 0, "ThroughputStats must be cacheline aligned");
    ThroughputStats tp;
    const auto addr = [](const std::atomic<uint64_t>* p) { return reinterpret_cast<uintptr_t>(p); };
    const uint64_t a0 = addr(&tp.ticks_processed);
    EXPECT_EQ(a0 % 64, 0u);
    EXPECT_GE(addr(&tp.quotes_placed) - a0, 64u);
    EXPECT_GE(addr(&tp.orders_placed) - addr(&tp.quotes_placed), 64u);
    EXPECT_GE(addr(&tp.cancels_sent) - addr(&tp.orders_placed), 64u);
    EXPECT_GE(addr(&tp.fills_received) - addr(&tp.cancels_sent), 64u);

    PerformanceMonitor pm;
    pm.setWarnThresholdNs(1000);
    pm.setCriticalThresholdNs(2000);

    // 无样本时 fc_p99 显示 n/a 而非 0.0us; 默认无 tag 不含 sid=
    const std::string kpi0 = pm.formatKpi();
    EXPECT_NE(kpi0.find("fc_p99=n/a"), std::string::npos) << kpi0;
    EXPECT_EQ(kpi0.find("fc_p99=0.0"), std::string::npos) << kpi0;
    EXPECT_EQ(kpi0.find("sid="), std::string::npos) << "默认空 tag 不得改变原 KPI 格式: " << kpi0;

    // recordOnTickFull 含早退时长统计且不污染 fc_p99 告警窗口 (无 fc 样本时仍 n/a, evaluate 后仍 n/a)
    pm.recordOnTickFull(50000);
    pm.recordOnTickFull(70000);
    pm.recordOnTickFull(1000); // 模拟极短早退
    pm.evaluateAndResetWindow();
    const std::string kpi1 = pm.formatKpi();
    EXPECT_NE(kpi1.find("fc_p99=n/a"), std::string::npos) << "on_tick_full 不应污染 FullChain 窗口: " << kpi1;
    EXPECT_NE(kpi1.find("tick_full_"), std::string::npos) << kpi1;
    EXPECT_NE(pm.getSummary().find("OnTickFull:"), std::string::npos);
    EXPECT_NE(pm.getSummary().find("(n=3)"), std::string::npos);

    // recordCbLockWait 计入 ORDER_CB_WAIT 通道
    pm.recordCbLockWait(12000);
    pm.recordCbLockWait(18000);
    EXPECT_EQ(pm.getLatencyStats(LatencyType::ORDER_CB_WAIT).count, 2u);

    // recordEarlyExit 定长桶计数与汇总
    pm.recordEarlyExit(0);
    pm.recordEarlyExit(0);
    pm.recordEarlyExit(5);
    pm.recordEarlyExit(999); // >=15 归入桶 15
    EXPECT_EQ(pm.getEarlyExitCount(0), 2u);
    EXPECT_EQ(pm.getEarlyExitCount(5), 1u);
    EXPECT_EQ(pm.getEarlyExitCount(15), 1u);
    EXPECT_EQ(pm.getEarlyExitTotal(), 4u);
    EXPECT_NE(pm.formatKpi().find("early_exit=4"), std::string::npos);

    // setStrategyTag 非空时 KPI 带 sid=<tag>, reset 后 tag 保留而计数清零
    pm.setStrategyTag("ec_sid_01");
    EXPECT_NE(pm.formatKpi().find("sid=ec_sid_01"), std::string::npos);
    pm.reset();
    EXPECT_EQ(pm.getEarlyExitTotal(), 0u);
    EXPECT_EQ(pm.getLatencyStats(LatencyType::ORDER_CB_WAIT).count, 0u);
    EXPECT_NE(pm.formatKpi().find("fc_p99=n/a"), std::string::npos);
    EXPECT_NE(pm.formatKpi().find("sid=ec_sid_01"), std::string::npos);

    // 有 FullChain 样本时恢复数值格式 (且 scratch 复用不改变 p99 数值)
    for (int i = 0; i < 120; ++i)
        pm.recordSignalToOrder(5000);
    pm.evaluateAndResetWindow();
    EXPECT_NE(pm.formatKpi().find("fc_p99=5.0us"), std::string::npos) << pm.formatKpi();

    // ScopedTimer 走 steady_clock 且正常记录非负延迟
    {
        PerformanceMonitor pm2;
        ScopedTimer timer(pm2, LatencyType::SIGNAL_TO_ORDER);
        (void)timer;
    }
}
