/*!
 * \file test_p0_coordinator_runtime.cpp
 * \brief 二次独立复核后 P0 主会话侧 (Router/Quoter 撤单请求与自撤标记 / 宽限期默认生效 / timer 撤单维护入口 / ERROR 来源分流)
 *        回归测试 —— 全部只使用公共 API 驱动真实生产类, 无 friend 私造状态机, 确定性时钟/显式业务 ms, 不真睡。
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../WtFutuCore/OrderRouter.h"
#include "../WtFutuCore/FutuQuoter.h"
#include "../WtFutuCore/UnifiedOrderTracker.h"
#include "../WtFutuCore/FutuRiskMonitor.h"
#include "../WtFutuCore/StrategyCoordinator.h"
#include "../WtFutuCore/TradingState.h"
#include "../WtFutuCore/ApplicationDeps.h"

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSDataDef.hpp"

using namespace futu;

namespace
{

class P0MockCtx : public wtp::IUftStraCtx
{
public:
    P0MockCtx() : wtp::IUftStraCtx("p0_main_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261224; }
    uint32_t stra_get_time() override { return 1000; }
    uint32_t stra_get_secs() override { return 0; }

    bool stra_cancel(uint32_t localid) override
    {
        ++cancel_calls;
        cancel_ids.push_back(localid);
        return cancel_ret;
    }

    wtp::OrderIDs stra_cancel_all(const char* code) override
    {
        ++cancel_all_calls;
        cancel_all_codes.push_back(code ? code : "");
        return {};
    }

    wtp::OrderIDs stra_buy(const char* code, double price, double qty, int = 0) override
    {
        ++buy_calls;
        buy_codes.push_back(code ? code : "");
        (void)price; (void)qty;
        const uint32_t id = next_id++;
        return {id};
    }

    wtp::OrderIDs stra_sell(const char* code, double price, double qty, int = 0) override
    {
        ++sell_calls;
        sell_codes.push_back(code ? code : "");
        (void)price; (void)qty;
        const uint32_t id = next_id++;
        return {id};
    }

    uint32_t stra_enter_long(const char*, double, double, int = 0) override { return next_id++; }
    uint32_t stra_enter_short(const char*, double, double, int = 0) override { return next_id++; }
    uint32_t stra_exit_long(const char*, double, double, bool = false, int = 0) override { return next_id++; }
    uint32_t stra_exit_short(const char*, double, double, bool = false, int = 0) override { return next_id++; }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char*) override { return nullptr; }
    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }
    double stra_get_position(const char*, bool = false, int32_t = 3) override { return 0.0; }
    double stra_get_price(const char*) override { return 0.0; }
    double stra_get_undone(const char*) override { return 0.0; }
    void stra_sub_order_queues(const char* stdCode) override {}
    void stra_sub_order_details(const char* stdCode) override {}
    void stra_sub_transactions(const char* stdCode) override {}
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char*) override { return 0.0; }
    double stra_get_local_closeprofit(const char*) override { return 0.0; }
    double stra_get_local_posprofit(const char*) override { return 0.0; }

    void stra_sub_ticks(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    uint32_t next_id = 900001;
    bool cancel_ret = true;
    int cancel_calls = 0;
    int cancel_all_calls = 0;
    int buy_calls = 0;
    int sell_calls = 0;
    std::vector<uint32_t> cancel_ids;
    std::vector<std::string> cancel_all_codes;
    std::vector<std::string> buy_codes;
    std::vector<std::string> sell_codes;

    int cancelCountFor(uint32_t id) const
    {
        return static_cast<int>(std::count(cancel_ids.begin(), cancel_ids.end(), id));
    }
};

} // namespace

TEST(P0MainRouterQuoter, CancelRequestHookFiresEvenWhenStraCancelReturnsFalse)
{
    // OrderRouter: cancelOrder / cancelAllBySource / escalateStaleCancels 在同步 false 时也调请求钩子
    OrderRouter router;
    P0MockCtx ctx;
    ctx.cancel_ret = false;
    int hook_calls = 0;
    router.setCancelRequestHook([&]() { ++hook_calls; });

    auto r = router.submitBuy(&ctx, "SHFE.ag2702", 5000.0, 2.0, Source::ARBITRAGE);
    ASSERT_EQ(r.localids.size(), 1u);
    const uint32_t lid = r.localids[0];

    router.cancelOrder(&ctx, lid);
    EXPECT_EQ(hook_calls, 1) << "OrderRouter::cancelOrder stra_cancel=false 仍须触发请求计数 hook";
    EXPECT_EQ(ctx.cancel_calls, 1);

    router.cancelAllBySource(&ctx, Source::ARBITRAGE); // 已 pending 不重复发
    EXPECT_EQ(hook_calls, 1) << "已 pending_cancel 去重不重复发撤也不重复计请求";

    // 第二次用非 pending 单验证 cancelAllBySource 同步 false 也计 hook
    router.setNowMs(1000000);
    router.setRateLimit(Source::ARBITRAGE, 0, 1000);
    ctx.cancel_ret = true;
    auto r2 = router.submitBuy(&ctx, "SHFE.ag2702", 5001.0, 2.0, Source::ARBITRAGE);
    ASSERT_EQ(r2.localids.size(), 1u);
    ctx.cancel_ret = false;
    router.setNowMs(5000000); // 远离宽限期/节流
    const int before = hook_calls;
    router.cancelAllBySource(&ctx, Source::ARBITRAGE);
    EXPECT_GE(hook_calls, before + 1) << "同步 false 的撤单尝试必须计入请求压力";
}

TEST(P0MainRouterQuoter, ZeroWindowRateLimitFallsBackInsteadOfDisablingLimit)
{
    OrderRouter router;
    router.setRateLimit(Source::ARBITRAGE, 2, 0); // 故意配 window_ms=0
    P0MockCtx ctx;
    router.setNowMs(1700000000000ULL); // 固定注入时钟: 三笔严格同一窗口时间戳, 不受测试机负载耗时影响

    auto r1 = router.submitBuy(&ctx, "INE.ec2701", 3800.0, 1.0, Source::ARBITRAGE);
    auto r2 = router.submitBuy(&ctx, "INE.ec2701", 3800.0, 1.0, Source::ARBITRAGE);
    auto r3 = router.submitBuy(&ctx, "INE.ec2701", 3800.0, 1.0, Source::ARBITRAGE);
    ASSERT_EQ(r1.localids.size(), 1u);
    ASSERT_EQ(r2.localids.size(), 1u);
    EXPECT_TRUE(r3.rate_limited || r3.localids.empty())
        << "window_ms=0 不得让计数桶每次清零导致 limit=2 形同虚设";
}

TEST(P0MainRouterQuoter, GraceActiveWithDefaultZeroArgSoCloseoutDrainCallerCovered)
{
    OrderRouter router;
    P0MockCtx ctx;
    const uint64_t t0 = 1700000000000ULL;
    router.setNowMs(t0);
    auto r = router.submitBuy(&ctx, "INE.ec2701", 3800.0, 1.0, Source::CLOSEOUT);
    ASSERT_EQ(r.localids.size(), 1u);
    router.cancelAllBySource(&ctx, Source::CLOSEOUT);

    // CloseoutExecutor DRAIN 生产调用签名就是 getActiveCountBySource(src, 0)
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, 0), 1u)
        << "传 0 也必须启用内部同域宽限期计数 (修复原宽限期自上线未生效)";
    router.setNowMs(t0 + 1999);
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, 0), 1u);
    router.setNowMs(t0 + 2000);
    EXPECT_EQ(router.getActiveCountBySource(Source::CLOSEOUT, 0), 0u)
        << "过 2000ms 宽限上界后不再把 pending 计入活跃数";
}

TEST(P0MainRouterQuoter, QuoterSelfCancelIdsMarkedAndHookCountsFalse)
{
    UnifiedOrderTracker tracker;
    FutuQuoter quoter;
    QuoterConfig qc;
    qc.code = "CZCE.MA701";
    qc.num_levels = 1;
    qc.base_spread = 2.0;
    qc.tick_size = 1.0;
    qc.base_qty = 5.0;
    qc.min_valid_qty = 1.0;
    qc.obligation_level = 0;
    qc.price_protection = false;
    qc.use_bilateral_quote = false;
    quoter.init(qc);
    quoter.setOrderTracker(&tracker);

    int hook_calls = 0;
    quoter.setCancelRequestHook([&]() { ++hook_calls; });

    P0MockCtx ctx;
    ctx.cancel_ret = true;
    FutuQuoter::QuoteRequest req{};
    req.mid = 1000.0;
    req.l0_bid_price = 999.0;
    req.l0_ask_price = 1001.0;
    req.now = 1000000;
    req.upper_limit = 2000.0;
    req.lower_limit = 500.0;
    req.best_bid = 999.0;
    req.best_ask = 1001.0;
    quoter.refreshQuotes(&ctx, req);
    ASSERT_GT(ctx.buy_calls + ctx.sell_calls, 0) << "refreshQuotes 必须先真实挂出 MM 单";
    ASSERT_FALSE(ctx.buy_codes.empty() && ctx.sell_codes.empty());

    quoter.cancelAll(&ctx);
    ASSERT_GT(ctx.cancel_calls, 0) << "cancelAll 应对在挂 MM 单发出撤单";
    for (uint32_t cid : ctx.cancel_ids) {
        EXPECT_TRUE(quoter.isSelfCancelledId(cid)) << "Quoter 主动撤的 localid 必须被标记为自撤";
    }
    EXPECT_FALSE(quoter.isSelfCancelledId(424242)) << "非自撤 localid 不误标";

    // 另起一个新 quoter 测同步 false 撤单也触发请求 hook (避免前一个 quoter 单已 pending_cancel 被去重跳过发撤)
    UnifiedOrderTracker tracker2;
    FutuQuoter quoter2;
    quoter2.init(qc);
    quoter2.setOrderTracker(&tracker2);
    int hook2_calls = 0;
    quoter2.setCancelRequestHook([&]() { ++hook2_calls; });
    P0MockCtx ctx2;
    ctx2.cancel_ret = true;
    quoter2.refreshQuotes(&ctx2, req);
    ASSERT_GT(ctx2.buy_calls + ctx2.sell_calls, 0);
    ctx2.cancel_ret = false;
    quoter2.cancelAll(&ctx2);
    ASSERT_GT(ctx2.cancel_calls, 0);
    EXPECT_EQ(hook2_calls, ctx2.cancel_calls)
        << "Quoter 撤单 hook 必须对每次实际发出的 stra_cancel 调用计数 (含同步 false)";
}

TEST(P0MainCoordinator, TimerEntryRunsCancelMaintenanceWithoutTicks)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.pending_cancel_timeout_ms = 100;
    tcfg.cancel_max_retries = 5;
    tcfg.max_age_ms = 600000;
    tracker.setConfig(tcfg);

    FutuRiskMonitor rm;
    OrderRouter router;
    TradingState ts;
    StrategyCoordinator coord;

    CoordinatorConfig ccfg;
    ccfg.use_market_making = true;
    ccfg.requote_after_fill_min_interval_ms = 500;
    coord.setConfig(ccfg);

    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
    ApplicationDeps deps;
    deps.order_tracker = &tracker;
    deps.risk_monitor = &rm;
    deps.order_router = &router;
    deps.router = &router;
    deps.trading_state = &ts;
    deps.quoters = &quoters;
    deps.cfg = &ccfg;
    coord.wireDeps(deps);

    const std::string code = "INE.ec2701";
    const uint32_t lid = 880001;
    const uint64_t t0 = 1700000000000ULL;
    router.setNowMs(t0);
    tracker.trackMMOrder(lid, 0, code, 3800.0, 5.0, 3800.0, t0, true);
    ASSERT_TRUE(tracker.tryMarkPendingCancel(lid, CancelReason::TIMEOUT, t0)); // setPendingCancel 写入 cancel_time=t0

    // 无任何后续 tick 直接调 timer 入口 (模拟行情断供 >1s): 传入当前业务时间超过超时阈值, 应发出超时重撤。
    P0MockCtx ctx;
    ctx.cancel_ret = true;
    coord.onCloseoutTimer(&ctx, t0 + 10000);
    EXPECT_GE(ctx.cancelCountFor(lid), 1)
        << "timer 入口必须真实推进 processCancelMaintenance 超时撤单重发 (无 tick 也不冻结)";
}

TEST(P0MainTradingState, ErrorOriginRateGuardedFromMarketToxicityAndResumable)
{
    TradingState ts;
    EXPECT_TRUE(ts.setQuotingPhaseWithErrorOrigin(QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_RATE));
    ASSERT_EQ(ts.qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE);

    // TOXICITY / MARKET 不得覆盖 ERROR 退避
    EXPECT_FALSE(ts.setQuotingPhase(QuotingPhase::TOXICITY));
    EXPECT_FALSE(ts.setQuotingPhase(QuotingPhase::MARKET));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE);

    // 自身受控恢复可回 NORMAL 并清来源
    EXPECT_TRUE(ts.tryResumeFrom(QuotingPhase::ERROR));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);

    // 拒单来源 origin=1 且可被 RISK_HALTED 升级
    EXPECT_TRUE(ts.setQuotingPhaseWithErrorOrigin(QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_REJECT));
    EXPECT_TRUE(ts.setQuotingPhase(QuotingPhase::RISK_HALTED));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::RISK_HALTED);
}

TEST(P0MainRateWindowClock, ReplayModePrunesOnReplayTimeAdvanceDespiteFrozenWallClock)
{
    FutuRiskMonitor rm;
    rm.setRateWindowReplayClock(true); // 回测 replay 模式
    RateLimits rl = rm.getRateLimits();
    rl.max_orders_per_sec = 5;
    rl.max_cancels_per_sec = 5;
    rl.max_trades_per_sec = 5;
    rm.setRateLimits(rl);

    const uint64_t t0 = 1700000000000ULL; // 回放 epoch ms
    rm.setCurrentTime(t0);
    rm.recordOrders(5);
    EXPECT_FALSE(rm.checkRateLimits()) << "窗口内 5 笔达到 limit=5 应立即限速";

    // 真实墙钟 steadyNowMs 在这里几乎没走 (远不足 1s), 但回放业务时钟推进 2s → 必须 prune 并恢复!
    rm.setCurrentTime(t0 + 2000);
    EXPECT_TRUE(rm.checkRateLimits())
        << "回测模式下推进 _current_time 2s 必须 prune 滑窗 (修复真实 steady 在快速 replay 下整场不 prune 锁死全天报价)";
    rm.recordOrders(5);
    EXPECT_FALSE(rm.checkRateLimits()) << "新回放窗口内再次灌满 5 笔仍应重新触发限速 (非永久放行)";
}

TEST(P0MainRateWindowClock, LiveDefaultUsesSteadyAndExplicitTestClockAlwaysWins)
{
    // 1) 默认非回测且未注入 _clock_fn: 推进 _current_time 不会 prune steady 滑窗 (实盘 tick 冻结语义)
    FutuRiskMonitor live_rm;
    EXPECT_FALSE(live_rm.rateWindowReplayClock());
    RateLimits rl = live_rm.getRateLimits();
    rl.max_orders_per_sec = 3;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    live_rm.setRateLimits(rl);
    live_rm.setCurrentTime(1000000);
    live_rm.recordOrders(3);
    live_rm.setCurrentTime(1000000 + 60000); // 业务时间前进 60s, 但真实 steady 未动
    EXPECT_FALSE(live_rm.checkRateLimits())
        << "实盘模式滑窗只认 steadyNowMs, 业务时间跳变 60s 不得误清空真实 1s 速率窗口";

    // 2) 即便开了 replay 旗标, 显式 setMonotonicClockForTest 注入仍优先 (保证测试接缝确定性)
    FutuRiskMonitor rm;
    rm.setRateWindowReplayClock(true);
    uint64_t fake_mono = 500000;
    rm.setMonotonicClockForTest([&]() { return fake_mono; });
    rm.setRateLimits(rl);
    rm.setCurrentTime(1000000);
    rm.recordOrders(3);
    rm.setCurrentTime(1000000 + 60000); // 回放业务时间走 60s
    EXPECT_FALSE(rm.checkRateLimits()) << "注入 _clock_fn 时滑窗只跟注入时钟, 不跟 _current_time";
    fake_mono += 1500; // 注入单调时钟走 1.5s
    EXPECT_TRUE(rm.checkRateLimits()) << "注入 _clock_fn 推进 1.5s 后滑窗必须 prune";
}
