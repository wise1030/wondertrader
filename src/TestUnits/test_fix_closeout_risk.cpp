/*!
 * \file test_fix_closeout_risk.cpp
 * \brief Wave 1-R 风控监控/协调、Closeout 逐合约真平、强平收敛、组合日亏基准、arb 桥与日志修复回归测试
 *
 * 全部确定性时钟注入 (steadyNowMs 域) 或显式状态驱动, 不依赖外网/柜台/墙钟时区; 老版 gtest 不用 GTEST_SKIP。
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/risk/RiskCoordinator.h"
#include "../WtFutuCore/risk/RiskLiquidator.h"
#include "../WtFutuCore/risk/RiskResumeHelper.h"
#include "../WtFutuCore/closeout/CloseoutExecutor.h"
#include "../WtFutuCore/closeout/CloseoutOrchestrator.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/order/OrderIdUtils.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../WtFutuCore/quoting/QuotePolicyChain.h"
#include "../WtFutuCore/core/TradingState.h"
#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/risk/SideFillBreaker.h"
#include "../WtFutuCore/arb/SpreadArbitrageManager.h"
#include "../WtFutuCore/arb/SpreadRiskManager.h"
#include "../WtFutuCore/arb/AsyncArbitrageExecutor.h"
#include "../WtFutuCore/arb/ArbExecutionBridge.h"

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSDataDef.hpp"

using namespace futu;

namespace
{

struct ExitRecord
{
    std::string code;
    double price = 0;
    double qty = 0;
    bool isToday = false;
    int flag = 0;
    bool exit_long = true; // true = stra_exit_long (卖平多), false = stra_exit_short (买平空)
};

/// 记录 stra_exit_* 与 stra_buy/sell 的 IUftStraCtx mock (生产走 OrderRouter 后才调用 ctx)
class MockUftCtx : public wtp::IUftStraCtx
{
public:
    MockUftCtx() : wtp::IUftStraCtx("w1r_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return tdate; }
    uint32_t stra_get_time() override { return hms; }       // HHMM (如 1458, 2100)
    uint32_t stra_get_secs() override { return secs; }      // SSmmm

    bool stra_cancel(uint32_t localid) override
    {
        cancel_calls++;
        canceled_ids.push_back(localid);
        return true;
    }
    wtp::OrderIDs stra_cancel_all(const char*) override { return {}; }

    wtp::OrderIDs stra_buy(const char* code, double price, double qty, int flag = 0) override
    {
        buy_calls++;
        buy_qty_total += qty;
        buy_codes.push_back(code ? code : "");
        if (!buy_batches.empty()) {
            size_t idx = std::min(buy_batch_pos++, buy_batches.size() - 1);
            wtp::OrderIDs ids = buy_batches[idx];
            for (uint32_t id : ids) if (futu::isValidLocalId(id)) buy_ids.push_back(id);
            return ids;
        }
        uint32_t lid = next_localid++;
        buy_ids.push_back(lid);
        (void)price; (void)flag;
        return {lid};
    }

    wtp::OrderIDs stra_sell(const char* code, double price, double qty, int flag = 0) override
    {
        sell_calls++;
        sell_qty_total += qty;
        sell_codes.push_back(code ? code : "");
        uint32_t lid = next_localid++;
        sell_ids.push_back(lid);
        (void)price; (void)flag;
        return {lid};
    }

    uint32_t stra_enter_long(const char* code, double price, double qty, int flag = 0) override
    {
        buy_calls++;
        buy_qty_total += qty;
        buy_codes.push_back(code ? code : "");
        (void)price; (void)flag;
        return next_localid++;
    }

    uint32_t stra_enter_short(const char* code, double price, double qty, int flag = 0) override
    {
        sell_calls++;
        sell_qty_total += qty;
        sell_codes.push_back(code ? code : "");
        (void)price; (void)flag;
        return next_localid++;
    }

    uint32_t stra_exit_long(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        exit_calls.push_back({code ? code : "", price, qty, isToday, flag, true});
        uint32_t lid = nextExitId();
        last_exit_long_ids.push_back(lid);
        return lid;
    }

    uint32_t stra_exit_short(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        exit_calls.push_back({code ? code : "", price, qty, isToday, flag, false});
        uint32_t lid = nextExitId();
        last_exit_short_ids.push_back(lid);
        return lid;
    }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char* code) override
    {
        auto it = comms.find(code ? code : "");
        return it != comms.end() ? it->second : nullptr;
    }

    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char* code) override
    {
        auto it = last_ticks.find(code ? code : "");
        return it != last_ticks.end() ? it->second : nullptr;
    }

    double stra_get_position(const char* code, bool = false, int32_t = 3) override
    {
        auto it = local_pos.find(code ? code : "");
        return it != local_pos.end() ? it->second : 0.0;
    }
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char* code) override
    {
        auto it = local_pos.find(code ? code : "");
        return it != local_pos.end() ? it->second : 0.0;
    }
    double stra_get_price(const char* code) override { return ctx_price[code ? code : ""]; }
    double stra_get_undone(const char*) override { return undone_value; }

    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    uint32_t nextExitId()
    {
        if (exit_script_pos < exit_id_script.size())
            return exit_id_script[exit_script_pos++];
        if (exit_default_invalid)
            return exit_default_invalid_value;
        return next_localid++;
    }

    uint32_t tdate = 20261223;
    uint32_t hms = 1458;     // HHMM
    uint32_t secs = 0;       // SSmmm
    uint32_t next_localid = 5000;
    int cancel_calls = 0;
    std::vector<uint32_t> canceled_ids;

    int buy_calls = 0;
    int sell_calls = 0;
    double buy_qty_total = 0;
    double sell_qty_total = 0;
    std::vector<std::string> buy_codes, sell_codes;
    std::vector<uint32_t> buy_ids, sell_ids;
    std::vector<ExitRecord> exit_calls;
    std::vector<uint32_t> last_exit_long_ids, last_exit_short_ids;

    std::vector<uint32_t> exit_id_script;
    size_t exit_script_pos = 0;
    bool exit_default_invalid = false;
    uint32_t exit_default_invalid_value = 0;
    std::vector<std::vector<uint32_t>> buy_batches;
    size_t buy_batch_pos = 0;

    double undone_value = 0;
    std::unordered_map<std::string, double> local_pos;
    std::unordered_map<std::string, wtp::WTSCommodityInfo*> comms;
    std::unordered_map<std::string, double> ctx_price;
    std::unordered_map<std::string, wtp::WTSTickData*> last_ticks;

};

void setBook(FutuPortfolio& pf, const std::string& code, double bid, double ask, double last)
{
    ContractState* cs = pf.getContract(code);
    ASSERT_NE(cs, nullptr);
    cs->bid1 = bid;
    cs->ask1 = ask;
    if (last > 0)
        cs->last_price = last;
    // markAggregatesDirty via public markToMarket (last>0 不变时同值写回)
    pf.markToMarket(code, last > 0 ? last : cs->last_price);
}

wtp::WTSTickData* makeTickObj(const char* code, double last, double bid, double ask, double preclose = 0,
                              uint32_t actiontime = 145500000)
{
    wtp::WTSTickStruct ts{};
    std::strncpy(ts.code, code, sizeof(ts.code) - 1);
    ts.price = last;
    ts.bid_prices[0] = bid;
    ts.ask_prices[0] = ask;
    ts.bid_qty[0] = 50;
    ts.ask_qty[0] = 50;
    ts.pre_close = preclose;
    ts.action_time = actiontime;
    ts.action_date = 20261223;
    return wtp::WTSTickData::create(ts);
}

void feedTick(FutuPortfolio& pf, const std::string& code, double last, double bid, double ask, double preclose = 0,
              uint32_t actiontime = 145500000)
{
    wtp::WTSTickData* t = makeTickObj(code.c_str(), last, bid, ask, preclose, actiontime);
    pf.onTick(code.c_str(), t);
    t->release();
}

MarketSnapshot makeSnap(bool trading = true, double bid = 100.0, double ask = 101.0, double last = 100.5, double tick = 1.0)
{
    MarketSnapshot s;
    s.bid1 = bid;
    s.ask1 = ask;
    s.bid1_qty = 100.0;
    s.ask1_qty = 100.0;
    s.price_tick = tick;
    s.last_price = last;
    s.mid_price = (bid > 0 && ask > 0) ? (bid + ask) * 0.5 : 0.0;
    s.is_trading_session = trading;
    return s;
}

void driveRmTo(FutuRiskMonitor& rm, CloseoutSub target)
{
    switch (target) {
    case CloseoutSub::DRAINING:
        rm.markCloseoutTriggered(0);
        rm.markCloseoutDraining(0);
        break;
    case CloseoutSub::EXECUTING:
        rm.markCloseoutTriggered(0);
        rm.markCloseoutDraining(0);
        rm.transitionCloseoutSub(CloseoutSub::ASSESSING, 0);
        rm.transitionCloseoutSub(CloseoutSub::EXECUTING, 0);
        break;
    case CloseoutSub::FAILED:
        rm.markCloseoutTriggered(0);
        rm.markCloseoutDraining(0);
        rm.markCloseoutFailed(0);
        break;
    case CloseoutSub::COMPLETED:
        rm.markCloseoutTriggered(0);
        rm.markCloseoutDraining(0);
        rm.markCloseoutCompleted(0);
        break;
    default:
        break;
    }
}

struct CloseRig
{
    MockUftCtx ctx;
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    OrderRouter router;
    CloseoutExecutor ex;
    uint64_t fake_ms = 10'000'000ULL;

    CloseRig()
    {
        ex.setOrderRouter(&router);
        ex.setPortfolio(&pf);
        ex.setRiskMonitor(&rm);
        ex.setMonotonicClockForTest([this] { return fake_ms; });
        CloseoutExecConfig ec;
        ec.settle_quiesce_ms = 0; // 测试内手动控制节奏, 不依赖真实 200ms sleep
        ec.max_batch_size = 20;
        ex.setConfig(ec);
        CloseoutConfig cc;
        cc.minutes_before = 5;
        cc.max_retries = 10;
        cc.retry_interval_ms = 200;
        cc.night_close_time = 2300;
        cc.night_minutes_before = 5;
        rm.setCloseoutConfig(cc);
    }

    void addLeg(const std::string& code, double pos, double bid, double ask, double last, double tick = 1.0,
                double target = 0.0)
    {
        pf.addContract(code, 1.0, tick, 1.0, 1000.0, 100.0, target);
        pf.resetDailyPnl();
        pf.seedDayAnchor(code, last > 0 ? last : 100.0);
        pf.onPositionUpdate(code.c_str(), pos);
        setBook(pf, code, bid, ask, last);
        ctx.local_pos[code] = pos;
    }

    void runStart(const std::string& anchor = "")
    {
        driveRmTo(rm, CloseoutSub::DRAINING);
        ex.start(&ctx, anchor.c_str(), 15ULL * 3600000ULL, 1.0);
        ex.run(&ctx, makeSnap(true));
    }
};

// 统计 mock 中每个合约 exit_long / exit_short 发单次数与手数
size_t countExitLong(const MockUftCtx& c, const std::string& code, double* qty_sum = nullptr)
{
    size_t n = 0;
    double q = 0;
    for (const auto& e : c.exit_calls) {
        if (e.exit_long && e.code == code) { ++n; q += e.qty; }
    }
    if (qty_sum) *qty_sum = q;
    return n;
}

size_t countExitShort(const MockUftCtx& c, const std::string& code, double* qty_sum = nullptr)
{
    size_t n = 0;
    double q = 0;
    for (const auto& e : c.exit_calls) {
        if (!e.exit_long && e.code == code) { ++n; q += e.qty; }
    }
    if (qty_sum) *qty_sum = q;
    return n;
}

void simulateAllCloseOrdersFilled(CloseRig& r)
{
    auto act = r.router.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT);
    for (const auto& o : act) {
        if (!futu::isValidLocalId(o.localid))
            continue;
        double pos = r.pf.getPosition(o.code);
        double new_pos = pos + (o.is_buy ? o.qty : -o.qty);
        r.pf.onPositionUpdate(o.code.c_str(), new_pos);
        r.ctx.local_pos[o.code] = new_pos;
        r.router.onOrderDone(o.localid);
        r.ex.notifyOrderTerminal(o.localid, 0.0, false);
    }
}

} // namespace

//==============================================================================
// 1. CORE-02 三组持仓逐合约真平 (严禁 net_delta 只打一个合约 / 严禁开新仓)
//==============================================================================

TEST(FixCloseoutCore02, PortfolioGroup_EC_LegsEachFlattenedToZero)
{
    CloseRig r;
    r.addLeg("EC2701", 6.0, 3390.0, 3394.0, 3392.0);
    r.addLeg("EC2612", -1.0, 3380.0, 3384.0, 3382.0);
    r.runStart("EC2701");

    // EC2701 多 6 → 只调 stra_exit_long 卖平 6; EC2612 空 -1 → 只调 stra_exit_short 买平 1
    double q1 = 0, q2 = 0;
    EXPECT_EQ(countExitLong(r.ctx, "EC2701", &q1), 1u);
    EXPECT_DOUBLE_EQ(q1, 6.0);
    EXPECT_EQ(countExitShort(r.ctx, "EC2612", &q2), 1u);
    EXPECT_DOUBLE_EQ(q2, 1.0);
    EXPECT_EQ(countExitShort(r.ctx, "EC2701"), 0u);
    EXPECT_EQ(countExitLong(r.ctx, "EC2612"), 0u);
    EXPECT_EQ(r.ctx.buy_calls, 0); // 绝不走 net-position stra_buy/stra_sell
    EXPECT_EQ(r.ctx.sell_calls, 0);

    // 在途未成交前反复 run 不重发 (权威差额 - 在途 = 0)
    for (int i = 0; i < 5; ++i)
        r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ctx.exit_calls.size(), 2u);
    EXPECT_NE(r.ex.getPhase(), CloseoutSub::COMPLETED);

    simulateAllCloseOrdersFilled(r);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::COMPLETED);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_DOUBLE_EQ(r.pf.getPosition("EC2701"), 0.0);
    EXPECT_DOUBLE_EQ(r.pf.getPosition("EC2612"), 0.0);
}

TEST(FixCloseoutCore02, PortfolioGroup_MA_OnlyShortLegFlattened)
{
    CloseRig r;
    r.addLeg("MA701", 0.0, 3400.0, 3402.0, 3401.0);
    r.addLeg("MA705", -6.0, 3410.0, 3412.0, 3411.0);
    r.runStart("MA701");

    EXPECT_EQ(r.ctx.exit_calls.size(), 1u);
    EXPECT_EQ(countExitLong(r.ctx, "MA701"), 0u); // MA701=0 完全不发单
    double qs = 0;
    EXPECT_EQ(countExitShort(r.ctx, "MA705", &qs), 1u);
    EXPECT_DOUBLE_EQ(qs, 6.0);
    EXPECT_EQ(r.ctx.buy_calls, 0);
    EXPECT_EQ(r.ctx.sell_calls, 0);

    simulateAllCloseOrdersFilled(r);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::COMPLETED);
}

TEST(FixCloseoutCore02, PortfolioGroup_EqualOppositeLegsNotMistakenForFlatDelta)
{
    // (MA701=10, MA705=-10) 组合净持仓/delta=0, 旧 executeHedge 直接报 "Delta=0 COMPLETED" 留下双腿
    MockUftCtx ctx;
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    CloseoutExecutor ex;
    ex.setOrderRouter(&router);
    ex.setPortfolio(&pf);
    ex.setRiskMonitor(&rm);
    CloseoutExecConfig ec;
    ec.settle_quiesce_ms = 0;
    ex.setConfig(ec);

    for (const std::string c : {"MA701", "MA705"}) {
        pf.addContract(c, 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
        pf.resetDailyPnl();
        pf.seedDayAnchor(c, 3400.0);
    }
    pf.onPositionUpdate("MA701", 10.0);
    pf.onPositionUpdate("MA705", -10.0);
    setBook(pf, "MA701", 3400.0, 3402.0, 3401.0);
    setBook(pf, "MA705", 3410.0, 3412.0, 3411.0);
    ctx.local_pos["MA701"] = 10.0;
    ctx.local_pos["MA705"] = -10.0;

    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.closeout_flatten_position = true;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;

    std::string anchor = "MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf;
    deps.risk_monitor = &rm;
    deps.trading_state = &ts;
    deps.order_router = &router;
    deps.executor = &ex;
    deps.anchor_code = &anchor;
    deps.cfg = &cfg;
    deps.flatten_position = true;
    deps.close_time = 150000;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);

    driveRmTo(rm, CloseoutSub::DRAINING);
    orch.executeHedge(&ctx); // 绝不能因 net_delta=0 直接 COMPLETED
    ASSERT_NE(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ex.run(&ctx, makeSnap(true));

    EXPECT_DOUBLE_EQ(pf.getTotalDelta(), 0.0); // 组合净 delta 原本就是 0
    double ql1 = 0, qs2 = 0;
    EXPECT_EQ(countExitLong(ctx, "MA701", &ql1), 1u);
    EXPECT_DOUBLE_EQ(ql1, 10.0);
    EXPECT_EQ(countExitShort(ctx, "MA705", &qs2), 1u);
    EXPECT_DOUBLE_EQ(qs2, 10.0);
    EXPECT_EQ(ctx.buy_calls, 0);
    EXPECT_EQ(ctx.sell_calls, 0);
    // 双腿成交回报 + 持仓归零 + 终态后才 COMPLETED
    pf.onPositionUpdate("MA701", 0.0);
    pf.onPositionUpdate("MA705", 0.0);
    for (const auto& o : router.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT)) {
        if (futu::isValidLocalId(o.localid)) {
            router.onOrderDone(o.localid);
            ex.notifyOrderTerminal(o.localid, 0.0, false);
        }
    }
    ex.run(&ctx, makeSnap(true));
    EXPECT_EQ(ex.getPhase(), CloseoutSub::COMPLETED);
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
}

TEST(FixCloseoutCore02, PartialFillInflightAccountingNeverExceedsRemaining)
{
    CloseRig r;
    r.addLeg("MA701", 10.0, 3400.0, 3402.0, 3401.0);
    r.runStart("MA701");
    ASSERT_EQ(r.ctx.exit_calls.size(), 1u);
    uint32_t lid = r.ctx.last_exit_long_ids.back();

    // 成交 3 手持仓变 7, 非终态剩余在途 7 手 → 已覆盖差额, 不可再发新单
    r.pf.onPositionUpdate("MA701", 7.0);
    r.ctx.local_pos["MA701"] = 7.0;
    r.ex.notifyOrderTerminal(lid, 7.0 /*leftQtyHint*/, false);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ctx.exit_calls.size(), 1u);

    // 该单终态撤剩余 7 手 (未成交) → 本地 inflight 立即释放; 模拟未完全平掉后下一轮再补 7 手
    r.router.onOrderDone(lid);
    r.ex.notifyOrderTerminal(lid, 7.0, true);
    r.ex.run(&r.ctx, makeSnap(true));
    ASSERT_EQ(r.ctx.exit_calls.size(), 2u);
    EXPECT_DOUBLE_EQ(r.ctx.exit_calls.back().qty, 7.0);

    // 补齐最后 7 手后才 COMPLETED
    r.pf.onPositionUpdate("MA701", 0.0);
    r.ctx.local_pos["MA701"] = 0.0;
    for (const auto& o : r.router.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT))
        r.router.onOrderDone(o.localid);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::COMPLETED);
    double total_ever_sent = 0;
    for (const auto& e : r.ctx.exit_calls) total_ever_sent += e.qty;
    EXPECT_DOUBLE_EQ(total_ever_sent, 17.0); // 10(前3已成交+7撤单) + 7(补齐) — 任一时刻在途+未平差额不超原仓
}

TEST(FixCloseoutCore02, ExplicitHedgeDeltaOnlyModeStillUsesLegacyPath)
{
    CloseRig r;
    CloseoutExecConfig ec = r.ex.getConfig();
    ec.hedge_delta_only = true; // 显式 opt-in
    r.ex.setConfig(ec);
    r.addLeg("EC2701", 5.0, 100.0, 101.0, 100.5);
    r.addLeg("EC2612", 0.0, 100.0, 101.0, 100.5);

    driveRmTo(r.rm, CloseoutSub::DRAINING);
    r.ex.start(&r.ctx, "EC2701", 15ULL * 3600000ULL, 1.0);
    r.ex.run(&r.ctx, makeSnap(true));

    // 旧 anchor-delta 对冲走 submitSell → stra_sell 净仓 API (仅显式模式允许), 不走逐合约 submitExit
    EXPECT_GT(r.ctx.sell_calls, 0);
    EXPECT_EQ(r.ctx.exit_calls.size(), 0u);
}

TEST(FixCloseoutCore02, TargetPositionNonZeroClosesOnlyExcess)
{
    CloseRig r;
    r.addLeg("A", 6.0, 100.0, 101.0, 100.5, 1.0, 2.0 /*target_position=2*/);
    r.runStart("A");
    double q = 0;
    EXPECT_EQ(countExitLong(r.ctx, "A", &q), 1u);
    EXPECT_DOUBLE_EQ(q, 4.0); // 平 4 留 2, 不是全平也不是不平
    r.pf.onPositionUpdate("A", 2.0);
    for (const auto& o : r.router.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT))
        r.router.onOrderDone(o.localid);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::COMPLETED);
    EXPECT_DOUBLE_EQ(r.pf.getPosition("A"), 2.0);
}

//==============================================================================
// 2. CORE-07/08 在途释放、无效 localid 不死锁、5s 超时释放、交易时段门
//==============================================================================

TEST(FixCloseoutInflight, InvalidLocalIdsNeverSetInflightAndNeverDeadlock)
{
    for (uint32_t bad : {0u, UINT32_MAX}) {
        CloseRig r;
        r.addLeg("EC2701", 6.0, 100.0, 101.0, 100.5);
        r.ctx.exit_default_invalid = true;
        r.ctx.exit_default_invalid_value = bad;

        driveRmTo(r.rm, CloseoutSub::DRAINING);
        r.ex.start(&r.ctx, "EC2701", 15ULL * 3600000ULL, 1.0);
        for (int i = 0; i < 50; ++i) {
            r.fake_ms += 250; // 超过短退避 200ms, 反复注入无效 id
            r.ex.run(&r.ctx, makeSnap(true));
            EXPECT_EQ(r.ex.getTrackedInflightCount(), 0u);
            EXPECT_DOUBLE_EQ(r.ex.getTrackedInflightQty(), 0.0);
            EXPECT_EQ(r.ex.getFlattenTask("EC2701").inflight_qty, 0.0);
            EXPECT_NE(r.ex.getPhase(), CloseoutSub::COMPLETED);
        }
        EXPECT_GT(r.ctx.exit_calls.size(), 1u); // 正常退避轮次持续重试而非死等挂死
        EXPECT_GT(r.ex.getFlattenTask("EC2701").retry_count, 1u);
    }
}

TEST(FixCloseoutInflight, FiveSecondSteadyTimeoutCancelsAndReleasesInflight)
{
    CloseRig r;
    r.addLeg("EC2701", 6.0, 100.0, 101.0, 100.5);
    driveRmTo(r.rm, CloseoutSub::DRAINING);
    r.ex.start(&r.ctx, "EC2701", 15ULL * 3600000ULL, 1.0);
    r.ex.run(&r.ctx, makeSnap(true));
    ASSERT_EQ(r.ex.getTrackedInflightCount(), 1u);
    EXPECT_DOUBLE_EQ(r.ex.getTrackedInflightQty(), 6.0);

    // 4999ms 未到 5s 超时 → 不撤不重发
    r.fake_ms += 4999;
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ctx.cancel_calls, 0);
    EXPECT_EQ(r.ex.getTrackedInflightCount(), 1u);

    // 满 5000ms → 撤 CLOSEOUT 源并清零本地 inflight
    r.fake_ms += 2;
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_GT(r.ctx.cancel_calls, 0);
    EXPECT_EQ(r.ex.getTrackedInflightCount(), 0u);
    EXPECT_DOUBLE_EQ(r.ex.getTrackedInflightQty(), 0.0);
    EXPECT_FALSE(r.ex.wasSelfCancelledOrder(999999)); // 非超时 id 不误标 self-cancel

    // 宽限期后仍未收到任何 ack (模拟撤单静默丢失) 也不死锁: 宽限过后重估可继续推进
    const size_t before = r.ctx.exit_calls.size();
    r.fake_ms += OrderRouter::PENDING_CANCEL_GRACE_MS + 500;
    // 清理 router 内残留 pending_cancel 项 (模拟最终撤成/对账) 验证新轮次可发
    for (const auto& o : r.router.getAllOrdersBySourceIncludingPending(Source::CLOSEOUT))
        r.router.onOrderDone(o.localid);
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_GT(r.ctx.exit_calls.size(), before);
}

TEST(FixCloseoutInflight, NonTradingSessionSendsZeroOrdersButKeepsTracking)
{
    CloseRig r;
    r.addLeg("EC2701", 6.0, 100.0, 101.0, 100.5);
    driveRmTo(r.rm, CloseoutSub::DRAINING);
    r.ex.start(&r.ctx, "EC2701", 15ULL * 3600000ULL, 1.0);

    MarketSnapshot non_trading = makeSnap(false); // is_trading_session=false
    for (int i = 0; i < 5; ++i)
        r.ex.run(&r.ctx, non_trading);
    EXPECT_EQ(r.ctx.exit_calls.size(), 0u);
    EXPECT_EQ(r.ctx.buy_calls, 0);
    EXPECT_EQ(r.ctx.sell_calls, 0);
    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::EXECUTING); // 状态保持不丢, 等待下一交易时段

    r.ex.run(&r.ctx, makeSnap(true)); // 回到交易时段立即恢复平仓
    EXPECT_EQ(r.ctx.exit_calls.size(), 1u);
    EXPECT_DOUBLE_EQ(r.ctx.exit_calls[0].qty, 6.0);
}

TEST(FixCloseoutInflight, CoverTodayAlternatesIsTodayOnFailureAndNeverOpens)
{
    CloseRig r;
    r.addLeg("INE.ec2701", 6.0, 3390.0, 3392.0, 3391.0);
    wtp::WTSCommodityInfo* ci = wtp::WTSCommodityInfo::create("ec", "EC", "INE", "FD0900", "EC");
    ASSERT_NE(ci, nullptr);
    ci->setCoverMode(wtp::CM_CoverToday);
    r.ctx.comms["INE.ec2701"] = ci;

    // 前两次返回无效 id, 第三次有效 (拍板修复: 初值改为今仓优先 isToday=true, 失败后切到 false)
    r.ctx.exit_id_script = {0u, UINT32_MAX, 7777u};
    r.runStart("INE.ec2701");
    ASSERT_GE(r.ctx.exit_calls.size(), 1u);
    EXPECT_TRUE(r.ctx.exit_calls[0].isToday) << "初值今仓优先 isToday=true";

    r.fake_ms += 300;
    r.ex.run(&r.ctx, makeSnap(true));
    ASSERT_GE(r.ctx.exit_calls.size(), 2u);
    EXPECT_FALSE(r.ctx.exit_calls[1].isToday) << "同步失败后切换游标到平昨 isToday=false";

    r.fake_ms += 300;
    r.ex.run(&r.ctx, makeSnap(true));
    EXPECT_EQ(r.ctx.buy_calls, 0); // 永不回退 WOT_OPEN / stra_buy
    EXPECT_EQ(r.ctx.sell_calls, 0);
    ci->release();
}

//
TEST(FixCloseoutInflight, CoverTodayAsyncRejectFlipsCursorOnceAndDedupCompanionOrder)
{
    CloseRig r;
    r.addLeg("INE.ec2701", 6.0, 3390.0, 3392.0, 3391.0);
    wtp::WTSCommodityInfo* ci = wtp::WTSCommodityInfo::create("ec", "EC", "INE", "FD0900", "EC");
    ASSERT_NE(ci, nullptr);
    ci->setCoverMode(wtp::CM_CoverToday);
    r.ctx.comms["INE.ec2701"] = ci;

    r.ctx.exit_id_script = {9101u, 9102u, 9103u};
    r.runStart("INE.ec2701");
    ASSERT_GE(r.ctx.exit_calls.size(), 1u);
    EXPECT_TRUE(r.ctx.exit_calls[0].isToday) << "第 1 笔今仓优先 isToday=true";

    // 异步拒单 + 伴生伪撤双通知: 只翻转一次游标 (变 false), 不被第二次通知翻回 true
    r.router.onOrderDone(9101u);
    r.ex.notifyOrderTerminal(9101u, 0.0, true, /*isReject=*/true);
    r.ex.notifyOrderTerminal(9101u, 6.0, true, /*isReject=*/true);

    r.fake_ms += 5000;
    r.ex.run(&r.ctx, makeSnap(true));
    ASSERT_GE(r.ctx.exit_calls.size(), 2u);
    EXPECT_FALSE(r.ctx.exit_calls[1].isToday) << "异步拒单翻游标为平昨, 且双通知去重不会翻回今仓";

    // 普通非拒单终态撤 (FAK 未成交自动撤 isReject=false) 不翻转游标
    r.router.onOrderDone(9102u);
    r.ex.notifyOrderTerminal(9102u, 6.0, true, /*isReject=*/false);
    r.fake_ms += 5000;
    r.ex.run(&r.ctx, makeSnap(true));
    ASSERT_GE(r.ctx.exit_calls.size(), 3u);
    EXPECT_FALSE(r.ctx.exit_calls[2].isToday) << "普通 FAK 未成交撤单不翻今/昨游标";

    ci->release();
}

//==============================================================================
// 3. CORE-11c 单调时钟退避 + 相位解耦 (白盘 21:00 恢复, 夜盘 COMPLETED 不提前恢复)
//==============================================================================

TEST(FixCloseoutClock, AlternatingExternalTimestampsNeverBurnRetryBudget)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.max_retries = 10;
    cc.retry_interval_ms = 200;
    cc.minutes_before = 5;
    rm.setCloseoutConfig(cc);

    uint64_t fake_steady = 1'000'000;
    rm.setMonotonicClockForTest([&] { return fake_steady; });
    rm.markCloseoutTriggered(1.75e15);
    rm.markCloseoutDraining(1.79e12);
    rm.markCloseoutFailed(1.75e15);

    const auto info0 = rm.getCloseoutSubInfo();
    EXPECT_DOUBLE_EQ(static_cast<double>(info0.fail_time), static_cast<double>(fake_steady)); // 内部单调域, 非 1.75e15
    EXPECT_EQ(info0.retry_count, 1u);

    // 模拟 200ms 内 50 次交替传入伪 epoch (1.75e15) 与 Unix epoch (1.79e12): 前 150ms 0 次重试
    for (int i = 1; i <= 50; ++i) {
        fake_steady += 3; // 累计 150ms < 200ms
        const uint64_t external = (i % 2 == 0) ? 1'750'000'000'000'000ULL : 1'790'000'000'000ULL;
        EXPECT_FALSE(rm.checkCloseoutRetry(external));
    }
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_EQ(rm.getCloseoutSubInfo().retry_count, 1u);

    // 满 200ms 后仅转移 1 次 RETRYING; 同刻连续再调 49 次不会重复转移/烧预算
    fake_steady = info0.fail_time + 200;
    int retry_ok = 0;
    for (int i = 0; i < 50; ++i) {
        const uint64_t external = (i % 2 == 0) ? 1.75e15 : 1.79e12;
        if (rm.checkCloseoutRetry(static_cast<uint64_t>(external)))
            ++retry_ok;
    }
    EXPECT_EQ(retry_ok, 1);
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::RETRYING);
    EXPECT_EQ(rm.getCloseoutSubInfo().retry_count, 1u);
    EXPECT_FALSE(rm.isCloseoutFailedFinal());
}

TEST(FixCloseoutClock, OrchestratorTickAndTimerTimestampDomainsUnified)
{
    // 验证 Orchestrator 在 tick (linearMsOfDay(actiontime)) 与 timer (epoch wallNowMs) 快照交替驱动下,
    // 内部超时/在途跟踪不被混杂时间戳域扰乱: 在途未成交前绝不重发/超平, 成交后按真实持仓收敛到 COMPLETED。
    CloseRig r;
    r.rm.setMonotonicClockForTest([&r] { return r.fake_ms; });
    r.addLeg("MA701", 4.0, 3400.0, 3402.0, 3401.0);

    TradingState ts;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.closeout_flatten_position = false; // 本用例直接启动 executor 验证时间戳域, 关闭 hedge 延迟节拍避免干扰发单计数
    std::string anchor = "MA701";
    ApplicationDeps deps;
    deps.portfolio = &r.pf; deps.risk_monitor = &r.rm; deps.trading_state = &ts;
    deps.order_router = &r.router; deps.executor = &r.ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    deps.flatten_position = false;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);

    driveRmTo(r.rm, CloseoutSub::DRAINING);
    r.ex.start(&r.ctx, "MA701", 15ULL * 3600000ULL, 1.0);
    // 生产顺序先 processTrigger 建立交易时段缓存 (_session_flag_valid=true), 再进 onTick/onTimer
    TickContext ptc{};
    ptc.code = "MA701";
    ptc.time_hms = 1459;
    ptc.is_trading_session = true;
    ptc.timestamp = r.fake_ms;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, ptc));

    wtp::WTSTickData* t1 = makeTickObj("MA701", 3401.0, 3400.0, 3402.0, 3401.0, 145900000);
    wtp::WTSTickData* t2 = makeTickObj("MA701", 3401.0, 3400.0, 3402.0, 3401.0, 93000000);
    orch.onTick(&r.ctx, t1, 1'790'000'000'000ULL); // 首拍发出 4 手平多
    ASSERT_EQ(r.ctx.exit_calls.size(), 1u);

    // 在途未成交: 交替喂 14:59 / 09:30 大幅回跳的 tick actiontime 与 Unix epoch timer now_ms (共 12 次)
    for (int i = 0; i < 6; ++i) {
        r.fake_ms += 50; // 单调时钟仅推进 50ms/次 (< 5s 超时, 内部超时域稳定)
        orch.onTick(&r.ctx, (i % 2 == 0) ? t2 : t1, 1'790'000'000'000ULL + i * 1000000ULL);
        orch.onTimer(&r.ctx, wallNowMs() + i * 37, true); // timer 路径用墙钟 epoch (若 epoch 则 wallHhmmNow)
        EXPECT_EQ(r.ctx.exit_calls.size(), 1u) << "在途未成交前交替 tick/timer 时间戳域不得重发或超平";
        EXPECT_NE(r.ex.getPhase(), CloseoutSub::COMPLETED);
        EXPECT_DOUBLE_EQ(r.pf.getPosition("MA701"), 4.0);
    }

    // 成交回报到达 + 持仓归零 → 再交替喂 timer/tick 快照, 必须正常收敛 COMPLETED 且不多平不少平
    simulateAllCloseOrdersFilled(r);
    orch.onTimer(&r.ctx, wallNowMs() + 999, true);
    orch.onTick(&r.ctx, t1, 1'790'000'000'500ULL);
    t1->release();
    t2->release();

    EXPECT_EQ(r.ex.getPhase(), CloseoutSub::COMPLETED);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_DOUBLE_EQ(r.pf.getPosition("MA701"), 0.0);
    double total_exit_qty = 0.0;
    EXPECT_EQ(countExitLong(r.ctx, "MA701", &total_exit_qty), 1u);
    EXPECT_DOUBLE_EQ(total_exit_qty, 4.0) << "全程实际发出的平多手数恰为原仓 4 手 (无超平/反向开仓)";
    EXPECT_EQ(countExitShort(r.ctx, "MA701"), 0u);
    EXPECT_EQ(r.ctx.buy_calls, 0);
    EXPECT_EQ(r.ctx.sell_calls, 0);
}

TEST(FixCloseoutPhase, DayCompletedResetsAtNightSection2100NotBeforeAndNotRepeatWhite)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    rm.setCloseoutConfig(cc);

    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    TradingState ts;
    ts.phase = MmPhase::CLOSEOUT;
    OrderRouter router;
    CloseoutExecutor ex;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;
    std::string anchor = "CZCE.MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.executor = &ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);
    MockUftCtx ctx;

    // 白盘触发 closeout 并完成
    ASSERT_TRUE(rm.checkCloseout(145600, 150000)); // 14:56 在 14:55~15:00 白盘窗口
    rm.markCloseoutDraining(0);
    rm.markCloseoutCompleted(0);
    ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ASSERT_FALSE(rm.getCloseoutSubInfo().is_night_closeout);

    TickContext tc{};
    tc.code = "CZCE.MA701";
    tc.time_hms = 1459; // 14:59 仍处白盘收盘前 (不是新 section!)
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc)); // 继续跳过报价
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());
    EXPECT_TRUE(orch.isDayCloseoutDone());                    // 独立 day_closeout_done 置位

    // 推进到 21:00 夜盘新交易 section: 自动 resetCloseout + 发出恢复就绪信号, 不在 22:00 之类乱点
    tc.time_hms = 2100;
    tc.is_trading_session = true;
    EXPECT_FALSE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_TRUE(orch.consumeSessionResumeReady());
    EXPECT_FALSE(orch.consumeSessionResumeReady()); // 单次消费语义
    EXPECT_EQ(ts.phase.load(), MmPhase::QUOTING);
    EXPECT_TRUE(orch.isDayCloseoutDone()); // 白盘完成标记跨 reset 保留

    // 同一交易日白盘完成标记防 14:55 重触发 (用同日模拟白盘时间验证 IDLE 门不重复触发白盘 closeout)
    TickContext next_day_same_window{};
    next_day_same_window.time_hms = 145600;
    next_day_same_window.is_trading_session = true;
    next_day_same_window.date = ctx.stra_get_date();
    EXPECT_FALSE(orch.processTrigger(&ctx, next_day_same_window));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
}

TEST(FixCloseoutPhase, NightCompletedHoldsAt2200And2305UntilNextDay0900)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    rm.setCloseoutConfig(cc);

    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    TradingState ts;
    ts.phase = MmPhase::CLOSEOUT;
    OrderRouter router;
    CloseoutExecutor ex;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;
    std::string anchor = "CZCE.MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.executor = &ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);
    MockUftCtx ctx;

    // 直接进入夜盘 closeout 窗口 (22:55) 并完成
    ASSERT_TRUE(rm.checkCloseout(2255, 150000));
    ASSERT_TRUE(rm.getCloseoutSubInfo().is_night_closeout);
    rm.markCloseoutDraining(0);
    rm.markCloseoutCompleted(0);
    ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);

    TickContext tc{};
    tc.time_hms = 2200; // 夜盘完成后 22:00 (极端早完成场景) 绝不提前恢复
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    tc.time_hms = 2305; // 23:00 夜盘收盘后仍保持不报价直到次日白盘 09:00 section
    tc.is_trading_session = false;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    tc.time_hms = 900; // 次日 09:00 白盘 section 开始
    tc.is_trading_session = true;
    EXPECT_FALSE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_TRUE(orch.consumeSessionResumeReady());
}

// 2026-12-24 去窄窗同拍锁死 (复核 §0.2-5 / B-10):
// 无夜盘品种白盘 COMPLETED 后次日 09:20 (而非 09:00-09:14) 来 tick 也能复位, 且次日 14:58 白盘 closeout 不被旧标记拦截
TEST(FixCloseoutPhase, DayCompletedResetsNextMorningNoNightAndRetriggersNextDayCloseout)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 0;
    cc.night_minutes_before = 0;
    rm.setCloseoutConfig(cc);

    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.onPositionUpdate("CZCE.MA701", 0.0);
    TradingState ts;
    ts.phase = MmPhase::CLOSEOUT;
    OrderRouter router;
    CloseoutExecutor ex;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 0;
    cfg.night_minutes_before = 0;
    cfg.closeout_flatten_position = true;
    std::string anchor = "CZCE.MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.executor = &ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);
    MockUftCtx ctx;
    ctx.tdate = 20261223;

    ASSERT_TRUE(rm.checkCloseout(145600, 150000));
    rm.markCloseoutDraining(0);
    rm.markCloseoutCompleted(0);
    ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ASSERT_FALSE(rm.getCloseoutSubInfo().is_night_closeout);

    TickContext tc{};
    tc.time_hms = 1459;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc)); // 当日 14:59 closeout 窗内绝不自复位
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_TRUE(orch.isDayCloseoutDone());

    // 无夜盘品种: 次日直到 09:20 才来首个有效交易 tick (已远超旧 09:00-09:14 窗) → 仍正常复位
    ctx.tdate = 20261224;
    tc.time_hms = 920;
    tc.is_trading_session = true;
    EXPECT_FALSE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_FALSE(orch.isDayCloseoutDone()) << "进入新白盘日复位必须清 _day_closeout_done, 否则次日 14:58 被抑制";
    EXPECT_TRUE(orch.consumeSessionResumeReady());
    EXPECT_EQ(ts.phase.load(), MmPhase::QUOTING);

    // 次日 14:58 白盘 closeout 必须能再次触发 (证明次日 closeout 未被 _day_closeout_done 卡死)
    tc.time_hms = 1458;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_NE(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::DRAINING);
    EXPECT_FALSE(rm.getCloseoutSubInfo().is_night_closeout);
}

// halt 跨过 21:00-21:14 开盘窄窗直到 21:16 才解除: 解除后立即复位, 且当晚 22:58 夜盘 closeout 仍能触发
TEST(FixCloseoutPhase, DayCompletedHaltAcrossOpenWindowResetsAt2116AndTriggersNightCloseout)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    rm.setCloseoutConfig(cc);

    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.onPositionUpdate("CZCE.MA701", 0.0);
    TradingState ts;
    ts.phase = MmPhase::CLOSEOUT;
    OrderRouter router;
    CloseoutExecutor ex;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;
    std::string anchor = "CZCE.MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.executor = &ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);
    MockUftCtx ctx;
    ctx.tdate = 20261223;

    ASSERT_TRUE(rm.checkCloseout(145600, 150000));
    rm.markCloseoutDraining(0);
    rm.markCloseoutCompleted(0);
    ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ASSERT_TRUE(rm.isQuotingPaused());

    rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    TickContext tc{};
    tc.time_hms = 2105; // 夜盘 section 已开但处于 halt: 保持 COMPLETED 不恢复 MM 报价
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());
    EXPECT_EQ(ts.phase.load(), MmPhase::CLOSEOUT);

    tc.time_hms = 2116; // halt 持续跨过旧 21:00-21:14 窗 → 仍保持 COMPLETED 但不锁死
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);

    // 21:16 解除 halt (窄窗之外): 下一拍立即复位并恢复报价, 同步清 _quoting_paused 与 night_closeout_done
    EXPECT_TRUE(rm.resumeTrading());
    EXPECT_FALSE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_FALSE(rm.isQuotingPaused());
    EXPECT_TRUE(orch.consumeSessionResumeReady());
    EXPECT_EQ(ts.phase.load(), MmPhase::QUOTING);
    EXPECT_TRUE(orch.isDayCloseoutDone()); // 夜间复位保留当日白盘完成标记
    EXPECT_FALSE(rm.getCloseoutSubInfo().night_closeout_done);

    // 当晚 22:58 夜盘窗口仍能正常触发夜盘 closeout
    tc.time_hms = 2258;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_TRUE(rm.getCloseoutSubInfo().is_night_closeout) << "白盘 COMPLETED 跨节复位后当晚 22:58 夜盘 closeout 必须可触发";
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::DRAINING);
}

// 夜盘 COMPLETED: 23:05/23:30 不提前恢复; halt 跨过次日 09:00-09:14 到 09:20 解除后复位, 次日 14:58 closeout 可再触发
TEST(FixCloseoutPhase, NightCompletedHoldsAt2330AndResetsAt0920AfterLateHaltClearThenDayCloseoutFires)
{
    FutuRiskMonitor rm;
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    rm.setCloseoutConfig(cc);

    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.onPositionUpdate("CZCE.MA701", 0.0);
    TradingState ts;
    ts.phase = MmPhase::CLOSEOUT;
    OrderRouter router;
    CloseoutExecutor ex;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;
    std::string anchor = "CZCE.MA701";
    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.executor = &ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    CloseoutOrchestrator orch;
    orch.setDeps(deps);
    MockUftCtx ctx;
    ctx.tdate = 20261223;

    ASSERT_TRUE(rm.checkCloseout(2255, 150000));
    ASSERT_TRUE(rm.getCloseoutSubInfo().is_night_closeout);
    rm.markCloseoutDraining(0);
    rm.markCloseoutCompleted(0);
    ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);

    TickContext tc{};
    tc.time_hms = 2305;
    tc.is_trading_session = false;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    tc.time_hms = 2330; // 即使 is_trading_session 异常为 true, 23:30 也绝不恢复
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    // 次日 (同一交易日 tdate=20261223 的白盘) halt 跨过 09:00-09:14, 09:20 才解除
    rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    tc.time_hms = 905;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    tc.time_hms = 920;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    EXPECT_TRUE(rm.resumeTrading());
    EXPECT_FALSE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_FALSE(rm.getCloseoutSubInfo().night_closeout_done);
    EXPECT_FALSE(orch.isDayCloseoutDone());
    EXPECT_TRUE(orch.consumeSessionResumeReady());
    EXPECT_EQ(ts.phase.load(), MmPhase::QUOTING);

    // 当日白盘 14:58 closeout 正常触发
    tc.time_hms = 1458;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&ctx, tc));
    EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::DRAINING);
    EXPECT_FALSE(rm.getCloseoutSubInfo().is_night_closeout);
}

// FAILED 跨节善后 A: 新有效交易 section (开盘 grace 后) 发现组合残余已平 → 专用复位回 IDLE 一次, 给出 resume_ready
TEST(FixCloseoutPhase, FailedCrossSectionFlatResidualResetsIdleOnceAndResumes)
{
    CloseRig r;
    r.addLeg("MA705", 0.0, 3400.0, 3402.0, 3401.0); // position=0, target=0 → 残余 0
    r.rm.setMonotonicClockForTest([&r] { return r.fake_ms; });
    TradingState ts;
    std::string anchor = "MA705";
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;

    CloseoutOrchestrator orch;
    ApplicationDeps deps;
    deps.portfolio = &r.pf; deps.risk_monitor = &r.rm; deps.trading_state = &ts;
    deps.order_router = &r.router; deps.executor = &r.ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    orch.setDeps(deps);

    driveRmTo(r.rm, CloseoutSub::FAILED);
    ASSERT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_FALSE(r.rm.transitionCloseoutSub(CloseoutSub::IDLE)) << "公共转移白名单 FAILED→IDLE 仍须拒绝 (专用善后方法不改公共矩阵)";

    // 非交易时段 15:05 (残余为 0 且预算未尽 → 不置 FAILED_FINAL, 保持 FAILED 等跨节)
    TickContext tc{};
    tc.time_hms = 1505;
    tc.is_trading_session = false;
    r.ctx.tdate = 20261223;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_FALSE(r.rm.isCloseoutFailedFinal());

    // 次日 09:20 新白盘交易 section 首拍: 开盘 grace 未满 (未跨 1 分钟), 本拍不立即动作, 防刚开盘撮合未稳误动
    r.ctx.tdate = 20261224;
    tc.time_hms = 920;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    // 09:21 满足开盘 grace: 残余 0 → 复位 IDLE, 本拍返回 false, 发单次 resume_ready, MM 停报解除
    r.fake_ms += 1000;
    tc.time_hms = 921;
    EXPECT_FALSE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::IDLE);
    EXPECT_FALSE(r.rm.isCloseoutTriggered());
    EXPECT_FALSE(r.rm.isQuotingPaused());
    const auto info = r.rm.getCloseoutSubInfo();
    EXPECT_EQ(info.retry_count, 0u);
    EXPECT_FALSE(info.max_retry_reported);
    EXPECT_TRUE(orch.consumeSessionResumeReady());
    EXPECT_FALSE(orch.consumeSessionResumeReady());

    // 回 IDLE 后继续调用正常走 IDLE 逻辑 (非 closeout 窗口返回 false), 不反复重置
    EXPECT_FALSE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::IDLE);
}

// FAILED 跨节善后 B: 新有效交易 section 残余未平 → 每节最多重置一次重试预算并恢复有界平仓尝试, 绝不每拍重置无限重试
TEST(FixCloseoutPhase, FailedCrossSectionResidualResetsRetryBudgetAtMostOncePerSection)
{
    CloseRig r;
    r.addLeg("MA705", 4.0, 3400.0, 3402.0, 3401.0); // 残余 4 手 >= 1
    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.max_retries = 2;
    cc.retry_interval_ms = 500;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    r.rm.setCloseoutConfig(cc);
    r.rm.setMonotonicClockForTest([&r] { return r.fake_ms; });

    TradingState ts;
    std::string anchor = "MA705";
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;
    CloseoutOrchestrator orch;
    ApplicationDeps deps;
    deps.portfolio = &r.pf; deps.risk_monitor = &r.rm; deps.trading_state = &ts;
    deps.order_router = &r.router; deps.executor = &r.ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    orch.setDeps(deps);

    // 在 20261223 白盘起源节把预算耗尽并进入 FAILED_FINAL
    r.ctx.tdate = 20261223;
    driveRmTo(r.rm, CloseoutSub::FAILED); // retry_count=1
    TickContext tc{};
    tc.time_hms = 1456;
    tc.is_trading_session = true;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc)); // 起源节首观察
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);

    r.fake_ms += 500; // 到 retry_interval → 同节正常重试 1 次进 DRAINING (起源节内不触发跨节预算重置)
    tc.time_hms = 1457;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::DRAINING);
    r.rm.markCloseoutFailed(0); // DRAINING→FAILED, retry_count=2 == max_retries
    ASSERT_EQ(r.rm.getCloseoutSubInfo().retry_count, 2u);

    r.fake_ms += 600;
    tc.time_hms = 1458;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal()) << "起源节预算耗尽进 FAILED_FINAL 后不得被同节预算重置解锁";
    r.fake_ms += 60000;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal());
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, 2u);

    // 跨入新夜盘 section (key 20261224@N != 起源 20261223@D)
    r.ctx.tdate = 20261224;
    tc.time_hms = 2100; // 首拍 grace 未满 → 仍不重置
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal());
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, 2u);

    r.fake_ms += 500;
    tc.time_hms = 2102; // 跨 1 分钟 grace → 本 section 唯一一次预算重置
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_FALSE(r.rm.isCloseoutFailedFinal()) << "新 section 应清掉 FAILED_FINAL 闩锁恢复一次有界重试";
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, 0u);
    EXPECT_TRUE(r.rm.isCloseoutActiveForMmPause()) << "残余未平期间 MM 停报保持, 直到平仓 COMPLETED";

    // 该夜盘新节内再次把重试预算耗尽 → 不得在同节被二次重置
    r.fake_ms += 500;
    tc.time_hms = 2103;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc)); // 预算重置后第一次重试触发 → DRAINING
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::DRAINING);
    r.rm.markCloseoutFailed(0); // retry_count=1
    r.fake_ms += 500;
    tc.time_hms = 2104;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc)); // 第二次重试触发 → DRAINING (retry_count=1<2)
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::DRAINING);
    r.rm.markCloseoutFailed(0); // retry_count=2

    r.fake_ms += 500;
    tc.time_hms = 2105;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal()) << "新节的一次预算重置只允许有限 max_retries=2 次重试后再度收敛 FAILED_FINAL";
    for (uint32_t t : {2106u, 2110u, 2130u, 2200u, 2240u}) {
        r.fake_ms += 60000;
        tc.time_hms = t;
        EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
        EXPECT_TRUE(r.rm.isCloseoutFailedFinal()) << "同一 section 内绝不可反复重置预算造成无限重试, time=" << t;
        EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, 2u);
        EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    }

    // 再跨到次日白盘新 section (key 20261224@D 不同于夜盘 20261224@N) → 可再做一次跨节善后 (仍每节一次)
    tc.time_hms = 920;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal()); // 首拍 grace 未满仍不动作
    r.fake_ms += 1000;
    tc.time_hms = 921;
    EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, 0u);
    EXPECT_FALSE(r.rm.isCloseoutFailedFinal());
}

//==============================================================================
// 4. §6.5 交易时段门、非交易时段 FAILED_FINAL、self_canceled vs 真拒单、脏盘口与滑点
//==============================================================================

TEST(FixCloseoutSessionFail, NonTradingUnresolvedFailedEmitsOneSidAlertAndLatchesFinal)
{
    CloseRig r;
    r.addLeg("MA705", -6.0, 3400.0, 3402.0, 3401.0);

    TradingState ts;
    std::string anchor = "MA705";
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    cfg.night_close_time = 2300;
    cfg.night_minutes_before = 5;
    cfg.closeout_flatten_position = true;

    CloseoutOrchestrator orch;
    ApplicationDeps deps;
    deps.portfolio = &r.pf; deps.risk_monitor = &r.rm; deps.trading_state = &ts;
    deps.order_router = &r.router; deps.executor = &r.ex; deps.anchor_code = &anchor;
    deps.cfg = &cfg; deps.strategy_id = "sid_ma_w1r";
    orch.setDeps(deps);

    std::vector<std::pair<std::string, std::string>> alerts;
    r.rm.setAlertBridgeSink([&](const std::string& t, const std::string& d) { alerts.emplace_back(t, d); });

    driveRmTo(r.rm, CloseoutSub::FAILED); // retry_count=1 < max_retries=10, 但已到非交易时段且残仓 -6 未平
    for (int i = 0; i < 5; ++i) {
        TickContext tc{};
        tc.time_hms = 1505; // 15:05 非交易时段
        tc.is_trading_session = false;
        EXPECT_TRUE(orch.processTrigger(&r.ctx, tc));
        orch.onTimer(&r.ctx, wallNowMs() + i, false);
    }

    int final_alerts = 0;
    for (const auto& kv : alerts) {
        if (kv.first == "CLOSEOUT_FAILED_FINAL") {
            ++final_alerts;
            EXPECT_NE(kv.second.find("sid_ma_w1r"), std::string::npos); // 带 sid
            EXPECT_NE(kv.second.find("CLOSEOUT_FAILED_FINAL"), std::string::npos); // detail 含 alertType
        }
    }
    EXPECT_EQ(final_alerts, 1); // 限频只发一次
    EXPECT_TRUE(r.rm.isCloseoutFailedFinal());
    EXPECT_TRUE(r.rm.getCloseoutSubInfo().closeout_unresolved_final);
    EXPECT_EQ(r.ctx.exit_calls.size(), 0u); // 非交易时段未发单
}

TEST(FixCloseoutRejectVsCancel, SelfPendingCancelDoesNotBurnRetryWhileExplicitRejectDoes)
{
    CloseRig r;
    r.addLeg("EC2701", 10.0, 100.0, 102.0, 101.0);
    TradingState ts;
    CoordinatorConfig cfg;
    cfg.closeout_minutes_before = 5;
    cfg.close_time = 150000;
    CloseoutOrchestrator orch;
    std::string anchor = "EC2701";
    ApplicationDeps deps;
    deps.portfolio = &r.pf; deps.risk_monitor = &r.rm; deps.trading_state = &ts;
    deps.order_router = &r.router; deps.executor = &r.ex; deps.anchor_code = &anchor; deps.cfg = &cfg;
    orch.setDeps(deps);

    driveRmTo(r.rm, CloseoutSub::EXECUTING);
    const uint32_t rc0 = r.rm.getCloseoutSubInfo().retry_count; // 0

    // 1) 本方主动撤 closeout 单 (router pending_cancel=true 且 leftQty==total 零成交), 也不判 zero_fill_reject
    auto res1 = r.router.submitExitLong(&r.ctx, "EC2701", 100.0, 6.0, false, Source::CLOSEOUT, 0);
    ASSERT_FALSE(res1.localids.empty());
    const uint32_t lid1 = res1.localids.front();
    r.router.cancelAllBySource(&r.ctx, Source::CLOSEOUT); // 标记 pending_cancel
    orch.onOrderEvent(&r.ctx, lid1, "EC2701", true, 6.0, 1000);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::EXECUTING) << "本方主动撤单不得误判 zero_fill_reject 烧 retry";
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, rc0);

    // 2) 柜台/引擎真拒单: 经 notifyEntrustFailed (onEntrust(false)) 标记, 立即释放 inflight, 后续事件判 FAILED
    auto res2 = r.router.submitExitLong(&r.ctx, "EC2701", 100.0, 4.0, false, Source::CLOSEOUT, 0);
    ASSERT_FALSE(res2.localids.empty());
    const uint32_t lid2 = res2.localids.front();
    orch.notifyEntrustFailed(lid2);
    EXPECT_EQ(orch.getCloseoutEntrustRejectCount(), 1u);
    // 清掉 router 活跃表 (与 FutuRuntimeOps onEntrust(false) finalizeOrder 行为一致), 再收到迟到 cancel 事件
    r.router.onOrderDone(lid2);
    orch.onOrderEvent(&r.ctx, lid2, "EC2701", true, 4.0, 2000);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::FAILED);
    EXPECT_EQ(r.rm.getCloseoutSubInfo().retry_count, rc0 + 1u);
}

TEST(FixCloseoutDirtyBook, PortfolioFiltersGhostBidAndSlipFloorProtectsFakPrice)
{
    FutuPortfolio pf;
    pf.addContract("INE.ec2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.resetDailyPnl();
    feedTick(pf, "INE.ec2701", 3392.0, 3390.0, 3394.0, 3390.0);
    ContractState cs;
    ASSERT_TRUE(pf.getContractSnapshot("INE.ec2701", cs));
    EXPECT_DOUBLE_EQ(cs.bid1, 3390.0);
    EXPECT_DOUBLE_EQ(cs.ask1, 3394.0);

    // 3131 买一距 last=3392 低 7.68% (>5% 阈值): 过滤保留上一有效买一 3390
    feedTick(pf, "INE.ec2701", 3392.0, 3131.0, 3394.0);
    ASSERT_TRUE(pf.getContractSnapshot("INE.ec2701", cs));
    EXPECT_DOUBLE_EQ(cs.bid1, 3390.0) << "3131 幽灵买一必须被 5% 偏离门过滤";
    EXPECT_DOUBLE_EQ(cs.ask1, 3394.0);
    EXPECT_LE(cs.bid1, cs.ask1);

    // 倒挂盘口与双向 0 也不污染有效盘口
    feedTick(pf, "INE.ec2701", 3392.0, 3500.0, 3394.0);
    feedTick(pf, "INE.ec2701", 3392.0, 0.0, 0.0);
    ASSERT_TRUE(pf.getContractSnapshot("INE.ec2701", cs));
    EXPECT_GT(cs.bid1, 0.0);
    EXPECT_GT(cs.ask1, 0.0);
    EXPECT_LE(cs.bid1, cs.ask1);

    // 即便脏盘口直达 Executor 价格函数: 卖 FAK 价 >= ref - max_slip*tick, 买 FAK 价 <= ref + max_slip*tick
    CloseoutExecutor ex;
    CloseoutExecConfig cfg;
    cfg.max_slip_ticks = 20.0;
    ex.setConfig(cfg);
    double ref_mid = (3131.0 + 3394.0) * 0.5; // 最保守按原始 mid 也绝不低于此地板
    double sell_p = ex.computeProtectedExitPrice(false, 3131.0, 3394.0, 3392.0, 1.0);
    double ref_clean = 3392.0; // mid(3390,3394) 或回退 last_price
    EXPECT_GE(sell_p, ref_clean - 20.0 * 1.0 - 1e-9);
    EXPECT_GE(sell_p, ref_mid - 20.0 - 1e-9);
    EXPECT_GT(sell_p, 3131.0) << "绝不能用 3131 深砸限价";

    double buy_p = ex.computeProtectedExitPrice(true, 3390.0, 4000.0, 3392.0, 1.0);
    EXPECT_LE(buy_p, 3392.0 + 20.0 + 1e-9) << "买平价格不得高于 ref + max_slip 天花板";

    // 端到端: 即便经 getContract 直接塞入脏 bid1=3131 绕过 onTick, CloseoutExecutor 发出的 FAK 卖价仍 ≥ ref - slip
    FutuPortfolio pf2;
    pf2.addContract("INE.ec2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf2.resetDailyPnl();
    pf2.seedDayAnchor("INE.ec2701", 3390.0);
    pf2.onPositionUpdate("INE.ec2701", 4.0);
    setBook(pf2, "INE.ec2701", 3131.0, 3394.0, 3392.0); // 直接污染 cs->bid1
    MockUftCtx ctx2;
    OrderRouter router2;
    FutuRiskMonitor rm2;
    CloseoutExecutor ex2;
    ex2.setPortfolio(&pf2);
    ex2.setOrderRouter(&router2);
    ex2.setRiskMonitor(&rm2);
    CloseoutExecConfig ec2;
    ec2.settle_quiesce_ms = 0;
    ec2.max_slip_ticks = 20.0;
    ex2.setConfig(ec2);
    driveRmTo(rm2, CloseoutSub::DRAINING);
    ex2.start(&ctx2, "INE.ec2701", 15ULL * 3600000ULL, 1.0);
    ex2.run(&ctx2, makeSnap(true));
    ASSERT_EQ(countExitLong(ctx2, "INE.ec2701"), 1u);
    // cs->bid1 在 PF 快照中被滑点 ref 计算保护: 发送价必须远高于 3131 且 ≥ 参考地板
    double sent_price = ctx2.exit_calls.back().price;
    EXPECT_GT(sent_price, 3300.0) << "即便脏 bid1=3131 直接进快照, 实际发出的 FAK 卖平限价也不得深砸到 3131: " << sent_price;
    EXPECT_GE(sent_price, 3392.0 - 20.0 - 1e-9);
}

//==============================================================================
// 5. CORE-12 强平/减仓纯平仓、返回真实手数、持续收敛、closeout COMPLETED 后不再 defer
//==============================================================================

TEST(FixLiquidator, ReduceContractUsesPureExitReturnsZeroWhenBlockedAndAllowsLastZero)
{
    FutuPortfolio pf;
    pf.addContract("MA701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.addContract("MA705", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.onPositionUpdate("MA701", 10.0); // 多仓
    pf.onPositionUpdate("MA705", -10.0); // 空仓
    setBook(pf, "MA701", 99.0, 101.0, 100.0);
    // MA705 last_price 显式设 0 但盘口有效 → 仍必须发单不被遗弃
    setBook(pf, "MA705", 99.0, 101.0, 0.0);
    pf.getContract("MA705")->last_price = 0.0;

    MockUftCtx ctx;
    OrderRouter router;
    ApplicationDeps deps;
    FutuRiskMonitor rm;
    TradingState ts;
    deps.portfolio = &pf; deps.order_router = &router; deps.risk_monitor = &rm; deps.trading_state = &ts;
    RiskLiquidator liq;
    liq.setDeps(deps);

    // 多仓 pos=10 减 4 → submitExitLong → stra_exit_long 卖平, 不是 submitSell/stra_sell
    double sent_l = liq.reduceContract(&ctx, "MA701", 4.0, 1, "test");
    EXPECT_DOUBLE_EQ(sent_l, 4.0);
    EXPECT_EQ(countExitLong(ctx, "MA701"), 1u);
    EXPECT_EQ(ctx.sell_calls, 0);
    EXPECT_EQ(ctx.buy_calls, 0);

    // 空仓 pos=-10 减 3 → submitExitShort → stra_exit_short 买平; 且 last_price=0 不妨碍按盘口价发单
    double sent_s = liq.reduceContract(&ctx, "MA705", 3.0, 1, "test");
    EXPECT_DOUBLE_EQ(sent_s, 3.0);
    EXPECT_EQ(countExitShort(ctx, "MA705"), 1u);
    EXPECT_DOUBLE_EQ(ctx.exit_calls.back().price, 101.0);

    // rate_limited: router 限速桶打满后第二次调用被 rate 拦截 → 返回 0.0 绝不返回计划手数
    router.setRateLimit(Source::RISK_REDUCE, 1, 100000);
    router.setNowMs(1000000); // 首个新窗口重置后第一笔通过
    double first = liq.reduceContract(&ctx, "MA701", 2.0, 1, "rate_first");
    EXPECT_DOUBLE_EQ(first, 2.0);
    const size_t calls_before = ctx.exit_calls.size();
    double second = liq.reduceContract(&ctx, "MA701", 2.0, 1, "rate_second");
    EXPECT_DOUBLE_EQ(second, 0.0) << "被 rate 拦截必须返回 0, 不能谎报已减 2 手";
    EXPECT_EQ(ctx.exit_calls.size(), calls_before);

    // 无效 localid=0 / UINT_MAX 也返回 0
    router.setRateLimit(Source::RISK_REDUCE, 0, 1000);
    ctx.exit_default_invalid = true;
    ctx.exit_default_invalid_value = 0;
    EXPECT_DOUBLE_EQ(liq.reduceContract(&ctx, "MA701", 2.0, 1, "id0"), 0.0);
    ctx.exit_default_invalid_value = UINT32_MAX;
    EXPECT_DOUBLE_EQ(liq.reduceContract(&ctx, "MA701", 2.0, 1, "idmax"), 0.0);

    // STP self_trade_blocked 拦截: tracker 挂 MM 买单 @100, 平多卖单 @100 与 MM 买单冲突 → router self_trade_blocked
    ctx.exit_default_invalid = false;
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tcfg = tracker.getConfig();
    tcfg.stp_enabled = true;
    tracker.setConfig(tcfg);
    tracker.trackMMOrder(90001u, 0, "MA701", 100.0, 5.0, 100.0, 1000, true);
    router.setOrderTracker(&tracker);
    setBook(pf, "MA701", 100.0, 101.0, 100.0);
    const size_t calls_pre_stp = ctx.exit_calls.size();
    EXPECT_DOUBLE_EQ(liq.reduceContract(&ctx, "MA701", 2.0, 1, "stp_block"), 0.0)
        << "self_trade_blocked 必须返回 0 不谎报";
    EXPECT_EQ(ctx.exit_calls.size(), calls_pre_stp) << "STP 拦截不应把委托送到柜台";
}

struct RiskRcRig
{
    MockUftCtx ctx;
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    QuotePolicyChain chain;
    CoordinatorConfig cfg;
    RiskCoordinator coord;
    uint64_t fake_steady = 20'000'000ULL;

    RiskRcRig()
    {
        ApplicationDeps deps;
        deps.portfolio = &pf;
        deps.risk_monitor = &rm;
        deps.trading_state = &ts;
        deps.order_router = &router;
        deps.quote_chain = &chain;
        deps.cfg = &cfg;
        coord.setDeps(deps);
        coord.setMonotonicClockForTest([this] { return fake_steady; });
        rm.setMonotonicClockForTest([this] { return fake_steady; }); // 频控滑窗同走注入单调钟, 消除编译高负载抖动
        pf.setParams(PortfolioParams()); // max_loss 200000, max_exposure 35m 默认宽线, 不干扰强平测试
    }

    TickContext tick(bool trading = true)
    {
        TickContext tc{};
        tc.code = "A";
        tc.is_trading_session = trading;
        tc.timestamp = fake_steady;
        return tc;
    }
};

TEST(FixLiquidator, IrreversibleForceFlatConvergesAcrossRoundsAndSkipsSessionClosed)
{
    RiskRcRig r;
    r.pf.addContract("A", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.addContract("B", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.onPositionUpdate("A", 5.0);
    r.pf.onPositionUpdate("B", -4.0);
    setBook(r.pf, "A", 100.0, 102.0, 101.0);
    // B 首轮无有效盘口 → 首轮跳过 B, 但仍发出 A 且保留 pending
    setBook(r.pf, "B", 0.0, 0.0, 0.0);

    r.rm.haltTrading(RiskCategory::IRREVERSIBLE, -500000.0, true);
    r.coord.checkRisk(&r.ctx, r.tick(true), false);

    double a_first_qty = 0.0;
    ASSERT_EQ(countExitLong(r.ctx, "A", &a_first_qty), 1u) << "首轮对有效盘口 A 必须恰好发出 1 笔平多";
    EXPECT_DOUBLE_EQ(a_first_qty, 5.0) << "必须读取真实 exit 累计手数, 禁止 count>0 ? 5.0 : 0 假扮手数";
    ASSERT_EQ(r.ctx.exit_calls.size(), 1u);
    EXPECT_TRUE(r.ctx.exit_calls[0].exit_long);
    EXPECT_EQ(r.ctx.exit_calls[0].code, "A");
    EXPECT_DOUBLE_EQ(r.ctx.exit_calls[0].qty, 5.0);
    EXPECT_EQ(countExitShort(r.ctx, "B"), 0u); // B 盘口无效未盲发
    EXPECT_TRUE(r.coord.hasPendingForceFlat());

    // A 已成交归零, B 盘口随后恢复有效; 非交易时段不强发
    r.pf.onPositionUpdate("A", 0.0);
    for (const auto& o : r.router.getActiveOrders(Source::RISK_REDUCE)) r.router.onOrderDone(o.localid);
    setBook(r.pf, "B", 100.0, 102.0, 101.0);
    r.fake_steady += 1000;
    r.coord.checkRisk(&r.ctx, r.tick(false), false); // 非交易时段
    EXPECT_EQ(countExitShort(r.ctx, "B"), 0u);
    EXPECT_TRUE(r.coord.hasPendingForceFlat());

    // 回到交易时段且间隔 ≥500ms → 立即接管补平 B 空头 (-4) 用 submitExitShort 买平 4 手
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    double bq = 0;
    EXPECT_EQ(countExitShort(r.ctx, "B", &bq), 1u);
    EXPECT_DOUBLE_EQ(bq, 4.0);
    EXPECT_TRUE(r.coord.hasPendingForceFlat()); // 持仓未确认归零前保持 pending

    // B 成交归零 → 清 pending 并打完成收敛
    r.pf.onPositionUpdate("B", 0.0);
    for (const auto& o : r.router.getActiveOrders(Source::RISK_REDUCE)) r.router.onOrderDone(o.localid);
    r.fake_steady += 600;
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_FALSE(r.coord.hasPendingForceFlat());
    EXPECT_DOUBLE_EQ(r.pf.getPosition("A"), 0.0);
    EXPECT_DOUBLE_EQ(r.pf.getPosition("B"), 0.0);
    double a_total_q = 0.0, b_total_q = 0.0;
    EXPECT_EQ(countExitLong(r.ctx, "A", &a_total_q), 1u) << "A 只首轮平一次, 归零后不重复补平";
    EXPECT_DOUBLE_EQ(a_total_q, 5.0);
    EXPECT_EQ(countExitShort(r.ctx, "B", &b_total_q), 1u);
    EXPECT_DOUBLE_EQ(b_total_q, 4.0);
    EXPECT_EQ(r.ctx.buy_calls, 0); // 全程无净仓开仓接口
    EXPECT_EQ(r.ctx.sell_calls, 0);
}

TEST(FixLiquidator, ForceFlatYieldsOnlyToActiveCloseoutNotCompleted)
{
    RiskRcRig r;
    r.pf.addContract("A", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.onPositionUpdate("A", 5.0);
    setBook(r.pf, "A", 100.0, 102.0, 101.0);
    r.rm.haltTrading(RiskCategory::IRREVERSIBLE, -500000.0, true);

    // 先 closeout 活跃 DRAINING → 强平让位不双平
    driveRmTo(r.rm, CloseoutSub::DRAINING);
    EXPECT_TRUE(r.rm.isCloseoutActivelyFlattening());
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_EQ(countExitLong(r.ctx, "A"), 0u) << "closeout 活跃平仓期间强平应让位不双平";

    // closeout 进入 COMPLETED → isCloseoutActivelyFlattening=false, 强平立即接管不再永久 defer
    r.rm.markCloseoutCompleted(0);
    EXPECT_FALSE(r.rm.isCloseoutActivelyFlattening());
    EXPECT_TRUE(r.rm.isCloseoutActiveForMmPause()); // MM 停报仍可保持, 但强平不让位
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    double q = 0;
    EXPECT_EQ(countExitLong(r.ctx, "A", &q), 1u) << "closeout COMPLETED 后 IRREVERSIBLE forceFlat 不得继续 defer";
    EXPECT_DOUBLE_EQ(q, 5.0);
}

TEST(FixTakerReduce, PureExitAndShortCooldownOnBlockedNot30s)
{
    FutuPortfolio pf;
    pf.addContract("MA701", 1.0, 1.0, 1.0, 10.0, 50.0, 0.0); // max_position=10
    pf.addContract("MA705", 1.0, 1.0, 1.0, 10.0, 50.0, 0.0);
    pf.onPositionUpdate("MA701", 20.0);  // util 2.0 → 触发 taker 减多
    pf.onPositionUpdate("MA705", -20.0); // util 2.0 → 触发 taker 减空
    setBook(pf, "MA701", 100.0, 101.0, 100.5);
    setBook(pf, "MA705", 100.0, 101.0, 100.5);

    MockUftCtx ctx;
    OrderRouter router;
    FutuRiskMonitor rm;
    TradingState ts;
    QuotePolicyChain chain;
    CoordinatorConfig cfg;
    cfg.taker_reduce_threshold = 1.0;
    cfg.taker_reduce_target_util = 0.5;  // target = 5, qty = 20-5 = 15
    cfg.taker_reduce_cooldown_ms = 30000;

    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.cfg = &cfg;
    RiskCoordinator coord;
    coord.setDeps(deps);

    // 让首轮两合约 submitExit 返回无效 id (模拟 STP/拒单未发出), 触发短冷却路径
    ctx.exit_default_invalid = true;
    ctx.exit_default_invalid_value = 0;
    EXPECT_FALSE(coord.checkTakerReduce(&ctx, 1000000));
    EXPECT_EQ(countExitLong(ctx, "MA701"), 1u);
    EXPECT_EQ(countExitShort(ctx, "MA705"), 1u);
    EXPECT_EQ(ctx.sell_calls, 0); // 绝不走 submitSell
    EXPECT_EQ(ctx.buy_calls, 0);  // 绝不走 submitBuy

    // 100ms 内 (<200ms 默认短冷却) 不重试
    ctx.exit_default_invalid = false; // 柜台已恢复可发
    EXPECT_FALSE(coord.checkTakerReduce(&ctx, 1000100));
    EXPECT_EQ(ctx.exit_calls.size(), 2u);

    // 250ms (>200ms 短冷却, 但 << 30s 正常冷却) 已允许重试 → 证明不是 30s 长锁死
    EXPECT_TRUE(coord.checkTakerReduce(&ctx, 1000250));
    EXPECT_GT(countExitLong(ctx, "MA701"), 1u);
    EXPECT_GT(countExitShort(ctx, "MA705"), 1u);
}

//==============================================================================
// 6. CORE-12d 日亏镜像纠偏、恢复保留亏损标记、RiskResume 路径一致、BLOCK_SIDE
//==============================================================================

TEST(FixDailyLoss, MirrorBasisPrecloseZeroNeverTriggersNumericLossHaltNorBurnsBudget)
{
    RiskRcRig r;
    r.pf.addContract("CZCE.MA701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    PortfolioParams p = r.pf.getParams();
    p.max_loss = 100.0; // 很小的日亏线
    r.pf.setParams(p);
    r.pf.resetDailyPnl(); // close_basis_anchor_valid=true, preclose=0 → hasInvalidCloseBasis=true (Esunny 常态)
    feedTick(r.pf, "CZCE.MA701", 100.0, 99.0, 101.0, 0.0);
    r.pf.setShadowFromEngine("CZCE.MA701", 5.0, -50000.0, 0.0); // 镜像 realized -50000 大亏 (失真)
    ASSERT_TRUE(r.pf.hasInvalidCloseBasis());
    ASSERT_LT(r.pf.getTotalPnL(), -100.0);

    std::vector<std::string> alert_types;
    r.rm.setAlertBridgeSink([&](const std::string& t, const std::string&) { alert_types.push_back(t); });
    auto vs = r.rm.checkRiskLimits(&r.pf);
    for (const auto& v : vs)
        EXPECT_NE(v.type, RiskLimitType::DAILY_LOSS) << "preclose=0 失真镜像不得产 DAILY_LOSS 数值违规";
    EXPECT_EQ(std::count(alert_types.begin(), alert_types.end(), "LOSS_CRITICAL"), 0);

    r.rm.setCurrentTime(1000000);
    TickContext tc = r.tick(true);
    r.coord.checkRisk(&r.ctx, tc, false);
    EXPECT_FALSE(r.rm.isTradingHalted()) << "preclose=0 镜像大亏绝不触发数值熔断停报价";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL);

    // 反复推进数小时模拟时钟模拟失真镜像长期存在; 随后真实发生可逆 halt, 验证恢复预算未被此前镜像大亏烧掉
    const uint64_t t_after_mirror_hours = 1000000ULL + 3600ULL * 1000ULL * 3ULL;
    r.rm.setCurrentTime(t_after_mirror_hours);
    RecoveryConfig rc;
    rc.cooldown_ms = 1000;
    rc.check_interval_ms = 0; // 关检查间隔门, 每步显式控业务时钟
    rc.max_recovery_count = 2;
    rc.recovery_threshold = 0.8;
    rc.max_loss_for_recovery = 0.0;
    r.rm.setRecoveryConfig(rc);

    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0); // 第 1 次真实 REVERSIBLE halt
    ASSERT_TRUE(r.rm.isTradingHalted());
    r.rm.setCurrentTime(t_after_mirror_hours + 500); // cooldown 内必须拒绝恢复 (验证冷却门有效)
    EXPECT_FALSE(r.rm.checkAndRecover(&r.pf));
    EXPECT_TRUE(r.rm.isTradingHalted());

    r.rm.setCurrentTime(t_after_mirror_hours + 2000); // 过 cooldown
    EXPECT_TRUE(r.rm.checkAndRecover(&r.pf))
        << "preclose=0 镜像期数小时不得烧掉恢复预算, 第 1 次真实 REVERSIBLE halt 必须可恢复";
    EXPECT_FALSE(r.rm.isTradingHalted());

    // 第 2 次真实 halt 仍在 max_recovery_count=2 预算内恢复成功
    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    r.rm.setCurrentTime(t_after_mirror_hours + 5000);
    EXPECT_TRUE(r.rm.checkAndRecover(&r.pf));
    EXPECT_FALSE(r.rm.isTradingHalted());

    // 第 3 次超出 max_recovery_count=2 被预算门拒绝 → 证明上面两次恢复真实消费了预算 (非恒 true 假绿)
    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    r.rm.setCurrentTime(t_after_mirror_hours + 8000);
    EXPECT_FALSE(r.rm.checkAndRecover(&r.pf)) << "max_recovery_count=2 下第 3 次恢复必须因预算耗尽被拒";
    EXPECT_TRUE(r.rm.isTradingHalted());
}

TEST(FixDailyLoss, ValidPrecloseTriggersDailyLossAndUnrecoveredLossCannotAutoRecoverEvenDowngraded)
{
    FutuRiskMonitor rm;
    RecoveryConfig rc;
    rc.cooldown_ms = 1000;
    rc.check_interval_ms = 0;
    rc.max_recovery_count = 3;
    rc.pnl_recovery_ratio = 0.5;
    rc.recovery_threshold = 0.8;
    rm.setRecoveryConfig(rc);

    FutuPortfolio pf;
    pf.addContract("SHFE.ao2701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.resetDailyPnl(); // BOD pos_bod=0
    pf.seedDayAnchor("SHFE.ao2701", 100.0);
    // 买开 10 手 @100 (CF=-1000), 价格跌至 80 → 恒等式日亏 = 10*80 - 1000 = -200 (< -max_loss 100)
    pf.onTradeFill("SHFE.ao2701", true, 0, 10.0, 100.0);
    pf.setShadowFromEngine("SHFE.ao2701", 10.0, 0.0, 0.0);
    pf.markToMarket("SHFE.ao2701", 80.0);
    PortfolioParams p = pf.getParams();
    p.max_loss = 100.0;
    pf.setParams(p);
    ASSERT_FALSE(pf.hasInvalidCloseBasis());
    EXPECT_NEAR(pf.getTotalPnL(), -200.0, 1e-6);

    uint64_t fake_steady = 5'000'000;
    rm.setMonotonicClockForTest([&] { return fake_steady; });
    rm.setCurrentTime(100000);
    int loss_critical_cb = 0;
    rm.setAlertBridgeSink([&](const std::string& t, const std::string& d) {
        if (t == "LOSS_CRITICAL") {
            ++loss_critical_cb;
            EXPECT_NE(d.find("LOSS_CRITICAL"), std::string::npos);
        }
    });

    auto vs = rm.checkRiskLimits(&pf);
    ASSERT_FALSE(vs.empty());
    EXPECT_EQ(vs[0].type, RiskLimitType::DAILY_LOSS);
    RiskCategory cat = RiskCategory::REVERSIBLE;
    EXPECT_EQ(rm.determineActionWithCategory(vs, cat, false, false), RiskAction::HALT_TRADING);
    EXPECT_EQ(cat, RiskCategory::IRREVERSIBLE);
    for (int i = 0; i < 10; ++i)
        (void)rm.checkRiskLimits(&pf);
    EXPECT_EQ(loss_critical_cb, 1) << "LOSS_CRITICAL 进桥 sink 且持续大亏首次后 60s 节流";
    rm.haltTrading(cat, pf.getTotalPnL());
    EXPECT_TRUE(rm.isTradingHalted());
    EXPECT_FALSE(rm.canRecover(&pf)); // IRREVERSIBLE 不可自动恢复

    // 降级为 REVERSIBLE 场景 (如成本簿/锚抖动降级或人工降 REVERSIBLE): _was_loss_triggered 必须保留
    rm.clearIrreversible();
    rm.setCurrentTime(200000);
    auto vs2 = rm.checkRiskLimits(&pf);
    cat = RiskCategory::IRREVERSIBLE;
    EXPECT_EQ(rm.determineActionWithCategory(vs2, cat, true /*cost_basis_stale 触发降级*/, false), RiskAction::HALT_TRADING);
    EXPECT_EQ(cat, RiskCategory::REVERSIBLE);
    rm.haltTrading(RiskCategory::REVERSIBLE, pf.getTotalPnL()); // 2 参调用也经 _pending_loss_action 保留亏损标记

    // 超过 30s 冷却但 PnL 仍为 -200 未回落 → canRecover 必须拒绝, 恢复预算不减少
    rm.setCurrentTime(200000 + 60000);
    fake_steady += 60000;
    EXPECT_FALSE(rm.canRecover(&pf));
    EXPECT_FALSE(rm.checkAndRecover(&pf));
    EXPECT_FALSE(rm.isTradingHalted() == false); // 仍处 halt

    // 小幅回到 -150 (仍高于恢复线 min(0.5*200=100, 0.8*100=80)) 也拒绝
    pf.markToMarket("SHFE.ao2701", 85.0); // 10*85 - 1000 = -150
    EXPECT_FALSE(rm.canRecover(&pf));

    // 回落到 -20 (< 80 且 < 100) → 触发源消除允许恢复
    pf.markToMarket("SHFE.ao2701", 98.0); // 10*98 - 1000 = -20
    EXPECT_TRUE(rm.canRecover(&pf));
    EXPECT_TRUE(rm.checkAndRecover(&pf));
    EXPECT_FALSE(rm.isTradingHalted());
}

TEST(FixAlerts, AlertBridgeSinkReceivesEventsAnd60sEdgeThrottleWorks)
{
    FutuRiskMonitor rm;
    FutuPortfolio pf;
    pf.addContract("MA701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.resetDailyPnl();
    pf.seedDayAnchor("MA701", 100.0);
    pf.onPositionUpdate("MA701", 10.0);
    pf.markToMarket("MA701", 100.0); // gross_exposure = 10*1*100 = 1000 > max_exposure 500
    PortfolioParams p = pf.getParams();
    p.max_exposure = 500.0;
    p.max_loss = 0.0; // 单测 exposure
    pf.setParams(p);

    uint64_t fake_steady = 1'000'000;
    rm.setMonotonicClockForTest([&] { return fake_steady; });
    std::vector<std::pair<std::string, std::string>> sink;
    rm.setAlertBridgeSink([&](const std::string& t, const std::string& d) { sink.emplace_back(t, d); });

    auto count_type = [&](const std::string& t) {
        int n = 0;
        for (const auto& kv : sink) if (kv.first == t) ++n;
        return n;
    };

    rm.checkRiskLimits(&pf);
    EXPECT_EQ(count_type("EXPOSURE_BREACH"), 1);
    for (int i = 0; i < 20; ++i) {
        fake_steady += 1000;
        rm.checkRiskLimits(&pf);
    }
    EXPECT_EQ(count_type("EXPOSURE_BREACH"), 1) << "持续越限 60s 内节流只报首次";

    fake_steady += 60000; // 距上次 >60s
    rm.checkRiskLimits(&pf);
    EXPECT_EQ(count_type("EXPOSURE_BREACH"), 2);

    // 恢复合规 → 再次违规立即边沿重报 (不等 60s)
    pf.onPositionUpdate("MA701", 1.0);
    rm.checkRiskLimits(&pf);
    pf.onPositionUpdate("MA701", 10.0);
    fake_steady += 1000;
    rm.checkRiskLimits(&pf);
    EXPECT_EQ(count_type("EXPOSURE_BREACH"), 3);
    for (const auto& kv : sink) {
        if (kv.first == "EXPOSURE_BREACH") {
            EXPECT_NE(kv.second.find("EXPOSURE_BREACH"), std::string::npos);
            EXPECT_NE(kv.second.find("500"), std::string::npos);
        }
    }

    // broadcastRiskAlert 同样走桥 sink
    rm.broadcastRiskAlert("CUSTOM_BRIDGE", "hello detail");
    EXPECT_EQ(count_type("CUSTOM_BRIDGE"), 1);
}

//==============================================================================
// 7. B4-06/07 频控容量、max=0 不限速、非单调 prune、WARN case、RiskResume、BLOCK_SIDE
//==============================================================================

TEST(FixRateLimits, RingCapacityOver300OrderRateReachableMaxZeroUnlimitedAndNonMonotonicPrune)
{
    FutuRiskMonitor rm;
    RateLimits rl = rm.getRateLimits();
    rl.max_orders_per_sec = 400;   // 旧 256 环会封顶在 255 永不可达
    rl.max_cancels_per_sec = 0;    // 0 = 不限速
    rl.max_trades_per_sec = 0;
    rl.max_delta_change_per_sec = 0;
    rm.setRateLimits(rl);
    uint64_t rm_mono = 5'000'000;
    rm.setMonotonicClockForTest([&] { return rm_mono; }); // 频控环单调时钟固定, 高负载编译下不抖动过期
    rm.setCurrentTime(1'000'000);

    rm.recordOrders(399);
    EXPECT_EQ(rm.getOrdersPerSec(), 399u);
    EXPECT_TRUE(rm.checkRateLimits()); // 399 < 400 可再发
    auto vs0 = rm.checkRiskLimits(nullptr); // null 安全
    EXPECT_TRUE(vs0.empty());

    rm.recordCloseoutOrder(); // 第 400 笔 (closeout 发单接口计入 _order_times)
    EXPECT_EQ(rm.getOrdersPerSec(), 400u);
    EXPECT_FALSE(rm.checkRateLimits());

    FutuPortfolio pf;
    pf.addContract("MA701", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.resetDailyPnl();
    pf.seedDayAnchor("MA701", 100.0);
    auto vs = rm.checkRiskLimits(&pf);
    bool found_order_rate = false;
    for (const auto& v : vs) {
        if (v.type == RiskLimitType::ORDER_RATE) {
            found_order_rate = true;
            EXPECT_TRUE(std::isfinite(v.utilization)) << "max>0 才计算 utilization, 无 inf/NaN";
        }
        EXPECT_NE(v.type, RiskLimitType::CANCEL_RATE);
        EXPECT_NE(v.type, RiskLimitType::TRADE_RATE);
    }
    EXPECT_TRUE(found_order_rate) << "orders >= 400 时 ORDER_RATE 在 checkRiskLimits 可达";

    // max=0 的 CANCEL/TRADE 即便累计数百也判不限速且无除零
    for (int i = 0; i < 500; ++i) {
        rm.recordCancelRequest();
        rm.recordTrade();
    }
    auto vs2 = rm.checkRiskLimits(&pf);
    for (const auto& v : vs2) {
        EXPECT_NE(v.type, RiskLimitType::CANCEL_RATE);
        EXPECT_NE(v.type, RiskLimitType::TRADE_RATE);
    }

    // 非单调头阻塞尾部过期项修复: 单调域时间戳序列 [1000旧, 101000新, 500旧] 在 now=102000(cutoff=101000) 只剩 101000
    FutuRiskMonitor rm2;
    rm2.setRateLimits(rl);
    uint64_t mono2 = 1000;
    rm2.setMonotonicClockForTest([&] { return mono2; }); // record* 与裁剪统一使用 RM 单调时钟
    mono2 = 1000;
    rm2.recordOrder();
    mono2 = 101000;
    rm2.recordOrder();
    mono2 = 500;
    rm2.recordOrder();
    rm2.pruneRateWindows(102000); // 显式按单调时钟域 102000 裁剪 (cutoff=101000)
    EXPECT_EQ(rm2.getOrdersPerSec(), 1u) << "非单调尾部过期样本也必须被清除, 不因遇头未过期 break";
}

TEST(FixRiskCoordActions, WarnCaseHandledAndBlockSideSyncsRmAndCancelsStaleOrdersOnce)
{
    RiskRcRig r;
    r.pf.addContract("MA701", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.resetDailyPnl();
    r.pf.seedDayAnchor("MA701", 100.0);
    setBook(r.pf, "MA701", 100.0, 101.0, 100.5);
    r.rm.setCurrentTime(1'000'000);

    // WARN 路径: max_cancels_per_sec=2, 记录 2 个 cancel → CANCEL_RATE WARNING (非 BREACH) → RiskAction::WARN
    RateLimits rl = r.rm.getRateLimits();
    rl.max_cancels_per_sec = 2;
    rl.max_orders_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rl.max_delta_change_per_sec = 0;
    r.rm.setRateLimits(rl);
    r.rm.recordCancelRequest();
    r.rm.recordCancelRequest();
    EXPECT_TRUE(r.coord.checkRisk(&r.ctx, r.tick(true), false));
    EXPECT_EQ(r.coord.getWarnActionCount(), 1u);
    r.coord.checkRisk(&r.ctx, r.tick(true), false); // 持续窗口内限频, 不每 tick 刷计数
    EXPECT_EQ(r.coord.getWarnActionCount(), 1u);

    // BLOCK_SIDE_LONG 路径: 用 EXPSURE breach delta>0 独立 RM/组合
    RiskRcRig r2;
    r2.pf.addContract("MA701", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r2.pf.resetDailyPnl();
    r2.pf.seedDayAnchor("MA701", 100.0);
    r2.pf.onPositionUpdate("MA701", 10.0); // delta=+10
    setBook(r2.pf, "MA701", 100.0, 101.0, 100.0); // exposure=10*100=1000
    PortfolioParams p = r2.pf.getParams();
    p.max_exposure = 500.0; // exposure > 2*max → BREACH
    r2.pf.setParams(p);
    int cancels = 0;
    ApplicationDeps deps;
    deps.portfolio = &r2.pf; deps.risk_monitor = &r2.rm; deps.trading_state = &r2.ts;
    deps.order_router = &r2.router; deps.quote_chain = &r2.chain; deps.cfg = &r2.cfg;
    deps.cancel_all_quotes = [&](wtp::IUftStraCtx*) { ++cancels; };
    RiskCoordinator c2;
    c2.setDeps(deps);
    r2.rm.setCurrentTime(2'000'000);

    c2.checkRisk(&r2.ctx, r2.tick(true), false);
    EXPECT_TRUE(r2.rm.isLongBlocked()) << "BLOCK_SIDE_LONG 必须同步 rm.blockLong()";
    EXPECT_TRUE(r2.ts.long_blocked.load());
    EXPECT_EQ(r2.ts.qphase.load(), QuotingPhase::RISK_HALTED);
    EXPECT_GE(cancels, 1) << "BLOCK_SIDE 停报时必须撤存量挂单, 不留旧单在场内挨逆向";
}

TEST(FixRiskResume, ApplyOrderGuardAndCoordinatorPathAResetWidenAndRmQuoting)
{
    // ① IRREVERSIBLE 拒绝恢复时不污染 TS / riskWiden
    FutuRiskMonitor rm0;
    TradingState ts0;
    RiskWidenPolicy widen0;
    ts0.setQuotingPhase(QuotingPhase::RISK_HALTED);
    widen0.onHardWiden(0.95, 0.9);
    rm0.haltTrading(RiskCategory::IRREVERSIBLE, -1000.0);
    RiskResume::apply(ts0, rm0, widen0, nullptr, "unit-guard", nullptr);
    EXPECT_EQ(ts0.qphase.load(), QuotingPhase::RISK_HALTED);
    EXPECT_DOUBLE_EQ(widen0.multiplier(), 1.5);
    EXPECT_TRUE(rm0.isTradingHalted());

    // ② RiskCoordinator halted 分支路径 A (checkAndRecover 成功) 也走 RiskResume::apply: 清 riskWiden 与 RM 四件套
    RiskRcRig r;
    RecoveryConfig rc;
    rc.cooldown_ms = 100;
    rc.check_interval_ms = 0;
    rc.max_recovery_count = 3;
    r.rm.setRecoveryConfig(rc);
    r.pf.addContract("MA701", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.resetDailyPnl();
    r.pf.seedDayAnchor("MA701", 100.0);

    r.rm.setCurrentTime(1'000'000);
    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    r.rm.pauseQuoting();
    r.rm.blockLong();
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
    r.chain.riskWiden().onHardWiden(0.95, 0.9); // multiplier = 1.5

    r.rm.setCurrentTime(1'001'000); // 过 cooldown
    r.coord.checkRisk(&r.ctx, r.tick(true), false);

    EXPECT_FALSE(r.rm.isTradingHalted());
    EXPECT_FALSE(r.rm.isQuotingPaused()) << "路径 A 恢复必须调用 RM.resumeQuoting";
    EXPECT_FALSE(r.rm.isLongBlocked()) << "路径 A 恢复必须调用 RM.unblockLong";
    EXPECT_DOUBLE_EQ(r.chain.riskWiden().multiplier(), 1.0) << "路径 A 恢复必须 riskWiden().reset()";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL);
}

//==============================================================================
// 8. B4-01 / P-4 FutuPortfolio 公式、锁去嵌套数值等价与 shadow_stale
//==============================================================================

TEST(FixPortfolioBod, ReanchorIdempotentKeepsDailyPnlPlus50OnIntradayReconnect)
{
    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 1.0, 1.0, 1.0, 100.0, 30.0, 0.0); // mult=1
    pf.resetDailyPnl();       // 首启 pos=0, CF=0, pos_bod=0
    pf.seedDayAnchor("CZCE.MA701", 100.0);
    pf.reanchorPosBodAfterSync(20261223); // 首次重锚 pos_bod=0

    // 买 5 @100 → CF = -5*100 = -500, 现价 110 → 恒等式 (5*110 - 0*100)*1 - 500 = +50
    pf.onTradeFill("CZCE.MA701", true, 0, 5.0, 100.0);
    pf.onPositionUpdate("CZCE.MA701", 5.0);
    pf.markToMarket("CZCE.MA701", 110.0);
    ASSERT_NEAR(pf.getTotalPnL(), 50.0, 1e-9);

    // 盘中重连: 再次 markPositionRestorePending + reanchorPosBodAfterSync (同交易日)
    pf.markPositionRestorePending();
    EXPECT_TRUE(pf.hasInvalidCloseBasis()); // 恢复窗口内保守降级
    pf.reanchorPosBodAfterSync(20261223);

    EXPECT_DOUBLE_EQ(pf.getTotalPnL(), 50.0) << "盘中二次重锚不得把 BOD 改写成 5 而把日盈洗成 -450/-400";
    ContractState cs;
    ASSERT_TRUE(pf.getContractSnapshot("CZCE.MA701", cs));
    EXPECT_DOUBLE_EQ(cs.pos_bod, 0.0);
    EXPECT_DOUBLE_EQ(cs.day_cashflow, -500.0);
    EXPECT_FALSE(pf.hasInvalidCloseBasis());
}

TEST(FixPortfolioBod, OnPositionUpdateRefreshesPnlExposureFallbackAndShadowResolve)
{
    FutuPortfolio pf;
    pf.addContract("MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0); // mult=10
    pf.resetDailyPnl();
    pf.seedDayAnchor("MA701", 100.0);
    pf.markToMarket("MA701", 110.0);
    pf.setShadowFromEngine("MA701", 10.0, 0.0, 0.0);  // 首笔镜像建立当日 unrealized 锚 0
    pf.setShadowFromEngine("MA701", 10.0, 0.0, 20.0); // 引擎浮盈升至 20 → 当日 unrealized = 20
    pf.onPositionUpdate("MA701", 4.0); // position 10→4 (剩 40% unrealized)
    ContractState cs;
    ASSERT_TRUE(pf.getContractSnapshot("MA701", cs));
    EXPECT_NEAR(cs.unrealized_pnl, 8.0, 1e-9);
    EXPECT_NEAR(cs.daily_pnl, (4.0 * 110.0 - 0.0 * 100.0) * 10.0 + cs.day_cashflow, 1e-9);

    // last_price=0 时 exposure 用 mid=(bid+ask)/2 回退, 不归零从敞口风控消失
    pf.getContract("MA701")->last_price = 0.0;
    pf.getContract("MA701")->bid1 = 100.0;
    pf.getContract("MA701")->ask1 = 102.0;
    pf.getContract("MA701")->position = 4.0;
    double exp = pf.getContract("MA701")->exposure();
    EXPECT_NEAR(exp, 4.0 * 10.0 * 101.0, 1e-6);
    pf.publishPnLSnapshot();
    EXPECT_GT(pf.getTotalGrossExposure(), 0.0);

    // markShadowStale 普通成交不清除, resolveShadowStale 显式完整重同步才清
    pf.markShadowStale("MA701");
    EXPECT_TRUE(pf.hasStaleCostBasis());
    pf.onTradeFill("MA701", true, 0, 1.0, 101.0);
    EXPECT_TRUE(pf.hasStaleCostBasis()) << "普通单笔成交后 shadow_stale 不得自动乐观清除";
    pf.resolveShadowStale("MA701");
    EXPECT_FALSE(pf.hasStaleCostBasis());
}

TEST(FixPortfolioBod, RandomSequenceMatchesIndependentReferenceModel)
{
    struct RefC
    {
        double position = 0, hedge_ratio = 1, multiplier = 1, last_price = 0, prev_position = 0;
        double unrealized_pnl = 0, realized_pnl = 0, preclose = 0, pos_bod = 0, day_cashflow = 0;
        double bid1 = 0, ask1 = 0, daily_pnl = 0, target_position = 0;
        double shadow_net = 0, shadow_realized = 0, shadow_unrealized = 0, day_open_unrealized = 0;
        bool day_anchor_valid = false, anchor_valid = false, stale = false;

        double exposure() const
        {
            double px = last_price;
            if (!(px > 0)) {
                if (bid1 > 0 && ask1 > 0 && bid1 <= ask1) px = (bid1 + ask1) / 2.0;
                else if (bid1 > 0) px = bid1;
                else if (ask1 > 0) px = ask1;
            }
            if (!(px > 0)) return 0;
            return std::abs(position - target_position) * multiplier * px;
        }
        void updDaily()
        {
            if (anchor_valid && preclose > 0 && last_price > 0)
                daily_pnl = (position * last_price - pos_bod * preclose) * multiplier + day_cashflow;
            else
                daily_pnl = unrealized_pnl + realized_pnl;
        }
    };

    FutuPortfolio pf;
    const char* codes[3] = {"A1", "B2", "C3"};
    for (int i = 0; i < 3; ++i)
        pf.addContract(codes[i], 10.0 + i * 5.0, 0.5, 1.0 + 0.1 * i, 1000.0, 100.0, 0.0);
    pf.resetDailyPnl();
    pf.seedDayAnchor("A1", 100.0); // A1 有效锚, B2/C2 保持 preclose=0 镜像路径, 覆盖两条公式分支

    RefC ref[3];
    for (int i = 0; i < 3; ++i) {
        ref[i].multiplier = 10.0 + i * 5.0;
        ref[i].hedge_ratio = 1.0 + 0.1 * i;
        ref[i].target_position = 0.0;
        ref[i].pos_bod = 0.0;
        ref[i].anchor_valid = true;
    }
    ref[0].preclose = 100.0;

    auto near = [](double a, double b) {
        return std::abs(a - b) <= 1e-9 * std::max(1.0, std::abs(b));
    };

    std::mt19937 rng(20261223u);
    for (int step = 0; step < 2500; ++step) {
        int i = static_cast<int>(rng() % 3);
        const std::string code = codes[i];
        int op = static_cast<int>(rng() % 7);
        switch (op) {
        case 0: {
            double last = 95.0 + static_cast<double>(rng() % 2000) / 100.0;
            double b = last - 0.5, a = last + 0.5;
            double pc = (rng() % 4 == 0) ? 0.0 : (90.0 + (i * 7.0));
            feedTick(pf, code, last, b, a, pc);
            ref[i].last_price = last;
            ref[i].bid1 = b;
            ref[i].ask1 = a;
            if (ref[i].preclose <= 0 && pc > 0)
                ref[i].preclose = pc;
            ref[i].updDaily();
            break;
        }
        case 1: {
            double lp = 90.0 + static_cast<double>(rng() % 3000) / 100.0;
            pf.markToMarket(code, lp);
            if (lp > 0) ref[i].last_price = lp;
            ref[i].updDaily();
            break;
        }
        case 2: {
            bool is_long_side = (rng() % 2) != 0;
            int offset = static_cast<int>(rng() % 3);
            double vol = 1.0 + static_cast<double>(rng() % 10);
            double px = 95.0 + static_cast<double>(rng() % 1000) / 100.0;
            pf.onTradeFill(code, is_long_side, offset, vol, px);
            ref[i].prev_position = ref[i].position;
            const bool isOpen = (offset == 0);
            const bool is_buy = (is_long_side == isOpen);
            ref[i].day_cashflow += (is_buy ? -1.0 : 1.0) * vol * px * ref[i].multiplier;
            break;
        }
        case 3: {
            double net = static_cast<double>(static_cast<int>(rng() % 21) - 10);
            double real = static_cast<double>(static_cast<int>(rng() % 2000) - 1000);
            double unr = static_cast<double>(static_cast<int>(rng() % 1000));
            pf.setShadowFromEngine(code, net, real, unr);
            ref[i].shadow_net = net;
            ref[i].shadow_realized = real;
            if (!ref[i].day_anchor_valid) {
                ref[i].day_open_unrealized = unr;
                ref[i].day_anchor_valid = true;
            }
            double day_u = unr - ref[i].day_open_unrealized;
            ref[i].shadow_unrealized = day_u;
            ref[i].position = net;
            ref[i].realized_pnl = real;
            ref[i].unrealized_pnl = day_u;
            ref[i].updDaily();
            break;
        }
        case 4: {
            double new_pos = static_cast<double>(static_cast<int>(rng() % 21) - 10);
            pf.onPositionUpdate(code.c_str(), new_pos);
            const double prev_pos = ref[i].position;
            ref[i].prev_position = prev_pos;
            ref[i].position = new_pos;
            if (prev_pos != 0.0 && new_pos * prev_pos > 0.0)
                ref[i].unrealized_pnl = ref[i].unrealized_pnl * (new_pos / prev_pos);
            else
                ref[i].unrealized_pnl = 0.0;
            ref[i].updDaily();
            break;
        }
        case 5: {
            double pos = static_cast<double>(static_cast<int>(rng() % 15) - 7);
            pf.updatePosition(code, pos, 0.0);
            ref[i].position = pos;
            break;
        }
        default: {
            double net = static_cast<double>(static_cast<int>(rng() % 15) - 7);
            pf.resyncPosition(code, net);
            ref[i].prev_position = ref[i].position;
            ref[i].position = net;
            ref[i].updDaily();
            ref[i].stale = true;
            break;
        }
        }

        double td = 0, nd = 0, lx = 0, sx = 0, gx = 0, up = 0, tp = 0;
        for (int k = 0; k < 3; ++k) {
            ContractState cs;
            ASSERT_TRUE(pf.getContractSnapshot(codes[k], cs));
            const RefC& rc = ref[k];
            EXPECT_TRUE(near(cs.position, rc.position)) << "step=" << step << " code=" << codes[k] << " field=position";
            EXPECT_TRUE(near(cs.last_price, rc.last_price)) << "step=" << step << " field=last_price";
            EXPECT_TRUE(near(cs.bid1, rc.bid1)) << "step=" << step << " field=bid1";
            EXPECT_TRUE(near(cs.ask1, rc.ask1)) << "step=" << step << " field=ask1";
            EXPECT_TRUE(near(cs.prev_position, rc.prev_position)) << "step=" << step << " field=prev_position";
            EXPECT_TRUE(near(cs.unrealized_pnl, rc.unrealized_pnl)) << "step=" << step << " field=unrealized";
            EXPECT_TRUE(near(cs.realized_pnl, rc.realized_pnl)) << "step=" << step << " field=realized";
            EXPECT_TRUE(near(cs.daily_pnl, rc.daily_pnl)) << "step=" << step << " field=daily_pnl";
            EXPECT_TRUE(near(cs.day_cashflow, rc.day_cashflow)) << "step=" << step << " field=CF";
            EXPECT_DOUBLE_EQ(cs.pos_bod, rc.pos_bod);
            EXPECT_DOUBLE_EQ(cs.preclose, rc.preclose);

            td += rc.position * rc.hedge_ratio;
            double excess_pos = rc.position - rc.target_position;
            nd += excess_pos * rc.hedge_ratio;
            double exp = rc.exposure();
            gx += exp;
            if (excess_pos > 0) lx += exp;
            else if (excess_pos < 0) sx += exp;
            up += rc.unrealized_pnl;
            tp += rc.daily_pnl;
        }
        auto agg = pf.getAggregates();
        EXPECT_TRUE(near(agg.total_delta, td));
        EXPECT_TRUE(near(agg.net_delta, nd));
        EXPECT_TRUE(near(agg.gross_exposure, gx));
        EXPECT_TRUE(near(agg.total_exposure, std::max(lx, sx)));
        EXPECT_TRUE(near(agg.unrealized_pnl, up));
        EXPECT_TRUE(near(agg.total_pnl, tp));
    }
}

//==============================================================================
// 9. B4-09 SideFillBreaker 手数口径与 setConfig 加锁
//==============================================================================

TEST(FixSideFillBreaker, LotBasedThresholdAvoidsSplitOverTriggerAndCatchesSingleBigSweep)
{
    SideFillBreakerConfig cfg;
    cfg.max_consecutive_same_side = 20; // 阈值语义 = 20 手 (原笔数语义下拆单 5 笔必误触发)
    cfg.window_ms = 3000;
    cfg.pause_ms = 5000;
    SideFillBreaker b(cfg);

    // 拆单 5 笔 × 2 手 = 10 手 < 20 手阈值 → 不因拆成 5 笔而误熔断
    for (int i = 0; i < 5; ++i) {
        EXPECT_FALSE(b.onFill("MA701", true, 1000 + i * 50, true, 2.0)) << "第 " << (i + 1) << " 笔 2 手不应提前触发 20 手阈值";
        EXPECT_FALSE(b.isPaused("MA701", 1500));
    }
    // 单笔大扫货 50 手一笔成交 > 20 手阈值 → 第 1 笔立即触发 (旧按笔数只算 1 笔会漏掉!)
    EXPECT_TRUE(b.onFill("MA701", true, 2000, true, 50.0));
    EXPECT_TRUE(b.isPaused("MA701", 2001));

    // 旧 4 参兼容接口默认 qty=1 仍可用 (既有测试契约保持)
    SideFillBreakerConfig lc;
    lc.max_consecutive_same_side = 3;
    lc.pause_ms = 5000;
    SideFillBreaker legacy(lc);
    EXPECT_FALSE(legacy.onFill("AO", true, 100, true));
    EXPECT_FALSE(legacy.onFill("AO", true, 200, true));
    EXPECT_TRUE(legacy.onFill("AO", true, 300, true));

    // setConfig 与读侧并发安全冒烟
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        SideFillBreakerConfig c2 = cfg;
        for (int i = 0; i < 2000; ++i) {
            c2.max_window_qty = (i % 2 == 0) ? 15.0 : 25.0;
            b.setConfig(c2);
        }
        stop.store(true);
    });
    while (!stop.load()) {
        (void)b.isPaused("MA701", 3000);
        (void)b.config();
    }
    writer.join();
    SUCCEED();
}

//==============================================================================
// 10. CORE-12c portfolioStopLoss 对 0 净亏口径 + ARB 告警锁外回调/disable 持续监控
//==============================================================================

TEST(FixArbRisk, PortfolioStopLossUsesNetLossFromZeroNotProfitRetreatDrawdown)
{
    SpreadRiskManager rm;
    SpreadRiskConfig cfg;
    cfg.portfolio_stop_loss = 100000.0;
    rm.setConfig(cfg);

    // 早盘盈利 +100k → 回落到 0: peak-to-current drawdown 已达 100k, 但对 0 净亏为 0 → 绝不触发止损
    rm.updatePortfolioPnL(100000.0, 0.0);
    rm.updatePortfolioPnL(0.0, 0.0);
    EXPECT_DOUBLE_EQ(rm.getCurrentDrawdown(), 100000.0); // 遥测 drawdown 确实存在
    EXPECT_DOUBLE_EQ(rm.getPortfolioNetLoss(), 0.0);
    for (const auto& a : rm.generateAlerts())
        EXPECT_NE(a.type, RiskAlert::Type::STOP_LOSS) << "盈利 +10 万回吐到 0 不得触发对 0 止损";

    // 更强: +100k → -50k, peak drawdown = 150k (>stop_loss), 但净亏 50k < 0.8*stop_loss(80k) 也不触发 STOP_LOSS
    rm.updatePortfolioPnL(-30000.0, -20000.0);
    EXPECT_DOUBLE_EQ(rm.getCurrentDrawdown(), 150000.0);
    for (const auto& a : rm.generateAlerts())
        EXPECT_NE(a.type, RiskAlert::Type::STOP_LOSS);

    // 真实净亏 -110k 超线 → 触发 EMERGENCY 且 value=110000 (对 0 净亏金额)
    rm.updatePortfolioPnL(-60000.0, -50000.0);
    bool found_emg = false;
    for (const auto& a : rm.generateAlerts()) {
        if (a.type == RiskAlert::Type::STOP_LOSS && a.level == RiskAlert::Level::EMERGENCY) {
            found_emg = true;
            EXPECT_DOUBLE_EQ(a.value, 110000.0);
            EXPECT_DOUBLE_EQ(a.threshold, 100000.0);
        }
    }
    EXPECT_TRUE(found_emg);
    EXPECT_TRUE(rm.hasActivePortfolioStopLossAlert());

    // 净亏回落到 50k (≤0.8*100k) → 触发源消除, 恢复门允许
    rm.updatePortfolioPnL(-30000.0, -20000.0);
    EXPECT_FALSE(rm.hasActivePortfolioStopLossAlert());
}

TEST(FixArbRisk, AlertCallbackOutsidePairStatesSpinAndDisableKeepsDrawdownMonitoring)
{
    SpreadArbitrageManager mgr;
    FutuPortfolio pf;
    pf.addContract("INE.ec2701", 1.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.resetDailyPnl();
    pf.markToMarket("INE.ec2701", 100.0);
    pf.setShadowFromEngine("INE.ec2701", 1.0, -120000.0, 0.0); // 对 0 净亏 120k > stop_loss 100k
    pf.publishPnLSnapshot();

    mgr.setPortfolio(&pf);
    SpreadRiskConfig rc;
    rc.portfolio_stop_loss = 100000.0;
    mgr.setRiskConfig(rc);

    SpreadPairConfig pc;
    pc.pair_id = "p1";
    pc.leg1_code = "INE.ec2701";
    pc.leg2_code = "INE.ec2612";
    ASSERT_TRUE(mgr.addSpreadPair(pc));

    std::atomic<int> cb_count{0};
    mgr.setAlertCallback([&](const RiskAlert& a) {
        if (a.level == RiskAlert::Level::EMERGENCY) {
            // 回调内反查需要 _pair_states_spin 的接口: 若 checkRiskAlerts 仍持 _pair_states_spin 会自旋死锁
            auto all = mgr.getAllStates();
            (void)all;
            (void)mgr.getSpreadState("p1");
            ++cb_count;
        }
    });

    mgr.updateRiskMonitoringOnly();
    EXPECT_EQ(cb_count.load(), 1);
    for (int i = 0; i < 10; ++i)
        mgr.updateRiskMonitoringOnly();
    EXPECT_EQ(cb_count.load(), 1) << "持续 EMERGENCY 越限边沿闩锁去重, 不每 5ms 刷回调";

    // disable() 停新信号, 但 drawdown/止损监控继续计算 (回落消除后再越限仍能发出告警)
    mgr.disable();
    EXPECT_FALSE(mgr.isEnabled());
    pf.setShadowFromEngine("INE.ec2701", 1.0, -50000.0, 0.0);
    pf.publishPnLSnapshot();
    auto sigs_disabled = mgr.generateSignals(1000000ULL);
    EXPECT_TRUE(sigs_disabled.empty()) << "disable 期间不产生新信号";

    pf.setShadowFromEngine("INE.ec2701", 1.0, -130000.0, 0.0);
    pf.publishPnLSnapshot();
    mgr.generateSignals(1010000ULL); // 虽 disable, generateSignals 仍更新 PnL 并跑 checkRiskAlerts
    EXPECT_EQ(cb_count.load(), 2) << "disable 后止损触发源消除并再次越限, 回撤监控仍正常工作未被 disable 掐死";

    // enable/disable/isEnabled 多线程并发读写无数据竞争冒烟
    std::atomic<bool> stop{false};
    std::thread t1([&] {
        for (int i = 0; i < 2000; ++i) mgr.enable();
        stop.store(true, std::memory_order_release);
    });
    std::thread t2([&] {
        while (!stop.load(std::memory_order_acquire)) {
            mgr.disable();
            (void)mgr.isEnabled();
        }
    });
    t1.join();
    t2.join();
    mgr.enable();
    EXPECT_TRUE(mgr.isEnabled());
}

//==============================================================================
// 11. C3-03 AsyncArbitrageExecutor 日志格式化 & pushTick _waiting 门控唤醒时延
//==============================================================================

TEST(FixAsyncArbLog, FormattersAlignEveryFieldAndCarryHedgeLeg2Code)
{
    std::string s = AsyncArbitrageExecutor::formatAsyncArbSignalLog(
        "PAIR_X", true, "INE.ec2701", 3.0, 3550.5, false, "INE.ec2612", 4.0, 3560.25);
    EXPECT_NE(s.find("pair=PAIR_X"), std::string::npos);
    EXPECT_NE(s.find("side1=BUY leg1=INE.ec2701 qty1=3 price1=3550.5"), std::string::npos) << s;
    EXPECT_NE(s.find("side2=SELL leg2=INE.ec2612 qty2=4 price2=3560.25"), std::string::npos) << s;
    EXPECT_EQ(s.find("leg1=BUY"), std::string::npos);

    AsyncArbitrageExecutor::OrphanLeg leg{};
    leg.pair_id = "PAIR_EC";
    leg.leg1_req_id = 42;
    leg.leg1_code = "INE.ec2701";
    leg.leg2_code = "INE.ec2612";
    leg.leg1_is_buy = true;
    leg.leg1_qty = 3.0;
    leg.leg1_price = 3392.0;
    leg.timestamp = 1000;
    leg.delta_ratio = 0.25;

    std::string u = AsyncArbitrageExecutor::formatOrphanLegLog("URGENT", leg, 6100, 5000);
    EXPECT_NE(u.find("OrphanLeg URGENT:"), std::string::npos);
    EXPECT_NE(u.find("pair=PAIR_EC side=BUY leg1=INE.ec2701 qty=3 price=3392 age_ms=6100 limit_ms=5000 ratio=0.25 hedge_leg2=INE.ec2612"),
              std::string::npos) << u;
    // 严格确认对冲腿合约是 leg2_code 而不是 leg1_code 粘连
    EXPECT_NE(u.find("hedge_leg2=INE.ec2612"), std::string::npos);
    EXPECT_EQ(u.find("BUINE"), std::string::npos);

    // 驱动真实 processOrphanLegs 走 URGENT / HEDGE / DEFERRED 三分支日志路径不抛异常
    AsyncArbitrageExecutor exec;
    exec.setReplayNowUs(10'000'000ULL); // now=10s
    AsyncArbitrageExecutor::OrphanLeg urgent_leg = leg;
    urgent_leg.timestamp = 10'000'000ULL - 6000ULL * 1000ULL; // age 6000ms > force 5000ms → URGENT
    ASSERT_TRUE(exec.enqueueOrphanLeg(urgent_leg));
    int cb_calls = 0;
    size_t processed = exec.processOrphanLegs(
        [&](const std::string& pid, const std::string& code, bool is_buy, double qty, bool urg) -> bool {
            ++cb_calls;
            EXPECT_EQ(pid, "PAIR_EC");
            EXPECT_EQ(code, "INE.ec2612"); // 对冲合约必须是 leg2_code
            EXPECT_TRUE(urg);              // URGENT 分支 urgent=true
            (void)is_buy; (void)qty;
            return true;
        },
        3000 /*timeout_ms*/, 5000 /*force_ms*/, 0.0);
    EXPECT_EQ(processed, 1u);
    EXPECT_EQ(cb_calls, 1);
}

TEST(FixAsyncArbWake, PushTickWithWaitingGateStillProcessesWithin20ms)
{
    SpreadArbitrageManager mgr;
    SpreadPairConfig pc;
    pc.pair_id = "p_wake";
    pc.leg1_code = "A1";
    pc.leg2_code = "A2";
    ASSERT_TRUE(mgr.addSpreadPair(pc));

    AsyncArbitrageExecutor exec;
    exec.setArbitrageManager(&mgr);
    exec.start();
    ASSERT_TRUE(exec.isRunning());

    // 先等 arb 线程进入空闲 wait_for, 再 pushTick (检验 _waiting=true 时 notify 正常唤醒)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const uint64_t ts1 = 777001111ULL;
    exec.pushTick("A1", 100.0, ts1, 99.5, 100.5);

    bool seen1 = false;
    for (int i = 0; i < 20; ++i) { // 最多等 20ms
        if (mgr.getSpreadState("p_wake").last_update == ts1) { seen1 = true; break; }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    EXPECT_TRUE(seen1) << "pushTick 后 arb 线程应在 ≤20ms 内处理完该 tick (不丢唤醒)";

    // 连续高频 push (队列深度门控分支) 末帧也在 ≤20ms 内可见
    uint64_t ts_last = 0;
    for (int k = 0; k < 64; ++k) {
        ts_last = ts1 + 1000 + k;
        exec.pushTick("A1", 100.0 + k * 0.01, ts_last, 99.5, 100.5);
    }
    bool seen_last = false;
    for (int i = 0; i < 40; ++i) { // ≤20ms
        if (mgr.getSpreadState("p_wake").last_update == ts_last) { seen_last = true; break; }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    exec.stop();
    EXPECT_TRUE(seen_last);
}

//==============================================================================
// 12. D1-06 / CORE-08 ArbExecutionBridge 去除 undone 污染与无效 localid 过滤
//==============================================================================

TEST(FixArbBridge, AccountUndoneFromMMBookDoesNotSuppressArbOrderAtSamePrice)
{
    FutuPortfolio pf;
    pf.addContract("A", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    pf.addContract("B", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    UnifiedOrderTracker tracker;
    AsyncArbitrageExecutor exec; // 不开后台线程, pushTick 走回测同步路径且 _arb_manager=null 早退
    MockUftCtx ctx;
    ctx.undone_value = 100.0; // 账户上全是 MM 常驻挂单 undone → 旧代码 undone>0 恒真

    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.async_arb = &exec; deps.order_tracker = &tracker;
    deps.use_spread_arbitrage = true;
    ArbExecutionBridge bridge;
    bridge.setDeps(deps);

    wtp::WTSTickData* tick = makeTickObj("A", 100.0, 99.0, 101.0);

    // 第一笔 @100 → 发出后把 router 侧 arb 活跃单结掉 (模拟已成交/已撤), 而 MM undone 仍为 100
    ArbOrderRequest req;
    req.pair_id = std::string("P1");
    req.code = std::string("A");
    req.is_buy = true;
    req.price = 100.0;
    req.qty = 2.0;
    req.order_flag = 1;
    req.is_close = false;
    ASSERT_TRUE(exec.enqueueOrderRequest(req));
    bridge.onTick(&ctx, "A", tick, 1'000'000ULL);
    ASSERT_EQ(ctx.buy_calls, 1);
    ASSERT_EQ(ctx.buy_ids.size(), 1u);
    router.onOrderDone(ctx.buy_ids[0]); // router 已无 Source::ARBITRAGE 活跃单

    // 第二笔同价 @100: MM undone 仍 100, 但本策略 arb 无同价在途 → 旧 undone 逻辑会误吞, 新逻辑必须正常发出
    ASSERT_TRUE(exec.enqueueOrderRequest(req));
    bridge.onTick(&ctx, "A", tick, 1'010'000ULL);
    EXPECT_EQ(ctx.buy_calls, 2) << "MM 挂单造成的账户 undone 不得抑制 arb 发单 (D1-06)";

    tick->release();
}

TEST(FixArbBridge, OnlyValidLocalIdsAreTaggedAndTracked)
{
    FutuPortfolio pf;
    pf.addContract("A", 1.0, 1.0, 1.0, 100.0, 50.0, 0.0);
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    UnifiedOrderTracker tracker;
    AsyncArbitrageExecutor exec;
    MockUftCtx ctx;
    ctx.buy_batches = {
        {UINT32_MAX},               // 第一腿只回 [UINT_MAX] → 整腿失败, 绝不 tag/track UINT_MAX
        {UINT32_MAX, 88888u}        // 第二腿混合 [UINT_MAX, 88888] → 只 tag/track 88888
    };

    ApplicationDeps deps;
    deps.portfolio = &pf; deps.risk_monitor = &rm; deps.trading_state = &ts;
    deps.order_router = &router; deps.async_arb = &exec; deps.order_tracker = &tracker;
    deps.use_spread_arbitrage = true;
    ArbExecutionBridge bridge;
    bridge.setDeps(deps);

    wtp::WTSTickData* tick = makeTickObj("A", 100.0, 99.0, 101.0);
    ArbOrderRequest r1;
    r1.pair_id = std::string("P_BAD");
    r1.code = std::string("A");
    r1.is_buy = true; r1.price = 100.0; r1.qty = 2.0; r1.order_flag = 1;
    ASSERT_TRUE(exec.enqueueOrderRequest(r1));

    ArbOrderRequest r2 = r1;
    r2.pair_id = std::string("P_MIX");
    r2.price = 101.0;
    ASSERT_TRUE(exec.enqueueOrderRequest(r2));

    bridge.onTick(&ctx, "A", tick, 1'000'000ULL);
    EXPECT_EQ(ctx.buy_calls, 2);

    std::string pair_tag;
    EXPECT_FALSE(exec.consumePairTag(UINT32_MAX, pair_tag)) << "UINT_MAX 绝不可被当作有效套利腿打 pair 标签";
    ASSERT_TRUE(exec.consumePairTag(88888u, pair_tag));
    EXPECT_EQ(pair_tag, "P_MIX");
    EXPECT_EQ(tracker.getOrderCount(), 1u) << "tracker 里只应录入有效 id 88888, 不含 [UINT_MAX]";

    tick->release();
}

