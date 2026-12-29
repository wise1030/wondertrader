/*!
 * \file test_b_group_safety_guards.cpp
 * \brief B 组上线前安全修复回归测试（B-1 套利队列硬门禁、B-3 GLFT runaway 与上限解耦、
 *        B-4 锁板/单边盘口与 _price_stale 撤 MM 残留、B-7 zombie 定向 localid 撤单不扫非 MM 单）。
 *
 * 全部通过公共 API + 显式非虚测试钩子驱动真实生产类，确定性时钟不真睡；
 * 其中关键门禁断言在旧逻辑（门禁缺失/旧 stra_cancel_all/旧 runaway 重叠）下必失败。
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../WtFutuCore/arb/ArbExecutionBridge.h"
#include "../WtFutuCore/arb/AsyncArbitrageExecutor.h"
#include "../WtFutuCore/core/ApplicationDeps.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/core/FutuRuntimeOps.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/core/TradingState.h"
#include "../WtFutuCore/core/UftFutuMmStrategy.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSDataDef.hpp"

using namespace futu;

namespace
{

class BGroupMockCtx : public wtp::IUftStraCtx
{
public:
    BGroupMockCtx() : wtp::IUftStraCtx("b_group_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261229; }
    uint32_t stra_get_time() override { return 1000; } // HHMM 10:00 交易时段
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
        const uint32_t id = next_id++;
        placed_ids.push_back(id);
        buy_ids.push_back(id);
        buy_codes.push_back(code ? code : "");
        buy_prices.push_back(price);
        buy_qtys.push_back(qty);
        return {id};
    }

    wtp::OrderIDs stra_sell(const char* code, double price, double qty, int = 0) override
    {
        ++sell_calls;
        const uint32_t id = next_id++;
        placed_ids.push_back(id);
        sell_ids.push_back(id);
        sell_codes.push_back(code ? code : "");
        sell_prices.push_back(price);
        sell_qtys.push_back(qty);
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
    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char*) override { return 0.0; }
    double stra_get_local_closeprofit(const char*) override { return 0.0; }
    double stra_get_local_posprofit(const char*) override { return 0.0; }
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    int cancelCountFor(uint32_t lid) const
    {
        return static_cast<int>(std::count(cancel_ids.begin(), cancel_ids.end(), lid));
    }

    uint32_t next_id = 900001;
    bool cancel_ret = true;
    int cancel_calls = 0;
    int cancel_all_calls = 0;
    int buy_calls = 0;
    int sell_calls = 0;
    std::vector<uint32_t> cancel_ids;
    std::vector<std::string> cancel_all_codes;
    std::vector<uint32_t> placed_ids;
    std::vector<uint32_t> buy_ids;
    std::vector<uint32_t> sell_ids;
    std::vector<std::string> buy_codes;
    std::vector<std::string> sell_codes;
    std::vector<double> buy_prices;
    std::vector<double> sell_prices;
    std::vector<double> buy_qtys;
    std::vector<double> sell_qtys;
};

wtp::WTSTickData* makeBGroupTick(const std::string& code, double price, double bid, double ask,
                                uint32_t actiontime = 100000000, uint32_t date = 20261229)
{
    wtp::WTSTickStruct ts{};
    std::strncpy(ts.code, code.c_str(), sizeof(ts.code) - 1);
    ts.action_date = date;
    ts.action_time = actiontime;
    ts.price = price;
    ts.bid_prices[0] = bid;
    ts.ask_prices[0] = ask;
    ts.bid_qty[0] = 100;
    ts.ask_qty[0] = 100;
    ts.upper_limit = price * 1.1 + 100.0;
    ts.lower_limit = price * 0.9 > 0 ? price * 0.9 : 1.0;
    return wtp::WTSTickData::create(ts);
}

struct ArbBridgeRig
{
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    UnifiedOrderTracker tracker;
    AsyncArbitrageExecutor exec;
    ArbExecutionBridge bridge;
    BGroupMockCtx ctx;

    ArbBridgeRig()
    {
        pf.addContract("INE.ec2701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
        router.setNowMs(1'700'000'000'000ULL);

        ApplicationDeps deps;
        deps.portfolio = &pf;
        deps.risk_monitor = &rm;
        deps.trading_state = &ts;
        deps.order_router = &router;
        deps.router = &router;
        deps.async_arb = &exec;
        deps.arb_executor = &exec;
        deps.order_tracker = &tracker;
        deps.use_spread_arbitrage = true;
        bridge.setDeps(deps);
    }

    void enqueueOpen(const std::string& pair_id, const std::string& code, bool is_buy, double price, double qty)
    {
        ArbOrderRequest r;
        r.pair_id = pair_id;
        r.code = code;
        r.is_buy = is_buy;
        r.price = price;
        r.qty = qty;
        r.order_flag = 1; // FAK
        r.is_close = false;
        ASSERT_TRUE(exec.enqueueOrderRequest(r));
    }
};

std::unique_ptr<FutuQuoter> makeLiveMMQuoter(UnifiedOrderTracker* tracker, const std::string& code, BGroupMockCtx* ctx,
                                            std::vector<uint32_t>& out_mm_lids)
{
    QuoterConfig qc;
    qc.code = code;
    qc.base_spread = 4.0;
    qc.tick_size = 1.0;
    qc.base_qty = 5.0;
    qc.min_valid_qty = 1.0;
    qc.price_protection = false;
    qc.protect_ticks = 1.0;
    qc.quote_mode = QuoteMode::B1;
    qc.obligation_min_qty = 1.0;
    qc.obligation_max_spread_ticks = 20.0;

    auto q = std::make_unique<FutuQuoter>();
    q->init(qc);
    if (tracker)
        q->setOrderTracker(tracker);

    FutuQuoter::QuoteRequest req{};
    req.mid = 1000.0;
    req.l0_bid_price = 999.0;
    req.l0_ask_price = 1001.0;
    req.now = 1000000;
    req.upper_limit = 2000.0;
    req.lower_limit = 500.0;
    req.best_bid = 999.0;
    req.best_ask = 1001.0;
    const int buy0 = ctx->buy_calls;
    const int sell0 = ctx->sell_calls;
    q->refreshQuotes(ctx, req);
    for (int i = buy0; i < ctx->buy_calls; ++i)
        out_mm_lids.push_back(ctx->buy_ids[static_cast<size_t>(i)]);
    for (int i = sell0; i < ctx->sell_calls; ++i)
        out_mm_lids.push_back(ctx->sell_ids[static_cast<size_t>(i)]);
    return q;
}

} // namespace

//==============================================================================
// B-1: 异步套利队列风控相位 / enabled / 时段 / 年龄硬门禁与防积压重放
//==============================================================================

TEST(B1ArbQueueGate, RiskHaltBlocksOpenDrainsQueueAndNeverReplaysOnResume)
{
    ArbBridgeRig r;
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);

    r.enqueueOpen("P_HALT", "INE.ec2701", true, 100.0, 2.0);
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
    t->release();

    EXPECT_EQ(r.ctx.buy_calls, 0) << "RISK_HALTED 下套利队列中的开仓请求仍被发出";
    EXPECT_EQ(r.exec.ordersPending(), 0u) << "门禁拦截后队列未清空（冻结留存隐患）";
    EXPECT_GE(r.bridge.gateDroppedOrders(), 1u);

    // 恢复 NORMAL 后绝不应重放之前被拦截的陈旧请求
    r.ts.setQuotingPhase(QuotingPhase::NORMAL);
    wtp::WTSTickData* t2 = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t2, 1'001'000ULL);
    t2->release();
    EXPECT_EQ(r.ctx.buy_calls, 0) << "恢复 NORMAL 后重放了风控期积存的旧开仓请求";

    // 对照：恢复后新入队的请求在正常相位下可正常发出（门禁不误杀正常套利）
    r.enqueueOpen("P_OK", "INE.ec2701", true, 100.0, 2.0);
    wtp::WTSTickData* t3 = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t3, 1'002'000ULL);
    t3->release();
    EXPECT_EQ(r.ctx.buy_calls, 1) << "恢复正常相位后新套利信号未能正常执行";
}

TEST(B1ArbQueueGate, MarketPhaseToxicityAndErrorAlsoBlockOpen)
{
    ArbBridgeRig r;
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    int idx = 0;
    for (QuotingPhase qp : {QuotingPhase::MARKET, QuotingPhase::TOXICITY, QuotingPhase::ERROR}) {
        r.ts.setQuotingPhase(qp);
        r.enqueueOpen("P_PH_" + std::to_string(idx++), "INE.ec2701", true, 100.0, 2.0);
        r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
        EXPECT_EQ(r.exec.ordersPending(), 0u);
    }
    t->release();
    EXPECT_EQ(r.ctx.buy_calls, 0) << "MARKET/TOXICITY/ERROR 风控相位下仍发出了套利开仓单";
}

TEST(B1ArbQueueGate, ExecutorDisabledClearsOpenQueue)
{
    ArbBridgeRig r;
    r.exec.setEnabled(false);
    r.enqueueOpen("P_DIS", "INE.ec2701", true, 100.0, 2.0);

    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
    t->release();

    EXPECT_EQ(r.ctx.buy_calls, 0) << "async_arb->setEnabled(false) 后队列里残余开仓单仍被发出";
    EXPECT_EQ(r.exec.ordersPending(), 0u);
}

TEST(B1ArbQueueGate, NonTradingSessionHookBlocksOpenOnly)
{
    ArbBridgeRig r;
    bool session_ok = false;
    ApplicationDeps deps;
    // 重新 setDeps 附加时段回调
    deps.portfolio = &r.pf;
    deps.risk_monitor = &r.rm;
    deps.trading_state = &r.ts;
    deps.order_router = &r.router;
    deps.router = &r.router;
    deps.async_arb = &r.exec;
    deps.order_tracker = &r.tracker;
    deps.use_spread_arbitrage = true;
    deps.arb_order_session_allowed = [&session_ok](wtp::IUftStraCtx*, const std::string&) { return session_ok; };
    r.bridge.setDeps(deps);

    r.enqueueOpen("P_SESS_OFF", "INE.ec2701", true, 100.0, 2.0);
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0, 225800000); // 22:58 非时段
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
    EXPECT_EQ(r.ctx.buy_calls, 0) << "非交易时段回调拒绝时仍发出了套利开仓单";
    EXPECT_EQ(r.exec.ordersPending(), 0u);

    // 时段恢复后旧单不重放，新单可发
    session_ok = true;
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'001'000ULL);
    EXPECT_EQ(r.ctx.buy_calls, 0) << "非交易时段积存单在时段恢复后被重放";

    r.enqueueOpen("P_SESS_ON", "INE.ec2701", true, 100.0, 2.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'002'000ULL);
    t->release();
    EXPECT_EQ(r.ctx.buy_calls, 1);
}

TEST(B1ArbQueueGate, StaleQueueResidencyAgeDroppedAndClockRegressFailClosed)
{
    ArbBridgeRig r;
    uint64_t fake_now_ms = 100'000ULL;
    r.exec.setOrderAgeClockForTest([&]() { return fake_now_ms; });
    r.bridge.setMaxOrderAgeMs(3000);

    // 1) 入队后驻留 3.5s（> 3000ms）才消费 → 超龄拦截
    r.enqueueOpen("P_AGE_1", "INE.ec2701", true, 100.0, 2.0);
    fake_now_ms += 3500;
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
    EXPECT_EQ(r.ctx.buy_calls, 0) << "队列驻留超过年龄上限的陈旧开仓请求仍被发出";
    EXPECT_EQ(r.exec.ordersPending(), 0u);

    // 2) 边界内（恰好等于 3000ms）不算超龄 → 放行
    r.enqueueOpen("P_AGE_EDGE", "INE.ec2701", true, 100.0, 2.0);
    fake_now_ms += 3000;
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'001'000ULL);
    EXPECT_EQ(r.ctx.buy_calls, 1) << "年龄未超上限的正常请求被误杀";

    // 3) 时钟回拨（now < enqueue_ms）→ fail-closed 拦截开仓
    const uint64_t enq_base = fake_now_ms;
    r.enqueueOpen("P_AGE_REG", "INE.ec2701", true, 101.0, 2.0);
    fake_now_ms = enq_base - 50;
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'002'000ULL);
    EXPECT_EQ(r.ctx.buy_calls, 1) << "时钟回拨异常下陈旧/时间不可信开仓单仍被发出";
    t->release();
}

TEST(B1ArbQueueGate, PureCloseEscapeNeverBlockedByRiskPhaseOrAge)
{
    ArbBridgeRig r;
    // 持有多头 10 手，构造卖出平仓 2 手（is_close=true）
    r.pf.onPositionUpdate("INE.ec2701", 10.0);
    uint64_t fake_now_ms = 50'000ULL;
    r.exec.setOrderAgeClockForTest([&]() { return fake_now_ms; });
    r.bridge.setMaxOrderAgeMs(3000);

    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
    ArbOrderRequest creq;
    creq.pair_id = "P_CLOSE_ESCAPE";
    creq.code = "INE.ec2701";
    creq.is_buy = false; // 卖平多仓
    creq.price = 99.0;
    creq.qty = 2.0;
    creq.order_flag = 1;
    creq.is_close = true;
    ASSERT_TRUE(r.exec.enqueueOrderRequest(creq));

    // 入队后不仅相位是 RISK_HALTED，驻留年龄也已达 60s —— 纯平仓逃生绝不被卡死
    fake_now_ms += 60'000ULL;
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'000'000ULL);
    t->release();

    EXPECT_EQ(r.ctx.sell_calls, 1) << "纯平仓逃生单被风控相位或年龄门禁卡死（违反逃生红线！）";
    EXPECT_EQ(r.exec.ordersPending(), 0u);
}

TEST(B1ArbQueueGate, DrainQueueOnlyPreventsFreezeDuringOuterSkipWindows)
{
    ArbBridgeRig r;
    // 模拟外层 closeout / 小节休市 / 启动中止跳过窗口：策略每拍调 drainQueueOnly
    r.enqueueOpen("P_SKIP", "INE.ec2701", true, 100.0, 2.0);
    r.bridge.drainQueueOnly(&r.ctx, 1'000'000ULL);
    EXPECT_EQ(r.exec.ordersPending(), 0u);
    EXPECT_EQ(r.ctx.buy_calls, 0);

    // 跳过后恢复：正常 onTick 不得重放跳过窗口内的请求
    wtp::WTSTickData* t = makeBGroupTick("INE.ec2701", 100.0, 99.0, 101.0);
    r.bridge.onTick(&r.ctx, "INE.ec2701", t, 1'010'000ULL);
    t->release();
    EXPECT_EQ(r.ctx.buy_calls, 0);

    // 同时验证 closeout flattening 期 onTick 路径：队列清空且不发任何单
    r.enqueueOpen("P_CO_FLAT", "INE.ec2701", true, 100.0, 2.0);
    // 直接触发 closeout flattening 状态需要完整状态机，此处通过 drainQueueOnly 验证核心不变量：
    r.bridge.drainQueueOnly(&r.ctx, 1'020'000ULL);
    EXPECT_EQ(r.exec.ordersPending(), 0u);
}

//==============================================================================
// B-3: GLFT runaway 停报与 maxSpreadMult clamp 解耦
//==============================================================================

TEST(B3SpreadRunaway, NormalWidthInside27To30BandDoesNotSelfPause)
{
    // 参数精确配比: base_spread=10, depth_adj=1.0 (no_depth_spread_mult=1.0, 无深度量), phi=1.0, vol_scale=20, vol_scale_pct=50
    // spread_ticks = 10 + 1.0*(vol_pct/50)*20 = 10 + 0.4*vol_pct → 需求乘子 = spread_ticks/10 = 1.0 + vol_pct/25.0
    // 故 vol_pct=42.5/45/50 精确对应需求乘子 2.7 / 2.8 / 3.0，全部落在旧逻辑 [2.7,3.0] 自停陷阱区间内。
    for (double vol_pct : {42.5, 45.0, 50.0}) {
        SpreadOptimizer opt("INE.ec2701");
        GLFTParams gp;
        gp.base_spread = 10.0;
        gp.tick_size = 0.5;
        gp.phi = 1.0;
        gp.vol_scale = 20.0;
        gp.vol_percentile_scale = 50.0;
        gp.no_depth_spread_mult = 1.0;
        gp.min_spread_mult = 1.0;
        gp.max_spread_mult = 3.0;
        gp.pause_spread_mult_ratio = 0.9; // 默认旧 yaml 值
        gp.low_confidence_threshold = 0.0;
        opt.setParams(gp);

        SignalContext ctx;
        ctx.alpha.valid = true;
        ctx.alpha.confidence = 0.8;
        ctx.alpha.alpha = 0.0;
        ctx.bid_depth = 0;
        ctx.ask_depth = 0;
        ctx.volatility.valid = true;
        ctx.volatility.vol_percentile = vol_pct;

        const double expected_mult = 1.0 + vol_pct / 25.0;
        for (int i = 0; i < 10; ++i)
            opt.computeOptimalQuote(1000.0, 0.0, ctx, 1.0, nullptr);
        const GLFTResult res = opt.computeOptimalQuote(1000.0, 0.0, ctx, 1.0, nullptr);
        EXPECT_NEAR(res.spread_mult, expected_mult, 1e-9) << "vol_pct=" << vol_pct;
        EXPECT_NEAR(res.base_spread, gp.base_spread * expected_mult, 1e-9);
        EXPECT_FALSE(res.pause_quoting)
            << "正常保护性加宽落入 [2.7,3.0]（需求=" << expected_mult << " 倍）时误触 runaway 自停报";
        EXPECT_LT(res.bid_price, res.ask_price);
        // computeBaseSpread 单参调用仍保持原 clamp 口径不变
        EXPECT_NEAR(opt.computeBaseSpread(ctx), gp.base_spread * std::min(3.0, expected_mult), 1e-9);
    }
}

TEST(B3SpreadRunaway, TrueRunawayBeyondMaxMultStillPausesAndCustomRatioWorks)
{
    GLFTParams gp;
    gp.base_spread = 10.0;
    gp.tick_size = 0.5;
    gp.phi = 1.0;
    gp.vol_scale = 20.0;
    gp.vol_percentile_scale = 50.0;
    gp.no_depth_spread_mult = 1.0;
    gp.min_spread_mult = 1.0;
    gp.max_spread_mult = 3.0;
    gp.pause_spread_mult_ratio = 0.9;
    gp.low_confidence_threshold = 0.0;

    auto runWith = [&](const GLFTParams& p, double vol_pct) {
        SpreadOptimizer opt("INE.ec2701");
        opt.setParams(p);
        SignalContext ctx;
        ctx.alpha.valid = true;
        ctx.alpha.confidence = 0.9;
        ctx.alpha.alpha = 0.0;
        ctx.volatility.valid = true;
        ctx.volatility.vol_percentile = vol_pct;
        for (int i = 0; i < 5; ++i)
            opt.computeOptimalQuote(1000.0, 0.0, ctx, 1.0, nullptr);
        return opt.computeOptimalQuote(1000.0, 0.0, ctx, 1.0, nullptr);
    };

    // 1) 需求乘子 = 3.4 (> 3.0 上限) → 真 runaway 停报，报价宽度仍被 clamp 到 max
    const GLFTResult r34 = runWith(gp, 60.0); // 1 + 60/25 = 3.4
    EXPECT_NEAR(r34.spread_mult, 3.0, 1e-9);   // 输出宽度 clamp 在 3.0
    EXPECT_TRUE(r34.pause_quoting) << "未封顶需求乘子 3.4 突破 maxSpreadMult=3.0 时 runaway 未停报";

    // 2) 需求 5.0 → runaway 停报
    EXPECT_TRUE(runWith(gp, 100.0).pause_quoting);

    // 3) 显式 ratio=1.5（阈值 max*1.5=4.5）：需求 4.2 倍未达缓冲线不停，但同样输入在默认 ratio=0.9(有效1.0) 下因 >3.0 停
    GLFTParams gp15 = gp;
    gp15.pause_spread_mult_ratio = 1.5;
    EXPECT_FALSE(runWith(gp15, 80.0).pause_quoting) << "ratio=1.5 时需求 4.2 (<4.5 缓冲线) 不应停报";
    EXPECT_TRUE(runWith(gp, 80.0).pause_quoting) << "对照：默认阈值下需求 4.2 (>3.0) 应停报";
    EXPECT_TRUE(runWith(gp15, 90.0).pause_quoting) << "ratio=1.5 时需求 4.6 (>4.5 缓冲线) 应停报";

    // 4) ratio<1（如 0.5）兼容归一为 1.0：需求 2.6 (<3.0) 不再触发旧的 0.5*max 自停
    GLFTParams gp_half = gp;
    gp_half.pause_spread_mult_ratio = 0.5;
    EXPECT_FALSE(runWith(gp_half, 40.0).pause_quoting); // 需求 1+40/25 = 2.6
}

//==============================================================================
// B-4: 锁板/单边盘口 preCheck 与 _price_stale tick/timer 撤 MM 存量且不碰平仓逃生单
//==============================================================================

TEST(B4LockedBookAndStalePrice, PreCheckOneSidedCancelsMMResidualAndSparesCloseoutOrders)
{
    const std::string code = "INE.ec2701";
    UnifiedOrderTracker tracker;
    FutuRiskMonitor rm;
    OrderRouter router;
    TradingState ts;
    StrategyCoordinator coord;

    CoordinatorConfig ccfg;
    ccfg.use_market_making = true;
    ccfg.section_break_seconds_before = 0; // 关闭小节休市干扰
    ccfg.bilateral_stats_log_interval_sec = 0;
    ccfg.closeout_minutes_before = 5;
    ccfg.close_time = 150000;
    coord.setConfig(ccfg);

    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
    BGroupMockCtx ctx;
    std::vector<uint32_t> mm_lids;
    quoters[code] = makeLiveMMQuoter(&tracker, code, &ctx, mm_lids);
    ASSERT_GE(mm_lids.size(), 1u) << "测试前提：quoter 必须真实挂出 MM 单";

    // 同合约挂一笔 Source::CLOSEOUT 平仓单（模拟强平/收盘逃生链在途单）
    router.setNowMs(1'000'000);
    auto cr = router.submitSell(&ctx, code.c_str(), 998.0, 1.0, Source::CLOSEOUT, 1);
    ASSERT_FALSE(cr.localids.empty());
    const uint32_t close_lid = cr.localids[0];
    ASSERT_GT(ctx.cancelCountFor(close_lid), 0 - 1);
    EXPECT_EQ(ctx.cancelCountFor(close_lid), 0);

    ApplicationDeps deps;
    deps.portfolio = nullptr;
    deps.order_tracker = &tracker;
    deps.risk_monitor = &rm;
    deps.order_router = &router;
    deps.router = &router;
    deps.trading_state = &ts;
    deps.quoters = &quoters;
    deps.cfg = &ccfg;
    coord.wireDeps(deps);

    // 锁跌停板：bid=0, ask=低价, last=跌停价
    wtp::WTSTickData* t_lock = makeBGroupTick(code, 900.0, 0.0, 900.0);
    {
        wtp::WTSTickStruct& s = t_lock->getTickStruct();
        s.upper_limit = 1100.0;
        s.lower_limit = 900.0;
        s.price = 900.0;
    }
    const std::map<uint32_t, int> mm_before = [&]() {
        std::map<uint32_t, int> m;
        for (uint32_t id : mm_lids) m[id] = ctx.cancelCountFor(id);
        return m;
    }();
    const int close_cancel_before = ctx.cancelCountFor(close_lid);
    const int cancel_all_before = ctx.cancel_all_calls;

    coord.processTick(&ctx, code.c_str(), t_lock, 1'000'100ULL);
    t_lock->release();

    for (uint32_t id : mm_lids) {
        EXPECT_GT(ctx.cancelCountFor(id), mm_before.at(id))
            << "锁板单边盘口早退未撤本合约 MM 存量挂单 localid=" << id;
    }
    EXPECT_EQ(ctx.cancelCountFor(close_lid), close_cancel_before)
        << "锁板 MM 撤单误伤了同 ctx 的 Source::CLOSEOUT 平仓逃生单";
    EXPECT_EQ(ctx.cancel_all_calls, cancel_all_before) << "不应使用账户/ctx 级 stra_cancel_all";
}

TEST(B4LockedBookAndStalePrice, PreCheckAskZeroAndNonFiniteAlsoCancelMMResidual)
{
    for (int scenario = 0; scenario < 2; ++scenario) {
        const std::string code = "INE.ec2701";
        UnifiedOrderTracker tracker;
        FutuRiskMonitor rm;
        OrderRouter router;
        TradingState ts;
        StrategyCoordinator coord;

        CoordinatorConfig ccfg;
        ccfg.use_market_making = true;
        ccfg.section_break_seconds_before = 0;
        ccfg.bilateral_stats_log_interval_sec = 0;
        coord.setConfig(ccfg);

        wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
        BGroupMockCtx ctx;
        std::vector<uint32_t> mm_lids;
        quoters[code] = makeLiveMMQuoter(&tracker, code, &ctx, mm_lids);
        ASSERT_GE(mm_lids.size(), 1u);

        ApplicationDeps deps;
        deps.order_tracker = &tracker;
        deps.risk_monitor = &rm;
        deps.order_router = &router;
        deps.router = &router;
        deps.trading_state = &ts;
        deps.quoters = &quoters;
        deps.cfg = &ccfg;
        coord.wireDeps(deps);

        wtp::WTSTickData* t = (scenario == 0)
                                  ? makeBGroupTick(code, 900.0, 895.0, 0.0) // 涨停单边（ask=0）
                                  : makeBGroupTick(code, 900.0, std::numeric_limits<double>::quiet_NaN(), 901.0);
        std::map<uint32_t, int> before;
        for (uint32_t id : mm_lids) before[id] = ctx.cancelCountFor(id);
        coord.processTick(&ctx, code.c_str(), t, 1'000'100ULL);
        t->release();

        for (uint32_t id : mm_lids) {
            EXPECT_GT(ctx.cancelCountFor(id), before[id])
                << "scenario=" << scenario << " 单边/非有限盘口未撤 MM 存量 id=" << id;
        }
    }
}

TEST(B4LockedBookAndStalePrice, PriceStaleTimerPathCancelsMMOnlyAndRecoversCleanly)
{
    const std::string code = "INE.ec2701";
    UftFutuMmStrategy s("b4_stale_price_ut");
    s.testSetPriceStaleForTest(true);
    ASSERT_TRUE(s.testIsPriceStaleForTest());

    UnifiedOrderTracker tracker;
    BGroupMockCtx ctx;
    std::vector<uint32_t> mm_lids;
    s.testQuotersForTest()[code] = makeLiveMMQuoter(&tracker, code, &ctx, mm_lids);
    ASSERT_GE(mm_lids.size(), 1u);

    // _price_stale=true 时 timer 路径（行情断流心跳）必须撤 MM 存量
    FutuRuntimeOps::onCloseoutTimer(s, &ctx);
    for (uint32_t id : mm_lids) {
        EXPECT_GE(ctx.cancelCountFor(id), 1)
            << "_price_stale=true 期间 timer 兜底未撤 MM 存量挂单 id=" << id;
    }

    // 有效价格恢复后 _price_stale=false，用全新 tracker/新挂单验证 timer 不再触发撤单
    s.testQuotersForTest().clear();
    s.testSetPriceStaleForTest(false);
    UnifiedOrderTracker tracker2;
    std::vector<uint32_t> mm_lids_fresh;
    s.testQuotersForTest()[code] = makeLiveMMQuoter(&tracker2, code, &ctx, mm_lids_fresh);
    ASSERT_GE(mm_lids_fresh.size(), 1u);
    const int c_before = ctx.cancel_calls;
    FutuRuntimeOps::onCloseoutTimer(s, &ctx);
    EXPECT_EQ(ctx.cancel_calls, c_before) << "_price_stale=false 正常状态下 timer 不应主动撤新挂单";
}

//==============================================================================
// B-7: zombie 撤单与温和重探定向 localid，不扫同 ctx 非 zombie / 非 MM 单
//==============================================================================

TEST(B7ZombieTargetedCancel, EscalationAndAllReprobesNeverSweepOtherOrders)
{
    const std::string code = "INE.ec2701";
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.pending_cancel_timeout_ms = 100;
    tcfg.cancel_max_retries = 1;
    tcfg.max_age_ms = 600000; // STALE 窗口放宽到 10min，普通 MM 对照单绝不触发 STALE 干扰计数
    tracker.setConfig(tcfg);

    FutuRiskMonitor rm;
    OrderRouter router;
    TradingState ts;
    StrategyCoordinator coord;

    CoordinatorConfig ccfg;
    ccfg.use_market_making = true;
    ccfg.modules.zombie_latch_max_hold_ms = 5000;
    ccfg.modules.zombie_latch_reprobe_ms = 1000;
    ccfg.modules.zombie_latch_telemetry_ms = 0;
    coord.setConfig(ccfg);

    uint64_t steady_ms = 1'000'000ULL;
    coord.setSteadyClockForTest([&]() { return steady_ms; });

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

    BGroupMockCtx ctx;
    router.setNowMs(1'000'000);

    const uint64_t t0 = 10'000ULL;
    // 1) 即将升级的 MM zombie 目标单
    const uint32_t z_lid = 710001;
    tracker.trackMMOrder(z_lid, 0, code, 3800.0, 5.0, 3800.0, t0 - 1000, true);
    tracker.markPendingCancel(z_lid, CancelReason::MANUAL, t0);
    // 2) 同合约正常活跃 MM 对照单（非 pending_cancel）
    const uint32_t mm_live_lid = 710002;
    tracker.trackMMOrder(mm_live_lid, 0, code, 3810.0, 5.0, 3800.0, t0, true);
    // 3) 同合约 tracker 中登记的 arb 非 MM 单
    const uint32_t arb_t_lid = 710003;
    tracker.trackArbOrder(arb_t_lid, code, 3800.0, 5.0, 3800.0, t0, true);
    // 4) 同合约 OrderRouter 中的 closeout 平仓单与 arb 开仓单（非 tracker MM zombie）
    auto rc = router.submitSell(&ctx, code.c_str(), 3790.0, 1.0, Source::CLOSEOUT, 1);
    ASSERT_FALSE(rc.localids.empty());
    const uint32_t close_lid = rc.localids[0];
    auto ra = router.submitBuy(&ctx, code.c_str(), 3795.0, 1.0, Source::ARBITRAGE, 0);
    ASSERT_FALSE(ra.localids.empty());
    const uint32_t router_arb_lid = ra.localids[0];

    const std::vector<uint32_t> protected_lids = {mm_live_lid, arb_t_lid, close_lid, router_arb_lid};

    // 驱动升级（第一次超时重试 #1，第二次升级 zombie 并触发首次兜底撤单）
    TickContext tc;
    tc.code = code;
    tc.mid = 3800.0;
    tc.tick_size = 1.0;
    tc.timestamp = t0 + 150;
    coord.processAutoCancel(&ctx, tc);
    tc.timestamp = t0 + 400;
    coord.processAutoCancel(&ctx, tc);

    ASSERT_TRUE(rm.isZombieHalted(code));
    EXPECT_EQ(ctx.cancel_all_calls, 0) << "zombie 升级不得调用 stra_cancel_all 扫同 ctx 全量单";
    EXPECT_GE(ctx.cancelCountFor(z_lid), 2) << "zombie 目标单应收到 retry #1 + 升级定向撤单";
    for (uint32_t id : protected_lids) {
        EXPECT_EQ(ctx.cancelCountFor(id), 0) << "zombie 升级误撤了非 zombie/非 MM 单 id=" << id;
    }

    // 阶段 2: maxHold 前按 reprobeMs=1s 正常重探 (推进 2s > 1s, 总 held < 5s)
    const int cz_after_esc = ctx.cancelCountFor(z_lid);
    steady_ms += 2000;
    tc.timestamp = t0 + 600;
    coord.processAutoCancel(&ctx, tc);
    EXPECT_GT(ctx.cancelCountFor(z_lid), cz_after_esc) << "maxHold 前正常重探未定向撤到 zombie localid";
    EXPECT_EQ(ctx.cancel_all_calls, 0);

    // 阶段 3: 进入 capped (>5s maxHold) 且推进超过 30s 温和重探间隔
    steady_ms += 40'000;
    tc.timestamp = t0 + 40'600;
    const int cz_before_gentle = ctx.cancelCountFor(z_lid);
    coord.processAutoCancel(&ctx, tc);
    EXPECT_GT(ctx.cancelCountFor(z_lid), cz_before_gentle) << "capped 30s 温和重探未定向撤到 zombie localid";

    EXPECT_EQ(ctx.cancel_all_calls, 0) << "全过程中不得出现任何 stra_cancel_all";
    for (uint32_t id : protected_lids) {
        EXPECT_EQ(ctx.cancelCountFor(id), 0) << "重探/温和重探误撤了非 zombie/非 MM 单 id=" << id;
    }
}

TEST(B7ZombieTargetedCancel, CancelAttemptsCountedEvenWhenStraCancelReturnsFalse)
{
    const std::string code = "INE.ec2701";
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg;
    tcfg.pending_cancel_timeout_ms = 100;
    tcfg.cancel_max_retries = 1;
    tcfg.max_age_ms = 600000;
    tracker.setConfig(tcfg);

    FutuRiskMonitor rm;
    OrderRouter router;
    TradingState ts;
    StrategyCoordinator coord;

    CoordinatorConfig ccfg;
    ccfg.use_market_making = true;
    ccfg.modules.zombie_latch_max_hold_ms = 60000; // 远大于测试窗口，停留非 capped 态
    ccfg.modules.zombie_latch_reprobe_ms = 1000;
    coord.setConfig(ccfg);

    uint64_t steady_ms = 2'000'000ULL;
    coord.setSteadyClockForTest([&]() { return steady_ms; });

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

    BGroupMockCtx ctx;
    ctx.cancel_ret = false; // 模拟柜台/引擎层同步返回 false（撤单未受理）

    const uint64_t t0 = 20'000ULL;
    const uint32_t z_lid = 720001;
    tracker.trackMMOrder(z_lid, 0, code, 3800.0, 5.0, 3800.0, t0 - 1000, true);
    tracker.markPendingCancel(z_lid, CancelReason::MANUAL, t0);

    TickContext tc;
    tc.code = code;
    tc.mid = 3800.0;
    tc.tick_size = 1.0;
    tc.timestamp = t0 + 150;
    coord.processAutoCancel(&ctx, tc);
    tc.timestamp = t0 + 400;
    coord.processAutoCancel(&ctx, tc);
    ASSERT_TRUE(rm.isZombieHalted(code));

    const int before_reprobe = ctx.cancelCountFor(z_lid);
    steady_ms += 2000;
    tc.timestamp = t0 + 600;
    coord.processAutoCancel(&ctx, tc);
    EXPECT_GT(ctx.cancelCountFor(z_lid), before_reprobe)
        << "stra_cancel 同步返回 false 后仍必须发起撤单尝试（含 false 计入口径）且不放弃重探";
    EXPECT_EQ(ctx.cancel_all_calls, 0);
}
