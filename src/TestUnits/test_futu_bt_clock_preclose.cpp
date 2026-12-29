/*
 * test_futu_bt_clock_preclose.cpp
 * 报告遗留一-4 (回测统一只读回放时钟) 与 一-5 (首拍 preclose 播种顺序) 回归单测。
 *
 * 覆盖：
 *  1) FutuQuoter::effectiveNowLocked 在回放模式下不叠加真实 steady 推进差、不回退真实墙钟；实盘模式保持原推进语义；
 *  2) FutuQuoter::reconcileSlotsWithTracker 槽位 miss 宽限期在回放模式下按回放时钟推进（精确 2000ms 边界），实盘仍记 steady 时刻；
 *  3) StrategyCoordinator maintSteadyNowMs / requoteWallNowMs 回放模式纯回放域，且单测 _test_steady_ms / _test_requote_wall_ms 恒最高优先；
 *  4) CloseoutExecutor monotonicNowMs 优先级 (_clock_fn 单测 > _replay_clock_fn 回测 > steadyNowMs 实盘) 与 0 哨兵钳制；
 *  5) FutuRiskMonitor closeout 重试退避 (checkCloseoutRetry) 在 _closeout_replay_clock 下严格按 _current_time 回放时间差触发，不受真实时钟影响；
 *  6) CloseoutOrchestrator 回放模式下 resolveTimerHms 不读真实 wallHhmmNow，而按回放时间换算 HHMM；
 *  7) UftFutuMmStrategy::handleMarketDataUpdate 首拍 markToMarket 前先播种 tick->preclose()，消除假「日锚缺失」一次性告警锁存，
 *     且数据源真无 preclose 时原告警与 hasInvalidCloseBasis 抑制链仍保留；
 *  8) UftFutuMmStrategy::updateBacklogGauge 回测恒保持 backlog level 0（即使人为预置 level 1 也归零），实盘 offset 分支仍会产生降级。
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSDataDef.hpp"
#include "../Share/TimeUtils.hpp"
#include "../WtFutuCore/closeout/CloseoutExecutor.h"
#include "../WtFutuCore/closeout/CloseoutOrchestrator.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../WtFutuCore/risk/RiskCoordinator.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/core/UftFutuMmStrategy.h"

namespace futu
{

struct FutuBtClockTestAccess
{
    // ---- FutuQuoter ----
    static uint64_t quoterEffectiveNow(FutuQuoter& q) { return q.effectiveNowLocked(); }
    static void setQuoterLastNow(FutuQuoter& q, uint64_t biz_now, uint64_t steady_now)
    {
        q._last_quote_now_ms = biz_now;
        q._last_quote_steady_ms = steady_now;
    }
    static void seedQuoterSlotMiss(FutuQuoter& q, uint32_t localid)
    {
        q._ob_bid_level.order_ids.push_back(localid);
        q._order_id_to_level[localid] = {FutuQuoter::OrderLevelInfo::KIND_B2_LEVEL, 0, true};
    }
    static uint64_t quoterMissSince(FutuQuoter& q, uint32_t localid)
    {
        auto it = q._slot_miss_since.find(localid);
        return it == q._slot_miss_since.end() ? 0ULL : it->second;
    }

    // ---- StrategyCoordinator ----
    static uint64_t coordMaintNow(const StrategyCoordinator& c) { return c.maintSteadyNowMs(); }
    static uint64_t coordRequoteNow(const StrategyCoordinator& c) { return c.requoteWallNowMs(); }
    static void setCoordLastTickBizMs(StrategyCoordinator& c, uint64_t ms) { c._last_tick_biz_ms = ms; }

    // ---- CloseoutExecutor / RiskCoordinator ----
    static uint64_t execNow(const CloseoutExecutor& ex) { return ex.monotonicNowMs(); }
    static uint64_t riskCoordNow(const RiskCoordinator& rc) { return rc.monotonicNowMs(); }

    // ---- FutuRiskMonitor ----
    static uint64_t rmNow(const FutuRiskMonitor& rm) { return rm.monotonicNowMs(); }
    static void setCloseoutFailedState(FutuRiskMonitor& rm, uint64_t fail_time_ms, uint32_t interval_ms, uint32_t max_retries)
    {
        RecursiveSpinGuard _g(rm._halt_domain_lock);
        rm._closeout_state.state = CloseoutSub::FAILED;
        rm._closeout_state.fail_time = fail_time_ms;
        rm._closeout_state.retry_interval_ms = interval_ms;
        rm._closeout_state.max_retries = max_retries;
        rm._closeout_state.retry_count = 0;
        rm._closeout_state.max_retry_reported = false;
    }

    // ---- CloseoutOrchestrator ----
    static uint32_t orchResolveHms(const CloseoutOrchestrator& o, wtp::IUftStraCtx* ctx, uint64_t now_ms)
    {
        return o.resolveTimerHms(ctx, now_ms);
    }
    static void orchSetNowMs(CloseoutOrchestrator& o, uint64_t ms) { o._now_ms = ms; }

    // ---- UftFutuMmStrategy ----
    static void setupPortfolio(UftFutuMmStrategy& s, const std::string& code, double mult)
    {
        s._portfolio = std::make_unique<FutuPortfolio>();
        s._portfolio->addContract(code, mult, 1.0, 1.0, 50.0, 30.0, 0.0);
    }
    static void callMarketDataUpdate(UftFutuMmStrategy& s, const char* code, wtp::WTSTickData* t, double mid)
    {
        s.handleMarketDataUpdate(code, t, mid);
    }
    static void callBacklogGauge(UftFutuMmStrategy& s) { s.updateBacklogGauge(); }
    static void setStrategyBacktest(UftFutuMmStrategy& s, bool bt) { s._is_backtest = bt; }
    static void setStrategyExchangeTime(UftFutuMmStrategy& s, uint64_t ms)
    {
        s._exchange_time_ms.store(ms, std::memory_order_relaxed);
    }
    static void ensureCoordinator(UftFutuMmStrategy& s)
    {
        if (!s._coordinator)
            s._coordinator = std::make_unique<StrategyCoordinator>();
    }
    static FutuPortfolio* portfolio(UftFutuMmStrategy& s) { return s._portfolio.get(); }
    static StrategyCoordinator* coordinator(UftFutuMmStrategy& s) { return s._coordinator.get(); }
    static void setBacklogOffsetMin(UftFutuMmStrategy& s, int64_t v) { s._backlog_offset_min_ms = v; }
    static void subBacklogOffsetMin(UftFutuMmStrategy& s, int64_t v) { s._backlog_offset_min_ms -= v; }
    static void seedErrorState(UftFutuMmStrategy& s, uint32_t streak, uint32_t err_count, uint64_t last_err_ms)
    {
        s._error_decay_replay_clock = true; // 模拟装配层回测开启的生产回放衰减模式
        s._trading_state.qphase.store(QuotingPhase::NORMAL, std::memory_order_release);
        s._error_pause_streak.store(streak, std::memory_order_release);
        s._order_error_count.store(err_count, std::memory_order_release);
        s._last_order_error_steady_ms.store(last_err_ms, std::memory_order_release);
    }
    static void callErrorDecay(UftFutuMmStrategy& s) { s.maybeDecayErrorQuotingState(); }
    static bool errorStateCleared(const UftFutuMmStrategy& s)
    {
        return s._error_pause_streak.load() == 0 && s._order_error_count.load() == 0;
    }
};

} // namespace futu

using namespace futu;

namespace
{

class BtClockMockCtx : public wtp::IUftStraCtx
{
public:
    BtClockMockCtx() : wtp::IUftStraCtx("bt_clock_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20260608; }
    uint32_t stra_get_time() override { return mock_time; }
    uint32_t stra_get_secs() override { return 0; }

    bool stra_cancel(uint32_t localid) override
    {
        cancel_ids.push_back(localid);
        return true;
    }
    wtp::OrderIDs stra_cancel_all(const char*) override { return {}; }

    wtp::OrderIDs stra_buy(const char*, double, double, int = 0) override { return {}; }
    wtp::OrderIDs stra_sell(const char*, double, double, int = 0) override { return {}; }
    uint32_t stra_exit_long(const char*, double, double, bool = false, int = 0) override { return 0; }
    uint32_t stra_exit_short(const char*, double, double, bool = false, int = 0) override { return 0; }
    std::pair<uint32_t, uint32_t> stra_quote(const char*, double, double, double, double, const char* = "") override { return {0, 0}; }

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

    uint32_t mock_time = 145530;
    std::vector<uint32_t> cancel_ids;
};

QuoterConfig minimalQuoterCfg(const std::string& code)
{
    QuoterConfig cfg;
    cfg.code = code;
    cfg.base_spread = 2.0;
    cfg.base_qty = 3.0;
    cfg.tick_size = 1.0;
    cfg.quote_mode = QuoteMode::B2;
    return cfg;
}

} // namespace

// 1) FutuQuoter effectiveNowLocked 域
TEST(FutuBtClock, QuoterEffectiveNowPureReplayVsLiveSteady)
{
    const uint64_t base = 1780882200000ULL;
    const uint64_t now_steady = futu::steadyNowMs();

    // 实盘默认模式: 最近业务 now + steady 推进差 (此处基准设在 1000ms 前 → 返回值 >= base+1000)
    FutuQuoter q_live;
    FutuBtClockTestAccess::setQuoterLastNow(q_live, base, now_steady >= 1000 ? now_steady - 1000 : 0);
    EXPECT_GE(FutuBtClockTestAccess::quoterEffectiveNow(q_live), base + 900);

    // 回测回放模式: 严格等于 _last_quote_now_ms，真实 sleep 25ms 后仍分毫不动
    std::atomic<uint64_t> replay_fb{base + 7777};
    FutuQuoter q_bt;
    FutuBtClockTestAccess::setQuoterLastNow(q_bt, base, now_steady >= 1000 ? now_steady - 1000 : 0);
    q_bt.setReplayClockMode(true, [&]() { return replay_fb.load(); });
    EXPECT_EQ(FutuBtClockTestAccess::quoterEffectiveNow(q_bt), base);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(FutuBtClockTestAccess::quoterEffectiveNow(q_bt), base);

    // 回测无 refreshQuotes 基准 (_last_quote_now_ms==0): 用注入回放源而非 wallNowMs (~1.79e12 真实墙钟)
    FutuQuoter q_bt_no_q;
    q_bt_no_q.setReplayClockMode(true, [&]() { return replay_fb.load(); });
    EXPECT_EQ(FutuBtClockTestAccess::quoterEffectiveNow(q_bt_no_q), base + 7777);
    replay_fb.store(0);
    EXPECT_EQ(FutuBtClockTestAccess::quoterEffectiveNow(q_bt_no_q), 0ULL); // 绝不混入真实墙钟
}

// 2) FutuQuoter 槽位 miss 宽限期用回放时钟精确推进
TEST(FutuBtClock, QuoterSlotMissGraceUsesReplayClock)
{
    BtClockMockCtx ctx;
    UnifiedOrderTracker tracker; // 空 tracker → 槽位 1001 为 tracker-miss

    // 回测回放模式: miss 时刻记录为回放时钟值 (1.78e12 域, 而 Linux 真实 steadyNowMs 为 ~2e8 量级, 域可明确区分)
    std::atomic<uint64_t> fake_replay{1700000000000ULL};
    FutuQuoter q_bt;
    q_bt.init(minimalQuoterCfg("SHFE.ag2608"));
    q_bt.setOrderTracker(&tracker);
    q_bt.setReconcileGraceMs(2000);
    q_bt.setReplayClockMode(true, [&]() { return fake_replay.load(); });
    FutuBtClockTestAccess::seedQuoterSlotMiss(q_bt, 1001);

    q_bt.reconcileSlotsWithTracker(&ctx);
    ASSERT_EQ(ctx.cancel_ids.size(), 1u); // 首次 miss 发一次防御性撤单
    EXPECT_EQ(ctx.cancel_ids[0], 1001u);
    EXPECT_EQ(FutuBtClockTestAccess::quoterMissSince(q_bt, 1001), 1700000000000ULL);
    EXPECT_TRUE(q_bt.isMyOrder(1001)); // 首轮仍在槽

    // 回放只推进 1999ms → 未达 2000ms 宽限, 槽位仍保留且不再重复撤
    fake_replay.store(1700000001999ULL);
    q_bt.reconcileSlotsWithTracker(&ctx);
    EXPECT_TRUE(q_bt.isMyOrder(1001));
    EXPECT_EQ(ctx.cancel_ids.size(), 1u);

    // 回放推进满 2000ms → 精确清除槽位
    fake_replay.store(1700000002000ULL);
    q_bt.reconcileSlotsWithTracker(&ctx);
    EXPECT_FALSE(q_bt.isMyOrder(1001));

    // 实盘默认模式: miss 时刻仍是真实 steadyNowMs 域
    FutuQuoter q_live;
    q_live.init(minimalQuoterCfg("SHFE.ag2608"));
    q_live.setOrderTracker(&tracker);
    q_live.setReconcileGraceMs(2000);
    FutuBtClockTestAccess::seedQuoterSlotMiss(q_live, 2002);
    const uint64_t t0 = futu::steadyNowMs();
    q_live.reconcileSlotsWithTracker(&ctx);
    const uint64_t t1 = futu::steadyNowMs();
    const uint64_t since = FutuBtClockTestAccess::quoterMissSince(q_live, 2002);
    EXPECT_GE(since, t0);
    EXPECT_LE(since, t1);
}

// 3) StrategyCoordinator 维护/补挂时钟域与测试钩子优先级
TEST(FutuBtClock, CoordinatorClockDomainsAndTestHookPriority)
{
    StrategyCoordinator c;
    const uint64_t biz = 1780882205000ULL;
    FutuBtClockTestAccess::setCoordLastTickBizMs(c, 0);
    // 通过 setExchangeTime 设置回放基准, 未 processTick 前 _last_tick_biz_ms==0 → 回退 _last_exchange_time_ms
    c.setExchangeTime(biz);
    c.setReplayClockMode(true);
    EXPECT_EQ(FutuBtClockTestAccess::coordMaintNow(c), biz);
    EXPECT_EQ(FutuBtClockTestAccess::coordRequoteNow(c), biz);

    // 单测显式注入恒最高优先
    c.setSteadyClockForTest([]() { return 111222ULL; });
    c.setRequoteClockForTest([]() { return 333444ULL; });
    EXPECT_EQ(FutuBtClockTestAccess::coordMaintNow(c), 111222ULL);
    EXPECT_EQ(FutuBtClockTestAccess::coordRequoteNow(c), 333444ULL);

    // 实盘默认模式 (未开 replay 模式): maint 用真实 steadyNowMs 夹逼, requote 用真实本地时间夹逼
    StrategyCoordinator live_c;
    live_c.setExchangeTime(biz); // 即便注入了 exchangeTime, 实盘模式 maint 也不用它
    const uint64_t st0 = futu::steadyNowMs();
    const uint64_t mv = FutuBtClockTestAccess::coordMaintNow(live_c);
    const uint64_t st1 = futu::steadyNowMs();
    EXPECT_GE(mv, st0);
    EXPECT_LE(mv, st1);
    EXPECT_NE(mv, biz);

    const uint64_t w0 = static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
    const uint64_t wv = FutuBtClockTestAccess::coordRequoteNow(live_c);
    const uint64_t w1 = static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
    EXPECT_GE(wv, w0);
    EXPECT_LE(wv, w1);
}

// 4) CloseoutExecutor monotonicNowMs 优先级与哨兵钳制
TEST(FutuBtClock, CloseoutExecutorClockSourcePriority)
{
    CloseoutExecutor ex;
    std::atomic<uint64_t> replay_ms{1780882200000ULL};
    ex.setReplayClockSource([&]() { return replay_ms.load(); });

    EXPECT_EQ(FutuBtClockTestAccess::execNow(ex), 1780882200000ULL);
    replay_ms.store(0);
    EXPECT_EQ(FutuBtClockTestAccess::execNow(ex), 1ULL); // 0 哨兵保护 → 钳制为 1, 不回退 steady

    // 单测显式钩子优先级高于回放源
    ex.setMonotonicClockForTest([]() { return 999888ULL; });
    EXPECT_EQ(FutuBtClockTestAccess::execNow(ex), 999888ULL);

    // 清空回放源后回到真实 steady 域
    CloseoutExecutor live_ex;
    const uint64_t t0 = futu::steadyNowMs();
    const uint64_t v = FutuBtClockTestAccess::execNow(live_ex);
    const uint64_t t1 = futu::steadyNowMs();
    EXPECT_GE(v, t0);
    EXPECT_LE(v, t1);
}

// 5) FutuRiskMonitor closeout 重试退避按回放时间推进
TEST(FutuBtClock, RiskMonitorCloseoutRetryUsesReplayTime)
{
    FutuRiskMonitor rm;
    rm.setCloseoutReplayClock(true);
    const uint64_t fail_t = 1780882200000ULL;
    FutuBtClockTestAccess::setCloseoutFailedState(rm, fail_t, 2000, 3);
    rm.setCurrentTime(fail_t);

    // 时钟读数精确等于 _current_time, 与真实 steadyNowMs 域完全不同
    EXPECT_EQ(FutuBtClockTestAccess::rmNow(rm), fail_t);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(FutuBtClockTestAccess::rmNow(rm), fail_t); // 真实时间流逝不改变 closeout 计时

    // 回放时间 +1999ms: 不到退避间隔不重试
    rm.setCurrentTime(fail_t + 1999);
    EXPECT_FALSE(rm.checkCloseoutRetry(12345)); // 外部混杂参数按 CORE-11c 契约忽略

    // 回放时间 +2000ms: 到点转 RETRYING 并返回 true
    rm.setCurrentTime(fail_t + 2000);
    EXPECT_TRUE(rm.checkCloseoutRetry(1));

    // 单测注入 _clock_fn 仍最高优先
    rm.setMonotonicClockForTest([]() { return 555666ULL; });
    EXPECT_EQ(FutuBtClockTestAccess::rmNow(rm), 555666ULL);
}

// 6) CloseoutOrchestrator 回放模式 timer HHMM 解析不读真实墙钟
TEST(FutuBtClock, OrchestratorReplayResolveTimerHms)
{
    CloseoutOrchestrator orch;
    orch.setReplayClockMode(true);
    BtClockMockCtx ctx;

    // ctx 有回放时间时优先取 ctx->stra_get_time() (即使传入 now_ms 是 >1e11 的真实墙钟 epoch ms 也不取 wallHhmmNow)
    ctx.mock_time = 145530;
    EXPECT_EQ(FutuBtClockTestAccess::orchResolveHms(orch, &ctx, 1798203000000ULL), 145530u);

    // ctx 无时间时按回放 epoch ms 的当日分钟数换算 HHMM (不读真实墙钟)
    ctx.mock_time = 0;
    const uint64_t base_ms = (14ULL * 3600ULL + 30ULL * 60ULL) * 1000ULL + 12345ULL; // 当日 14:30:12.345
    FutuBtClockTestAccess::orchSetNowMs(orch, base_ms);
    EXPECT_EQ(FutuBtClockTestAccess::orchResolveHms(orch, &ctx, 0), 1430u);

    // 实盘模式保持原 wallHhmmNow 分支 (now_ms > 1e11 时返回当前真实 wallHhmmNow)
    CloseoutOrchestrator live_orch;
    EXPECT_EQ(FutuBtClockTestAccess::orchResolveHms(live_orch, &ctx, 1798203000000ULL), futu::wallHhmmNow());
}

// 7) 一-5: 首拍 preclose 先播种消除假告警锁存; 真无 preclose 时原告警与抑制锚仍保留
TEST(FutuBtClock, FirstTickPrecloseSeededBeforeMarkToMarket)
{
    const std::string code = "INE.ec2607";

    wtp::WTSTickStruct ts{};
    ts.pre_close = 3850.0;
    ts.price = 3900.0;
    ts.bid_prices[0] = 3900.0;
    ts.ask_prices[0] = 3902.0;
    wtp::WTSTickData tick;
    tick.getTickStruct() = ts;

    // A) 对照反例 (旧顺序: 先 markToMarket 不播种): 证明本测试构造确实处于「anchor 已就绪、preclose 未填」的触发条件
    {
        FutuPortfolio p_old_order;
        p_old_order.addContract(code, 15.0, 1.0, 1.0, 50.0, 30.0, 0.0);
        ContractState* cs = p_old_order.getContract(code);
        ASSERT_NE(cs, nullptr);
        cs->position = 2.0;
        cs->pos_bod = 2.0;
        cs->close_basis_anchor_valid = true;
        cs->preclose = 0.0;
        cs->close_basis_missing_warned = false;
        p_old_order.markToMarket(code, 3901.0); // 旧顺序直接 markToMarket → 消耗一次性告警锁存
        EXPECT_TRUE(cs->close_basis_missing_warned);
        EXPECT_DOUBLE_EQ(cs->preclose, 0.0);
    }

    // B) 新生产路径 handleMarketDataUpdate: 先 seedDayAnchor(tick->preclose) 再 markToMarket → 不触发假锁存, 直接恒等式口径
    {
        UftFutuMmStrategy s("bt_preclose_ut");
        FutuBtClockTestAccess::setupPortfolio(s, code, 15.0);
        FutuPortfolio* pf = FutuBtClockTestAccess::portfolio(s);
        ContractState* cs = pf->getContract(code);
        ASSERT_NE(cs, nullptr);
        cs->position = 2.0;
        cs->pos_bod = 2.0;
        cs->close_basis_anchor_valid = true;
        cs->preclose = 0.0;
        cs->close_basis_missing_warned = false;
        cs->day_cashflow = 0.0;

        FutuBtClockTestAccess::callMarketDataUpdate(s, code.c_str(), &tick, 3901.0);
        EXPECT_DOUBLE_EQ(cs->preclose, 3850.0);
        EXPECT_FALSE(cs->close_basis_missing_warned); // 假告警锁存未被消耗!
        // markToMarket 写 last_price=mid=3901 → (2*3901 - 2*3850)*15 = 51*30 = 1530
        EXPECT_DOUBLE_EQ(cs->daily_pnl, (2.0 * 3901.0 - 2.0 * 3850.0) * 15.0);
        EXPECT_FALSE(pf->hasInvalidCloseBasis()); // 日亏基准已有效可用
    }

    // C) 外部已播种值优先不被覆盖 (seedDayAnchor 仅在 preclose<=0 时写入)
    {
        UftFutuMmStrategy s("bt_preclose_ext_ut");
        FutuBtClockTestAccess::setupPortfolio(s, code, 15.0);
        ContractState* cs = FutuBtClockTestAccess::portfolio(s)->getContract(code);
        cs->preclose = 3800.0;
        cs->close_basis_anchor_valid = true;
        cs->pos_bod = 1.0;
        cs->position = 1.0;
        FutuBtClockTestAccess::callMarketDataUpdate(s, code.c_str(), &tick, 3901.0);
        EXPECT_DOUBLE_EQ(cs->preclose, 3800.0);
        EXPECT_FALSE(cs->close_basis_missing_warned);
    }

    // D) 数据源真无 preclose (tick->preclose()==0 且外部未播种): 真告警仍触发一次, hasInvalidCloseBasis 仍为 true (D1 抑制链不变)
    {
        wtp::WTSTickStruct ts0{};
        ts0.pre_close = 0.0;
        ts0.price = 3900.0;
        wtp::WTSTickData tick0;
        tick0.getTickStruct() = ts0;

        UftFutuMmStrategy s("bt_preclose_missing_ut");
        FutuBtClockTestAccess::setupPortfolio(s, code, 15.0);
        FutuPortfolio* pf = FutuBtClockTestAccess::portfolio(s);
        ContractState* cs = pf->getContract(code);
        cs->pos_bod = 1.0;
        cs->position = 1.0;
        cs->preclose = 0.0;
        cs->close_basis_anchor_valid = true;
        cs->close_basis_missing_warned = false;

        FutuBtClockTestAccess::callMarketDataUpdate(s, code.c_str(), &tick0, 3901.0);
        EXPECT_DOUBLE_EQ(cs->preclose, 0.0);
        EXPECT_TRUE(cs->close_basis_missing_warned); // 真缺失告警保留!
        EXPECT_TRUE(pf->hasInvalidCloseBasis());
    }
}

// 8) 一-4: backlog 回测恒 0, 实盘 offset 差分支仍工作
TEST(FutuBtClock, BacklogGaugeBacktestDisabledLiveActive)
{
    UftFutuMmStrategy s("bt_backlog_ut");
    FutuBtClockTestAccess::ensureCoordinator(s);
    StrategyCoordinator* coord = FutuBtClockTestAccess::coordinator(s);
    ASSERT_NE(coord, nullptr);
    FutuBtClockTestAccess::setStrategyBacktest(s, true);

    // 人为预置 coordinator backlog level=1, 回测模式下 updateBacklogGauge 应清回 0 并始终保持 0
    ASSERT_EQ(coord->setBacklog(1500), 1);
    for (int i = 0; i < 50; ++i) {
        FutuBtClockTestAccess::setStrategyExchangeTime(s, 1000000ULL + i); // 与真实墙钟差 ~1.79e12ms
        FutuBtClockTestAccess::callBacklogGauge(s);
        EXPECT_EQ(coord->backlogLevel(), 0);
    }

    // 实盘模式: 固定 _backlog_offset_min_ms 基准后令 offset 增大 >1000ms → 仍按原逻辑升 level 1
    FutuBtClockTestAccess::setStrategyBacktest(s, false);
    FutuBtClockTestAccess::setBacklogOffsetMin(s, std::numeric_limits<int64_t>::max());
    FutuBtClockTestAccess::setStrategyExchangeTime(s, static_cast<uint64_t>(TimeUtils::getLocalTimeNow() - 5000));
    FutuBtClockTestAccess::callBacklogGauge(s); // 首轮确定 min_offset 基准, backlog≈0
    // 模拟回放时间不变而真实墙钟/调度继续推进: 直接把 min_offset 往过去拨 5000ms (等价于 offset 增大 5000ms)
    FutuBtClockTestAccess::subBacklogOffsetMin(s, 5000);
    FutuBtClockTestAccess::callBacklogGauge(s);
    EXPECT_GE(coord->backlogLevel(), 1); // 实盘原算法未被削弱
}

// 9) RiskCoordinator 强平节流时钟源优先级与回测错误衰减回放时钟
TEST(FutuBtClock, RiskCoordinatorClockSourceAndBacktestErrorDecay)
{
    RiskCoordinator rc;
    std::atomic<uint64_t> replay_ms{1780882200000ULL};
    rc.setReplayClockSource([&]() { return replay_ms.load(); });
    EXPECT_EQ(FutuBtClockTestAccess::riskCoordNow(rc), 1780882200000ULL);
    replay_ms.store(0);
    EXPECT_EQ(FutuBtClockTestAccess::riskCoordNow(rc), 1ULL);
    rc.setMonotonicClockForTest([]() { return 777888ULL; });
    EXPECT_EQ(FutuBtClockTestAccess::riskCoordNow(rc), 777888ULL);

    RiskCoordinator live_rc;
    const uint64_t t0 = futu::steadyNowMs();
    const uint64_t v = FutuBtClockTestAccess::riskCoordNow(live_rc);
    const uint64_t t1 = futu::steadyNowMs();
    EXPECT_GE(v, t0);
    EXPECT_LE(v, t1);

    // 回测错误计数 30s 衰减按 _exchange_time_ms 回放推进 (真实 sleep 不触发衰减)
    UftFutuMmStrategy s("bt_err_decay_ut");
    FutuBtClockTestAccess::setStrategyBacktest(s, true);
    const uint64_t err_t = 1780882200000ULL;
    FutuBtClockTestAccess::seedErrorState(s, 2, 5, err_t);
    FutuBtClockTestAccess::setStrategyExchangeTime(s, err_t + 29999);
    FutuBtClockTestAccess::callErrorDecay(s);
    EXPECT_FALSE(FutuBtClockTestAccess::errorStateCleared(s));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    FutuBtClockTestAccess::callErrorDecay(s);
    EXPECT_FALSE(FutuBtClockTestAccess::errorStateCleared(s)); // 真实墙钟流逝但回放时间未到 30s → 不衰减

    FutuBtClockTestAccess::setStrategyExchangeTime(s, err_t + 30001);
    FutuBtClockTestAccess::callErrorDecay(s);
    EXPECT_TRUE(FutuBtClockTestAccess::errorStateCleared(s)); // 回放满 30s → 正常衰减
}
