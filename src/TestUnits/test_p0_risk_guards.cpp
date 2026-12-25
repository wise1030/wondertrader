/*!
 * \file test_p0_risk_guards.cpp
 * \brief 2026-12-24 P0 二次复核修复回归测试 (E2 独占):
 *   1. SideFillBreaker 0=完全禁用 / 残留暂停清理 / sideBreakerMaxWindowQty loader 读取与优先级
 *   2. ToxicFlowDetector 门面锁收编: 多线程并发 updateMarketAlpha / onSelfTradeCalibration / setParams / onTrade / analyze 无竞争且结果自洽
 *   3. FutuRiskMonitor:
 *      - checkPreTradePosition 单拍 _soft_warn 预算共享 (风控 PENDING_DRAIN 与策略 delta cap 同拍各打一次)
 *      - blockLong/blockShort 幂等 + emitAlertSink 1s 防风暴节流与高优白名单跳过
 *      - 频控滑窗使用单调时钟防 tick 冻结 / pruneRingAllItems 回绕等价参考模型 / 环上限钳制可达
 *   4. RiskCoordinator:
 *      - R8-a ORDER_RATE ERROR 标记 errorOrigin 且不污染 _order_error_count, 窗口恢复自恢复 (含 closeout 期),
 *        不抢 ORDER_REJECT 来源 ERROR
 *      - ERROR 相位禁止被 TOXICITY/MARKET 抢占
 *      - monitorHardGatesAnyState 持续强平收敛幂等、REVERSIBLE halt 在 closeout 非 IDLE 下仍升级 IRREVERSIBLE,
 *        checkRisk 在 closeout 非 IDLE 下也不跳过 halt 期硬闸监控
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../WtFutuCore/FutuRiskMonitor.h"
#include "../WtFutuCore/RiskLimitsConfig.h"
#include "../WtFutuCore/SideFillBreaker.h"
#include "../WtFutuCore/ToxicFlowDetector.h"
#include "../WtFutuCore/RiskCoordinator.h"
#include "../WtFutuCore/StrategyCoordinator.h"
#include "../WtFutuCore/FutuPortfolio.h"
#include "../WtFutuCore/TradingState.h"
#include "../WtFutuCore/OrderRouter.h"
#include "../WtFutuCore/QuotePolicyChain.h"
#include "../WtFutuCore/UnifiedOrderTracker.h"
#include "../WtFutuCore/HaltReason.h"

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSVariant.hpp"

using namespace futu;

namespace
{

void setBookPx(FutuPortfolio& pf, const std::string& code, double bid, double ask, double last)
{
    ContractState* cs = pf.getContract(code);
    if (cs) {
        cs->bid1 = bid;
        cs->ask1 = ask;
        if (last > 0)
            cs->last_price = last;
        pf.markToMarket(code, last > 0 ? last : cs->last_price);
    }
}

struct ExitRec
{
    std::string code;
    double price = 0;
    double qty = 0;
    bool exit_long = true;
};

class P0MockUftCtx : public wtp::IUftStraCtx
{
public:
    P0MockUftCtx() : wtp::IUftStraCtx("p0_risk_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return tdate; }
    uint32_t stra_get_time() override { return hms; }
    uint32_t stra_get_secs() override { return secs; }

    bool stra_cancel(uint32_t) override
    {
        ++cancel_calls;
        return true;
    }
    wtp::OrderIDs stra_cancel_all(const char*) override { return {}; }

    wtp::OrderIDs stra_buy(const char* code, double price, double qty, int = 0) override
    {
        ++buy_calls;
        buy_qty += qty;
        (void)code; (void)price;
        return {next_localid++};
    }
    wtp::OrderIDs stra_sell(const char* code, double price, double qty, int = 0) override
    {
        ++sell_calls;
        sell_qty += qty;
        (void)code; (void)price;
        return {next_localid++};
    }
    uint32_t stra_enter_long(const char*, double, double, int = 0) override { return next_localid++; }
    uint32_t stra_enter_short(const char*, double, double, int = 0) override { return next_localid++; }

    uint32_t stra_exit_long(const char* code, double price, double qty, bool = false, int = 0) override
    {
        exits.push_back({code ? code : "", price, qty, true});
        return next_localid++;
    }
    uint32_t stra_exit_short(const char* code, double price, double qty, bool = false, int = 0) override
    {
        exits.push_back({code ? code : "", price, qty, false});
        return next_localid++;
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
    double stra_get_price(const char*) override { return 100.0; }
    double stra_get_undone(const char*) override { return 0.0; }

    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    size_t countExitLong(const std::string& code, double* qty_sum = nullptr) const
    {
        size_t n = 0;
        double q = 0.0;
        for (const auto& e : exits) {
            if (e.exit_long && e.code == code) {
                ++n;
                q += e.qty;
            }
        }
        if (qty_sum) *qty_sum = q;
        return n;
    }

    uint32_t tdate = 20261224;
    uint32_t hms = 1000;
    uint32_t secs = 0;
    uint32_t next_localid = 6000;
    int cancel_calls = 0;
    int buy_calls = 0;
    int sell_calls = 0;
    double buy_qty = 0;
    double sell_qty = 0;
    std::vector<ExitRec> exits;
};

struct RcRig
{
    P0MockUftCtx ctx;
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    UnifiedOrderTracker tracker;
    QuotePolicyChain chain;
    CoordinatorConfig cfg;
    HaltReasons hr;
    RiskCoordinator coord;
    uint64_t fake_steady = 50'000'000ULL;
    std::atomic<uint64_t> paused_since{0};
    std::atomic<uint32_t> err_count{0};
    std::atomic<int> cancel_all_calls{0};

    RcRig()
    {
        ApplicationDeps deps;
        deps.portfolio = &pf;
        deps.risk_monitor = &rm;
        deps.trading_state = &ts;
        deps.order_router = &router;
        deps.order_tracker = &tracker;
        deps.quote_chain = &chain;
        deps.cfg = &cfg;
        deps.halt_reasons = &hr;
        deps.order_error_count = &err_count;
        deps.quoting_paused_since = &paused_since;
        deps.cancel_all_quotes = [this](wtp::IUftStraCtx*) { ++cancel_all_calls; };
        coord.setDeps(deps);
        coord.setMonotonicClockForTest([this] { return fake_steady; });
        rm.setMonotonicClockForTest([this] { return fake_steady; });
        rm.setHaltReasons(&hr);

        PortfolioParams pp = pf.getParams();
        pp.max_loss = 1e9;         // 默认大亏线, 需要日亏的测试自行改小
        pp.max_exposure = 1e12;
        pp.portfolio_max_delta = 1e6;
        pf.setParams(pp);

        cfg.closeout_minutes_before = 5;
        cfg.close_time = 150000;
        cfg.closeout_flatten_position = true;
        cfg.night_close_time = 2300;
        cfg.night_minutes_before = 5;
    }

    TickContext tick(bool trading = true)
    {
        TickContext tc{};
        tc.code = "A";
        tc.timestamp = fake_steady;
        tc.time_hms = 1000;
        tc.date = ctx.tdate;
        tc.is_trading_session = trading;
        tc.mid = 100.0;
        tc.bid_px = 99.0;
        tc.ask_px = 101.0;
        tc.tick_size = 0.2;
        return tc;
    }
};

// 复用 test_v20_9_halt_monitor 的已验证有效基准日亏构造 (preclose=100, pos_bod=1, 现价跌至 50 → 恒等式日亏 -50)
void setupValidLossMinus50(FutuPortfolio& pf, double max_loss)
{
    pf.addContract("SHFE.ao2609", 1.0, 0.2);
    PortfolioParams pp = pf.getParams();
    pp.max_loss = max_loss;
    pp.max_exposure = 1e12;
    pp.portfolio_max_delta = 1e6;
    pf.setParams(pp);

    pf.onPositionUpdate("SHFE.ao2609", 1.0);
    pf.markToMarket("SHFE.ao2609", 100.0);
    pf.resetDailyPnl();
    pf.seedDayAnchor("SHFE.ao2609", 100.0);
    pf.reanchorPosBodAfterSync(20260701);
    pf.markToMarket("SHFE.ao2609", 50.0);
}

} // namespace

//==============================================================================
// 1. SideFillBreaker 0=禁用 + sideBreakerMaxWindowQty 优先级与 loader
//==============================================================================

TEST(P0SideFillBreaker, ZeroThresholdCompletelyDisablesAndClearsStalePause)
{
    SideFillBreakerConfig cfg;
    cfg.max_consecutive_same_side = 0;
    cfg.max_window_qty = 0.0;
    cfg.window_ms = 3000;
    cfg.pause_ms = 5000;
    SideFillBreaker b(cfg);

    const uint64_t t0 = 1'000'000;
    for (int i = 0; i < 50; ++i) {
        EXPECT_FALSE(b.onFill("SHFE.ao2610", true, t0 + i * 10, true, 10.0))
            << "两者皆 0 禁用时不应触发, i=" << i;
        EXPECT_FALSE(b.isPaused("SHFE.ao2610", t0 + i * 10));
    }

    // 禁用期若错误累计手数, 重新设阈值为 30 手后第一笔就会误触发; 这里验证禁用期零累计
    SideFillBreakerConfig en = cfg;
    en.max_consecutive_same_side = 30;
    b.setConfig(en);
    EXPECT_FALSE(b.onFill("SHFE.ao2610", true, t0 + 1000, true, 20.0)) << "禁用期间累计的手数不得残留";
    EXPECT_FALSE(b.onFill("SHFE.ao2610", true, t0 + 1100, true, 5.0));   // 累计 25 < 30
    EXPECT_TRUE(b.onFill("SHFE.ao2610", true, t0 + 1200, true, 5.0));    // 累计 30 触发
    EXPECT_TRUE(b.isPaused("SHFE.ao2610", t0 + 1201));

    // 已处于暂停期时把阈值改为 0 → isPaused 必须立即变 false (无残留 pause), onFill 也不再触发
    b.setConfig(cfg);
    EXPECT_FALSE(b.isPaused("SHFE.ao2610", t0 + 1202)) << "改为 0 禁用后旧暂停必须立即失效";
    for (int i = 0; i < 20; ++i)
        EXPECT_FALSE(b.onFill("SHFE.ao2610", true, t0 + 2000 + i * 10, true, 100.0));
}

TEST(P0SideFillBreaker, MaxWindowQtyPriorityWorksEvenWhenLegacyThresholdZero)
{
    SideFillBreakerConfig cfg;
    cfg.max_consecutive_same_side = 0; // 旧字段为 0 不得短路独立手数阈值
    cfg.max_window_qty = 10.0;
    cfg.window_ms = 3000;
    cfg.pause_ms = 5000;
    SideFillBreaker b(cfg);

    EXPECT_FALSE(b.onFill("MA701", true, 1000, true, 4.0));
    EXPECT_FALSE(b.onFill("MA701", true, 1100, true, 4.0)); // 8 < 10
    EXPECT_TRUE(b.onFill("MA701", true, 1200, true, 2.0))  // 10 >= 10 触发
        << "max_window_qty>0 时即使 max_consecutive_same_side=0 也必须按独立手数阈值生效";

    // 显式手数阈值优先于非零 legacy 字段
    SideFillBreakerConfig cfg2 = cfg;
    cfg2.max_consecutive_same_side = 5;
    cfg2.max_window_qty = 25.0;
    SideFillBreaker b2(cfg2);
    for (int i = 0; i < 4; ++i)
        EXPECT_FALSE(b2.onFill("MA701", false, 1000 + i * 50, true, 5.0)) << "20 手不应触发 25 手阈值 (若误用 legacy 5 早已触发)";
    EXPECT_TRUE(b2.onFill("MA701", false, 1300, true, 5.0)); // 累计 25 触发

    // NaN/Inf/负 max_window_qty 不造成误触发 (负回落 legacy; legacy 也 0 时禁用; Inf 非有限 limit 直接禁用)
    SideFillBreakerConfig nan_cfg = cfg;
    nan_cfg.max_window_qty = std::numeric_limits<double>::quiet_NaN();
    SideFillBreaker bn(nan_cfg);
    for (int i = 0; i < 10; ++i)
        EXPECT_FALSE(bn.onFill("MA701", true, 1000 + i * 10, true, 100.0));

    SideFillBreakerConfig inf_cfg = cfg;
    inf_cfg.max_consecutive_same_side = 5;
    inf_cfg.max_window_qty = std::numeric_limits<double>::infinity();
    SideFillBreaker binf(inf_cfg);
    EXPECT_FALSE(binf.onFill("MA701", true, 1000, true, 1000.0)) << "非有限 limit 必须判禁用, 不触发";

    SideFillBreakerConfig neg_cfg = cfg;
    neg_cfg.max_window_qty = -3.0; // 负值不优先, 回落 legacy
    neg_cfg.max_consecutive_same_side = 5;
    SideFillBreaker bneg(neg_cfg);
    EXPECT_FALSE(bneg.onFill("MA701", true, 1000, true, 4.0));
    EXPECT_TRUE(bneg.onFill("MA701", true, 1050, true, 1.0)); // 回落 5 手: 累计 5 触发
}

TEST(P0SideFillBreaker, LoaderReadsSideBreakerMaxWindowQtyAndRmWiringPriority)
{
    // 默认未配置 → 0.0
    EXPECT_DOUBLE_EQ(RiskRateLimits::fromVariant(nullptr).side_breaker_max_window_qty, 0.0);
    wtp::WTSVariant* empty = wtp::WTSVariant::createObject();
    ASSERT_NE(empty, nullptr);
    EXPECT_DOUBLE_EQ(RiskRateLimits::fromVariant(empty).side_breaker_max_window_qty, 0.0);
    empty->release();

    wtp::WTSVariant* obj = wtp::WTSVariant::createObject();
    ASSERT_NE(obj, nullptr);
    obj->append("sideBreakerMaxWindowQty", 35.5);
    obj->append("maxConsecutiveSameSide", uint32_t(12));
    RiskRateLimits r = RiskRateLimits::fromVariant(obj);
    EXPECT_DOUBLE_EQ(r.side_breaker_max_window_qty, 35.5);
    EXPECT_EQ(r.max_consecutive_same_side, 12u);
    obj->release();

    // 负值 / 字符串 NaN / 非数字 全部回落 0.0
    wtp::WTSVariant* neg = wtp::WTSVariant::createObject();
    neg->append("sideBreakerMaxWindowQty", -12.5);
    EXPECT_DOUBLE_EQ(RiskRateLimits::fromVariant(neg).side_breaker_max_window_qty, 0.0);
    neg->release();

    wtp::WTSVariant* snan = wtp::WTSVariant::createObject();
    snan->append("sideBreakerMaxWindowQty", "nan");
    EXPECT_DOUBLE_EQ(RiskRateLimits::fromVariant(snan).side_breaker_max_window_qty, 0.0);
    snan->release();

    wtp::WTSVariant* abc = wtp::WTSVariant::createObject();
    abc->append("sideBreakerMaxWindowQty", "abc");
    EXPECT_DOUBLE_EQ(RiskRateLimits::fromVariant(abc).side_breaker_max_window_qty, 0.0);
    abc->release();

    // FutuRiskMonitor::setRateLimits 接线优先级端到端验证
    FutuRiskMonitor rm;
    RateLimits rl = rm.getRateLimits();
    rl.max_consecutive_same_side = 3;          // legacy 3 手
    rl.side_breaker_max_window_qty = 12.0;     // 独立手数 12 优先
    rl.same_side_window_ms = 3000;
    rl.same_side_pause_ms = 5000;
    rm.setRateLimits(rl);
    EXPECT_FALSE(rm.onSideFill("AO", true, 1000, true, 5.0));
    EXPECT_FALSE(rm.onSideFill("AO", true, 1100, true, 5.0)); // 累计 10 < 12 (若误用 3 早已触发)
    EXPECT_TRUE(rm.onSideFill("AO", true, 1200, true, 2.0));  // 累计 12 触发

    // sideBreakerMaxWindowQty=0 回落 legacy 手数
    FutuRiskMonitor rm2;
    rl.side_breaker_max_window_qty = 0.0;
    rl.max_consecutive_same_side = 20;
    rm2.setRateLimits(rl);
    EXPECT_FALSE(rm2.onSideFill("AO", true, 1000, true, 15.0));
    EXPECT_TRUE(rm2.onSideFill("AO", true, 1100, true, 5.0));

    // 两者皆 0 → RM 上侧熔断也禁用
    FutuRiskMonitor rm3;
    rl.side_breaker_max_window_qty = 0.0;
    rl.max_consecutive_same_side = 0;
    rm3.setRateLimits(rl);
    for (int i = 0; i < 20; ++i)
        EXPECT_FALSE(rm3.onSideFill("AO", true, 1000 + i * 10, true, 50.0));
    EXPECT_FALSE(rm3.isPaused("AO", 2000));
}

//==============================================================================
// 2. ToxicFlowDetector 门面锁收编多线程并发测试
//==============================================================================

TEST(P0ToxicFlowDetector, ConcurrentAlphaCalibrationParamsAndReadersAreRaceFreeAndConsistent)
{
    ToxicFlowDetector det;
    ToxicityParams base = det.getParams();
    base.vpin_shadow_only = true; // 全程保持 shadow 模式, 校验 analyze().is_toxic 恒 false 的一致性快照
    base.extreme_signal_threshold = 0.95;
    det.setParams(base);

    std::atomic<int> errors{0};
    std::atomic<uint64_t> reader_last_cnt{0};

    // 线程 1: 高频 updateMarketAlpha (Md 域)
    std::thread t_alpha([&]() {
        for (int i = 0; i < 40000; ++i) {
            AlphaResult a;
            const double phase = static_cast<double>((i % 200) - 100) / 100.0; // [-1, 1]
            a.alpha = 0.8 * phase;
            a.ofi_component = 0.85 * phase; // < extreme_threshold 0.95, toxic_score 保持 [0,1]
            a.confidence = 0.8;
            a.timestamp = static_cast<uint64_t>(i);
            TradeImbalanceResult tr;
            tr.imbalance_ratio = -0.8 * phase;
            tr.large_trade_ratio = 0.5;
            tr.timestamp = static_cast<uint64_t>(i);
            det.updateMarketAlpha(a, tr);
        }
    });

    // 线程 2: 高频 onSelfTradeCalibration (Td 域)
    std::thread t_cal([&]() {
        for (int i = 0; i < 30000; ++i) {
            CalibrationResult c;
            c.toxicity_level = static_cast<double>(i % 90) / 100.0; // [0, 0.89]
            c.direction_bias = (i % 2 == 0) ? 0.3 : -0.3;
            c.sample_size = 10.0 + static_cast<double>(i % 20);     // [10, 29] 合法 uint32 转换域
            c.confidence = 0.5 + static_cast<double>(i % 50) / 100.0; // [0.5, 1.0]
            c.high_toxicity = (c.toxicity_level > 0.5);
            det.onSelfTradeCalibration(c);
        }
    });

    // 线程 3: 周期性 setParams / onTrade / setBucketSize (并发配置与 VPIN 输入)
    std::thread t_cfg([&]() {
        for (int i = 0; i < 3000; ++i) {
            ToxicityParams p = base;
            p.self_trade_weight = static_cast<double>(i % 10) / 10.0; // [0, 1] 合法 self_trade_weight
            p.vpin_weight = 0.3 + static_cast<double>(i % 5) * 0.1;    // [0.3, 0.7]
            p.vpin_shadow_only = true;
            p.extreme_signal_threshold = 0.95;
            det.setParams(p);
            det.setBucketSize(100.0 + static_cast<double>(i % 4) * 50.0);
            det.onTrade(100.0 + static_cast<double>(i % 10) * 0.1, 20.0, (i % 2 == 0),
                        static_cast<uint64_t>(100000 + i * 10));
        }
    });

    // 主线程同时做读侧并发读取与自洽性断言 (数万次)
    uint64_t prev_cnt = 0;
    for (int i = 0; i < 30000; ++i) {
        const ToxicityMetrics m = det.analyze();
        if (!std::isfinite(m.toxic_score) || m.toxic_score < 0.0 || m.toxic_score > 1.0 + 1e-9)
            ++errors;
        if (!std::isfinite(m.predictive_toxicity) || m.predictive_toxicity < 0.0 || m.predictive_toxicity > 1.0 + 1e-9)
            ++errors;
        if (!std::isfinite(m.realized_adverse_ratio) || m.realized_adverse_ratio < 0.0 || m.realized_adverse_ratio > 1.0)
            ++errors;
        if (m.is_toxic)
            ++errors; // 所有并发 setParams 均 vpin_shadow_only=true → 锁内一致性快照下 is_toxic 必为 false

        const double s1 = det.getToxicityScore();
        const double s2 = det.getObservedToxicScore();
        if (!std::isfinite(s1) || s1 < 0.0 || s1 > 1.0 + 1e-9) ++errors;
        if (!std::isfinite(s2) || s2 < 0.0 || s2 > 1.0 + 1e-9) ++errors;

        const double vp = det.getObservedVpin();
        if (!std::isfinite(vp) || vp < 0.0 || vp > 1.0 + 1e-9) ++errors;

        const uint64_t cnt = det.getObservedAboveThresholdCount();
        if (cnt < prev_cnt) ++errors; // 未调 reset 时计数单调不减 (锁保护一致性)
        prev_cnt = cnt;
    }

    t_alpha.join();
    t_cal.join();
    t_cfg.join();

    EXPECT_EQ(errors.load(), 0) << "并发读写出现非有限/越界分数、shadow 快照撕裂或计数倒退";
    reader_last_cnt.store(prev_cnt);
    EXPECT_GE(det.getObservedAboveThresholdCount(), reader_last_cnt.load());

    // 结束后单线程最终读一次: 字段有限且在合法域
    const ToxicityMetrics fin = det.analyze();
    EXPECT_TRUE(std::isfinite(fin.toxic_score));
    EXPECT_GE(fin.toxic_score, 0.0);
    EXPECT_LE(fin.toxic_score, 1.0 + 1e-9);
}

//==============================================================================
// 3A. FutuRiskMonitor _soft_warn 单拍共享 (两段同拍 log_soft=true, 下拍共享节流)
//==============================================================================

TEST(P0SoftWarnBudget, PendingDrainAndStrategyDeltaCapBothLogOnSameFirstCallAndShareThrottle)
{
    FutuRiskMonitor rm;
    rm.setMaxPendingPerSide(2.0); // pending_buy=5 > 2 → 风控 PENDING_DRAIN
    RateLimits rl = rm.getRateLimits();
    rl.position_hard_block_ratio = 1.0;
    rm.setRateLimits(rl);

    UnifiedOrderTracker tracker;
    tracker.trackMMOrder(1001u, 0, "MA701", 100.0, 5.0, 100.0, 1000, true);
    ASSERT_GT(tracker.getPendingBuyQtyAllSources("MA701"), 2.0);

    ContractState cs;
    cs.code = "MA701";
    cs.position = 12.0;        // delta = 12, contract_max_delta = 10 → abs_delta=12 >= 10 (block_add 日志), long util=(12+5)/10=1.7
    cs.hedge_ratio = 1.0;
    cs.contract_max_delta = 10.0;
    cs.max_position = 100.0;   // 硬顶 100 未超 → 风控硬 halt 不触发, 策略软 cap 触发

    rm.setCurrentTime(1'000'000); // soft 时钟与 0 差 >= 1000ms → 首拍 log_soft 必为 true

    const PreTradeDecision d1 = rm.checkPreTradePosition(cs, &tracker, 0);
    ASSERT_FALSE(d1.risk.halt_quoting) << "pos 12 < maxPosition 100 硬顶不应触发风控 halt";
    ASSERT_TRUE(d1.risk.pending_drain_bid);
    ASSERT_TRUE(d1.strategy.force_ask_obligation);
    ASSERT_TRUE(d1.strategy.block_add_long);

    EXPECT_EQ(rm.getPendingDrainWarnCount(), 1u)
        << "风控 PENDING_DRAIN 在首拍应拿到 log_soft=true 并打 1 条";
    EXPECT_EQ(rm.getStrategyCapWarnCount(), 2u)
        << "策略 LONG delta cap + BLOCK_ADD 两段在同一拍也必须共享 log_soft=true (旧代码此处为 0 条)";

    // 同节流窗内第二拍: 标志照常返回, 两段日志共享已消费的预算都不再打
    const PreTradeDecision d2 = rm.checkPreTradePosition(cs, &tracker, 0);
    EXPECT_TRUE(d2.risk.pending_drain_bid);
    EXPECT_TRUE(d2.strategy.force_ask_obligation);
    EXPECT_EQ(rm.getPendingDrainWarnCount(), 1u);
    EXPECT_EQ(rm.getStrategyCapWarnCount(), 2u) << "1s 节流窗内不得重复刷策略告警";

    // 推进过 1s 节流窗: 两段再次同时恢复各打一轮
    rm.setCurrentTime(1'001'000);
    (void)rm.checkPreTradePosition(cs, &tracker, 0);
    EXPECT_EQ(rm.getPendingDrainWarnCount(), 2u);
    EXPECT_EQ(rm.getStrategyCapWarnCount(), 4u) << "过 1s 节流窗后策略段再次拿到 log_soft=true";
}

//==============================================================================
// 3B. blockLong/blockShort 幂等 + emitAlertSink 节流与白名单跳过
//==============================================================================

TEST(P0RiskAlerts, BlockSideIdempotentAndSinkOneSecondThrottleWithWhitelistBypass)
{
    FutuRiskMonitor rm;
    uint64_t fake_steady = 1'000'000;
    rm.setMonotonicClockForTest([&] { return fake_steady; });

    std::vector<std::pair<std::string, std::string>> sink;
    rm.setAlertBridgeSink([&](const std::string& t, const std::string& d) { sink.emplace_back(t, d); });
    auto countType = [&](const std::string& t) {
        size_t n = 0;
        for (const auto& kv : sink) if (kv.first == t) ++n;
        return n;
    };

    // 每毫秒调一次 blockLong 共 100 次 → 仅 1 次 LONG_BLOCKED 到 sink
    for (int i = 0; i < 100; ++i) {
        rm.blockLong();
        fake_steady += 1;
    }
    EXPECT_TRUE(rm.isLongBlocked());
    EXPECT_EQ(countType("LONG_BLOCKED"), 1u) << "100 次重复 blockLong 只应推 1 次 risk_alert sink";

    for (int i = 0; i < 100; ++i) {
        rm.blockShort();
        fake_steady += 1;
    }
    EXPECT_TRUE(rm.isShortBlocked());
    EXPECT_EQ(countType("SHORT_BLOCKED"), 1u);

    // unblock 后 1s 内立即 re-block: blockLong 边沿触发 broadcastAlert, 但 sink 1s 同类型节流只累计抑制不外推
    rm.unblockLong();
    fake_steady += 10;
    rm.blockLong();
    EXPECT_EQ(countType("LONG_BLOCKED"), 1u) << "非白名单 LONG_BLOCKED 在 1s 内重复推 sink 被节流合并";

    // 距上次 LONG_BLOCKED sink 推送已 >1s → 新边沿恢复推送
    fake_steady += 2000;
    rm.unblockLong();
    rm.blockLong();
    EXPECT_EQ(countType("LONG_BLOCKED"), 2u);

    // 直接 broadcastRiskAlert 非白名单类型: 1s 内 50 次只发 1 次 sink, 过 1s 后再发
    rm.broadcastRiskAlert("CUSTOM_STORM", "first");
    for (int i = 0; i < 50; ++i) {
        fake_steady += 10;
        rm.broadcastRiskAlert("CUSTOM_STORM", "repeat");
    }
    EXPECT_EQ(countType("CUSTOM_STORM"), 1u);
    fake_steady += 1001;
    rm.broadcastRiskAlert("CUSTOM_STORM", "after window");
    EXPECT_EQ(countType("CUSTOM_STORM"), 2u);

    // 白名单类型同一时刻两条不同内容都直达 sink (绝不被 1s 节流吞掉不同合约/事件)
    rm.broadcastRiskAlert("POSITION_BREACH", "contract SHFE.ao2609 breach");
    rm.broadcastRiskAlert("POSITION_BREACH", "contract SHFE.ao2610 breach");
    EXPECT_EQ(countType("POSITION_BREACH"), 2u) << "白名单 POSITION_BREACH 同刻两条不同合约都不得被节流";

    rm.broadcastRiskAlert("CLOSEOUT_FAILED_FINAL", "final 1");
    rm.broadcastRiskAlert("CLOSEOUT_FAILED_FINAL", "final 2");
    EXPECT_EQ(countType("CLOSEOUT_FAILED_FINAL"), 2u);

    rm.broadcastRiskAlert("CLOSE_BASIS_MISSING", "cb1");
    rm.broadcastRiskAlert("CLOSE_BASIS_MISSING", "cb2");
    EXPECT_EQ(countType("CLOSE_BASIS_MISSING"), 2u);
}

//==============================================================================
// 3C. RM 频控滑窗单调时钟防 tick 冻结 + prune 等价模型 + 容量上限可达性
//==============================================================================

TEST(P0RateWindowClock, FrozenTickTimestampDoesNotFreezeOrderCancelTradeWindows)
{
    FutuRiskMonitor rm;
    uint64_t fake_mono = 100'000;
    rm.setMonotonicClockForTest([&] { return fake_mono; });

    RateLimits rl = rm.getRateLimits();
    rl.max_orders_per_sec = 10;
    rl.max_cancels_per_sec = 5;
    rl.max_trades_per_sec = 5;
    rl.max_delta_change_per_sec = 0;
    rm.setRateLimits(rl);

    // _current_time 只在初始设置一次, 全程模拟 MD tick 静默不再更新
    rm.setCurrentTime(500'000);
    rm.recordOrders(10);
    for (int i = 0; i < 5; ++i) {
        rm.recordCancelRequest();
        rm.recordTrade();
    }
    EXPECT_EQ(rm.getOrdersPerSec(), 10u);
    EXPECT_FALSE(rm.checkRateLimits());

    FutuPortfolio pf;
    auto vs = rm.checkRiskLimits(&pf);
    bool has_order_rate = false;
    for (const auto& v : vs) if (v.type == RiskLimitType::ORDER_RATE) has_order_rate = true;
    EXPECT_TRUE(has_order_rate);

    // 只推进单调 steady 时钟 (tick 仍冻结在 500'000) → 三个滑窗都必须正常过期
    fake_mono += 1500;
    EXPECT_TRUE(rm.checkRateLimits()) << "tick 冻结时单调时钟推进 1.5s 后滑窗必须过期恢复";
    EXPECT_EQ(rm.getOrdersPerSec(), 0u);

    auto vs2 = rm.checkRiskLimits(&pf);
    for (const auto& v : vs2)
        EXPECT_NE(v.type, RiskLimitType::ORDER_RATE) << "checkRiskLimits 裁剪窗口也须使用同一单调时钟";

    // 从未有过 tick (_current_time 恒 0) 时频控窗也正常工作
    FutuRiskMonitor rm2;
    uint64_t mono2 = 5'000;
    rm2.setMonotonicClockForTest([&] { return mono2; });
    rl.max_orders_per_sec = 5;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rm2.setRateLimits(rl);
    rm2.recordOrders(5);
    EXPECT_FALSE(rm2.checkRateLimits());
    mono2 += 1001;
    EXPECT_TRUE(rm2.checkRateLimits());
}

TEST(P0RateWindowClock, PrunePreservesSurvivorOrderAndCountAcrossWrapAroundAgainstModel)
{
    FutuRiskMonitor rm;
    uint64_t mono = 1'000'000;
    rm.setMonotonicClockForTest([&] { return mono; });
    RateLimits rl = rm.getRateLimits();
    rl.max_orders_per_sec = 0;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rm.setRateLimits(rl);

    std::deque<uint64_t> model;
    constexpr size_t kRingUsableCap = 2047; // LockFreeRingBuffer<., 2048> 留一空位, 可用槽 2047

    auto modelPrune = [&](uint64_t now) {
        const uint64_t cutoff = (now > 1000) ? (now - 1000) : 0;
        for (auto it = model.begin(); it != model.end();) {
            if (*it < cutoff)
                it = model.erase(it);
            else
                ++it;
        }
    };

    uint64_t total_ops = 0;
    for (int step = 0; step < 300; ++step) {
        // 混合正常推进/微小回跳 (制造非单调尾部) 与周期突发大流量 (冲击环满边界)
        if (step % 17 == 16) {
            mono = (mono > 50) ? (mono - 37) : mono;
        } else if (step % 3 == 0) {
            mono += 700;
        } else {
            mono += 43;
        }

        uint32_t batch = (step % 37 == 0) ? 2600u : 120u;
        // recordOrders 内部: 先 prune 再逐笔 try_push (满则丢)
        modelPrune(mono);
        for (uint32_t i = 0; i < batch; ++i) {
            if (model.size() < kRingUsableCap)
                model.push_back(mono);
        }
        rm.recordOrders(batch);
        ++total_ops;

        ASSERT_EQ(rm.getOrdersPerSec(), model.size()) << "step=" << step << " 环回绕/裁剪与参考模型不一致";
    }
    (void)total_ops;

    // 推进超 1s 后全量过期清零, 再灌新样本验证回绕后干净可用
    mono += 5000;
    rm.pruneRateWindows(mono);
    modelPrune(mono);
    EXPECT_EQ(rm.getOrdersPerSec(), model.size());
    EXPECT_EQ(rm.getOrdersPerSec(), 0u);
    rm.recordOrders(123);
    EXPECT_EQ(rm.getOrdersPerSec(), 123u);
}

TEST(P0RateWindowClock, ConfiguredLimitsAboveRingCapacityAreClampedToReachableCeiling)
{
    FutuRiskMonitor rm;
    uint64_t mono = 50'000;
    rm.setMonotonicClockForTest([&] { return mono; });
    RateLimits rl = rm.getRateLimits();
    rl.max_orders_per_sec = 4000;
    rl.max_cancels_per_sec = 5000;
    rl.max_trades_per_sec = 3000;
    rm.setRateLimits(rl);

    EXPECT_EQ(rm.getRateLimits().max_orders_per_sec, 2047u);
    EXPECT_EQ(rm.getRateLimits().max_cancels_per_sec, 2047u);
    EXPECT_EQ(rm.getRateLimits().max_trades_per_sec, 2047u);

    for (int i = 0; i < 2046; ++i)
        rm.recordCancel();
    EXPECT_TRUE(rm.checkRateLimits()) << "2046 < 2047 未达上限应放行";
    rm.recordCancel(); // 第 2047 笔 (环恰好填满可用槽)
    EXPECT_FALSE(rm.checkRateLimits()) << "配置 >2048 时钳制到可达上限 2047, 不得在 2047 处永不触发";
}

//==============================================================================
// 4. RiskCoordinator R8-a 解耦 + ERROR 相位守卫 + monitorHardGatesAnyState
//==============================================================================

TEST(P0RiskCoordinatorR8a, OrderRateErrorDecoupledFromRejectCountAndAutoResumesWhenWindowRecovers)
{
    RcRig r;
    RateLimits rl = r.rm.getRateLimits();
    rl.max_orders_per_sec = 10;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rl.max_delta_change_per_sec = 0;
    rl.order_rate_pause_ms = 1000;
    r.rm.setRateLimits(rl);
    r.err_count.store(7); // 预置拒单计数 7, 验证 R8-a 全程不污染不改写它

    r.fake_steady = 100'000;
    r.rm.recordOrders(20);
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_NE(r.ts.qphase.load(), QuotingPhase::ERROR);
    EXPECT_TRUE(r.coord.isRateBreachActive());
    EXPECT_TRUE(r.hr.has(HR_RATE_BREACH));

    r.fake_steady += 1100; // 持续超 1000ms 且窗口内仍有 20 笔新单
    r.rm.recordOrders(20);
    r.coord.checkRisk(&r.ctx, r.tick(true), false);

    ASSERT_EQ(r.ts.qphase.load(), QuotingPhase::ERROR) << "持续 ORDER_RATE 超阈值应进入 ERROR";
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE) << "R8-a ERROR 来源必须标为 ERR_ORIGIN_ORDER_RATE";
    EXPECT_EQ(r.err_count.load(), 7u) << "R8-a 不得对 _order_error_count 做 fetch_add";
    EXPECT_FALSE(r.rm.isTradingHalted()) << "R8-a 为单轨 ERROR 暂停, 不动 haltTrading";
    EXPECT_EQ(r.cancel_all_calls.load(), 1);

    // 窗口仍超限时连续调 checkRisk: 不得自恢复也不重复刷 ERROR 边沿
    for (int i = 0; i < 3; ++i)
        r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(r.cancel_all_calls.load(), 1);

    // 推进单调时钟 2s (不调 setCurrentTime, 纯靠 RM 单调滑窗过期) → 窗口恢复触发 ORDER_RATE ERROR 自恢复
    r.fake_steady += 2000;
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL) << "ORDER_RATE 窗口恢复后必须自动从 ERROR 恢复 NORMAL";
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);
    EXPECT_EQ(r.err_count.load(), 7u) << "自恢复不得改写 _order_error_count 为 threshold-1 或清零";
    EXPECT_FALSE(r.coord.isRateBreachActive());
    EXPECT_FALSE(r.hr.has(HR_RATE_BREACH));

    // 拒单来源 (ERR_ORIGIN_ORDER_REJECT) 的 ERROR: 即使频控窗口完全正常也不得被 ORDER_RATE 自恢复抢恢
    EXPECT_TRUE(r.ts.setQuotingPhase(QuotingPhase::ERROR));
    ASSERT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_REJECT);
    r.fake_steady += 500;
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::ERROR) << "拒单来源 ERROR 必须由拒单退避路径恢复, ORDER_RATE 恢复不得越权";
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_REJECT);
}

TEST(P0RiskCoordinatorR8a, OrderRateErrorAutoRecoveryNotBlockedByCloseoutNonIdle)
{
    RcRig r;
    RateLimits rl = r.rm.getRateLimits();
    rl.max_orders_per_sec = 10;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rl.max_delta_change_per_sec = 0;
    rl.order_rate_pause_ms = 1000;
    r.rm.setRateLimits(rl);
    r.err_count.store(3);

    r.fake_steady = 100'000;
    r.rm.recordOrders(20);
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    r.fake_steady += 1100;
    r.rm.recordOrders(20);
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    ASSERT_EQ(r.ts.qphase.load(), QuotingPhase::ERROR);
    ASSERT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE);

    // 进入 closeout 非 IDLE (DRAINING) → ORDER_RATE 恢复清 qphase 不被 closeout 早退卡死;
    // closeout 活跃标记仍保留 (MM 报价由 isCloseoutActiveForMmPause 拦截)
    r.rm.markCloseoutTriggered(0);
    r.rm.markCloseoutDraining(0);
    ASSERT_TRUE(r.rm.isCloseoutActiveForMmPause());

    r.fake_steady += 2000; // 滑窗过期
    r.coord.checkRisk(&r.ctx, r.tick(true), false);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL) << "closeout 非 IDLE 期 ORDER_RATE 窗口恢复不得被早退卡死";
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);
    EXPECT_EQ(r.err_count.load(), 3u);
    EXPECT_TRUE(r.rm.isCloseoutActiveForMmPause()) << "closeout 状态本身不被 ORDER_RATE 恢复清除";
}

TEST(P0TradingStateErrorGuard, ErrorPhaseCannotTransitionToToxicityOrMarket)
{
    TradingState ts;
    ASSERT_TRUE(ts.setQuotingPhase(QuotingPhase::ERROR));
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_REJECT);
    EXPECT_FALSE(ts.setQuotingPhase(QuotingPhase::TOXICITY));
    EXPECT_FALSE(ts.setQuotingPhase(QuotingPhase::MARKET));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_REJECT);

    EXPECT_TRUE(ts.setQuotingPhase(QuotingPhase::RISK_HALTED)) << "ERROR→RISK_HALTED 升级仍允许";

    TradingState ts2;
    ASSERT_TRUE(ts2.setQuotingPhaseWithErrorOrigin(QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_RATE));
    EXPECT_EQ(ts2.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE);
    EXPECT_FALSE(ts2.setQuotingPhase(QuotingPhase::TOXICITY));
    EXPECT_FALSE(ts2.setQuotingPhase(QuotingPhase::MARKET));
    EXPECT_EQ(ts2.qphase.load(), QuotingPhase::ERROR);
    EXPECT_TRUE(ts2.tryResumeFrom(QuotingPhase::ERROR));
    EXPECT_EQ(ts2.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_EQ(ts2.errorOrigin(), TradingState::ERR_ORIGIN_NONE);
}

TEST(P0MonitorHardGatesAnyState, IrreversibleForceFlatDrivesConvergesAndThrottlesWithoutOverSending)
{
    RcRig r;
    r.pf.addContract("A", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    r.pf.onPositionUpdate("A", 5.0);
    setBookPx(r.pf, "A", 100.0, 102.0, 101.0);
    r.rm.haltTrading(RiskCategory::IRREVERSIBLE, -500000.0, true);
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);

    // 早退路径不调 checkRisk, 直接经 monitorHardGatesAnyState 驱动 IRREVERSIBLE 持续强平
    r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
    double q = 0.0;
    EXPECT_EQ(r.ctx.countExitLong("A", &q), 1u);
    EXPECT_DOUBLE_EQ(q, 5.0);
    EXPECT_TRUE(r.coord.hasPendingForceFlat());

    // 同刻重复调用 5 次 → 500ms 节流 + 在途扣除, 绝不超发
    for (int i = 0; i < 5; ++i)
        r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
    EXPECT_EQ(r.ctx.countExitLong("A", &q), 1u);
    EXPECT_DOUBLE_EQ(q, 5.0);

    // 过 500ms 但首单仍在途未成交 (RISK_REDUCE 在途 5 手) → 在途扣除后 need=0 仍不补发
    r.fake_steady += 600;
    r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
    EXPECT_EQ(r.ctx.countExitLong("A", &q), 1u) << "RISK_REDUCE 在途量未成交前不得重复补发强平单";

    // 成交归零 + 在途单终结 → 下一拍清 _pending_force_flat, 收敛且不解除 IRREVERSIBLE halt
    r.pf.onPositionUpdate("A", 0.0);
    for (const auto& o : r.router.getActiveOrders(Source::RISK_REDUCE))
        r.router.onOrderDone(o.localid);
    r.fake_steady += 600;
    r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
    EXPECT_FALSE(r.coord.hasPendingForceFlat()) << "全部持仓归零后自动清除持续强平标记";
    EXPECT_DOUBLE_EQ(r.pf.getPosition("A"), 0.0);
    EXPECT_TRUE(r.rm.isTradingHalted());
    EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::IRREVERSIBLE);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::RISK_HALTED);

    // 非 halt 且非 pending → 轻量直接返回, 零副作用
    RcRig clean;
    clean.pf.addContract("A", 1.0, 1.0, 1.0, 1000.0, 100.0, 0.0);
    clean.pf.onPositionUpdate("A", 3.0);
    setBookPx(clean.pf, "A", 100.0, 102.0, 101.0);
    clean.coord.monitorHardGatesAnyState(&clean.ctx, clean.tick(true));
    EXPECT_TRUE(clean.ctx.exits.empty());
    EXPECT_EQ(clean.cancel_all_calls.load(), 0);
    EXPECT_FALSE(clean.coord.hasPendingForceFlat());
    EXPECT_EQ(clean.ts.qphase.load(), QuotingPhase::NORMAL);
}

TEST(P0MonitorHardGatesAnyState, ReversibleHaltEscalatesDuringCloseoutNonIdleAndIsIdempotent)
{
    // 子场景 1: COMPLETED (MM 停报保持窗口) 下调 monitorHardGatesAnyState → 升级且重复调不重复全撤/告警
    {
        RcRig r;
        setupValidLossMinus50(r.pf, 10.0);
        ASSERT_FALSE(r.pf.hasInvalidCloseBasis());
        ASSERT_LT(r.pf.getTotalPnL(), -10.0);
        r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
        ASSERT_EQ(r.rm.getHaltCategory(), RiskCategory::REVERSIBLE);
        r.rm.markCloseoutTriggered(0);
        r.rm.markCloseoutDraining(0);
        r.rm.markCloseoutCompleted(0);
        ASSERT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
        ASSERT_TRUE(r.rm.isCloseoutActiveForMmPause());

        r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
        EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::IRREVERSIBLE)
            << "closeout COMPLETED (MM pause) 期间 REVERSIBLE halt 日亏恶化必须升级为 IRREVERSIBLE";
        EXPECT_TRUE(r.rm.isTradingHalted());
        EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED) << "硬闸监控升级只改 halt category, 不重置 closeout 状态";
        const int ca_after = r.cancel_all_calls.load();
        EXPECT_EQ(ca_after, 1);

        for (int i = 0; i < 5; ++i)
            r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
        EXPECT_EQ(r.cancel_all_calls.load(), ca_after) << "重复调用幂等: 已 IRREVERSIBLE 后不再重复升级全撤";
        EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::IRREVERSIBLE);
    }

    // 子场景 2: DRAINING 活跃平仓期调 monitorHardGatesAnyState → 升级 IRREVERSIBLE 但强平让位 closeout 不双平
    {
        RcRig r;
        setupValidLossMinus50(r.pf, 10.0);
        r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
        r.rm.markCloseoutTriggered(0);
        r.rm.markCloseoutDraining(0);
        ASSERT_TRUE(r.rm.isCloseoutActivelyFlattening());

        r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
        EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::IRREVERSIBLE);
        EXPECT_TRUE(r.coord.hasPendingForceFlat());
        EXPECT_TRUE(r.ctx.exits.empty()) << "closeout 活跃平仓期间强平必须让位, 不因硬闸升级双平";
    }

    // 子场景 3: 同样 closeout COMPLETED + REVERSIBLE halt, 走 checkRisk 路径 → 修复 :238 早退跳过监控的问题
    {
        RcRig r;
        setupValidLossMinus50(r.pf, 10.0);
        r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
        r.rm.markCloseoutTriggered(0);
        r.rm.markCloseoutDraining(0);
        r.rm.markCloseoutCompleted(0);
        ASSERT_TRUE(r.rm.isCloseoutActiveForMmPause());

        const bool ret = r.coord.checkRisk(&r.ctx, r.tick(true), false);
        EXPECT_FALSE(ret);
        EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::IRREVERSIBLE)
            << "checkRisk 在 closeout 非 IDLE 期间也必须执行 _monitorHardGatesWhileHalted 并升级 IRREVERSIBLE";
        EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    }

    // 子场景 4: 对照组 — REVERSIBLE halt 且风险未恶化, closeout 非 IDLE 下不升级且绝不恢复 halt
    {
        RcRig r;
        setupValidLossMinus50(r.pf, 100000.0); // max_loss=100000 → 日亏 -50 远未超限
        r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
        r.rm.markCloseoutTriggered(0);
        r.rm.markCloseoutDraining(0);
        r.rm.markCloseoutCompleted(0);

        r.coord.monitorHardGatesAnyState(&r.ctx, r.tick(true));
        EXPECT_EQ(r.rm.getHaltCategory(), RiskCategory::REVERSIBLE);
        EXPECT_TRUE(r.rm.isTradingHalted()) << "monitorHardGatesAnyState 只做监控/升级, 绝不执行恢复";
        EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
        EXPECT_EQ(r.cancel_all_calls.load(), 0);
    }
}
