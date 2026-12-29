/*!
 * \file test_quote_gate.cpp
 * \brief V3 门禁纯化测试 (替代已删除的 test_futu_halt_reasons.cpp)
 *
 * 覆盖:
 *   1. 纯函数 evaluateQuoteGateState 全原因/撤单标志/判定优先级/原因名映射与纯只读确定性;
 *   2. 方向软禁单源合并 (RM 注入 TS 后共享同一原子位、内部读写访问器 checkAndRecover/resetDaily 不读旧成员、
 *      裸 RM 未注入回退本地成员、RiskCoordinator::setDeps 自动接线与 blockLong 边沿告警唯一);
 *   3. TradingState::exitToQuoting 清 _error_origin 与 qphase, canTransitionQuoting 白名单行为不变。
 */
#include "gtest/gtest.h"

#include <string>
#include <utility>
#include <vector>

#include "../WtFutuCore/quoting/QuoteGate.h"
#include "../WtFutuCore/core/TradingState.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/risk/RiskCoordinator.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"

using namespace futu;

namespace
{

QuoteGateInputs healthyInputs()
{
    QuoteGateInputs in;
    in.has_trading_state = true;
    in.phase_is_quoting = true;
    return in;
}

} // namespace

TEST(QuoteGateState, HealthyAndAllReasonsMapping)
{
    const QuoteGateResult ok = evaluateQuoteGateState(healthyInputs());
    EXPECT_TRUE(ok.can_quote);
    EXPECT_FALSE(ok.cancel_mm);
    EXPECT_EQ(ok.reason, QuoteBlockReason::None);
    EXPECT_STREQ(quoteBlockReasonName(ok.reason), "NONE");

    struct Case {
        QuoteBlockReason expected_reason;
        bool expected_can;
        bool expected_cancel;
        QuoteGateInputs in;
    };
    std::vector<Case> cases;

    { Case c{QuoteBlockReason::InternalFailSafe, false, true, healthyInputs()}; c.in.has_trading_state = false; cases.push_back(c); }
    { Case c{QuoteBlockReason::RiskHalt, false, false, healthyInputs()}; c.in.rm_trading_halted = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::RiskHalt, false, false, healthyInputs()}; c.in.phase_is_quoting = false; cases.push_back(c); }
    { Case c{QuoteBlockReason::RiskHalt, false, false, healthyInputs()}; c.in.q_risk_halted = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::ErrorBackoff, false, false, healthyInputs()}; c.in.q_error = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::ZombieHalt, false, true, healthyInputs()}; c.in.zombie_halted = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::MarketPause, false, false, healthyInputs()}; c.in.market_paused = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::ToxicPause, false, false, healthyInputs()}; c.in.toxic_paused = true; cases.push_back(c); }
    { Case c{QuoteBlockReason::QuotingPaused, false, false, healthyInputs()}; c.in.rm_quoting_paused = true; cases.push_back(c); }

    for (const auto& c : cases) {
        const QuoteGateResult g = evaluateQuoteGateState(c.in);
        EXPECT_EQ(g.reason, c.expected_reason) << "got name=" << quoteBlockReasonName(g.reason);
        EXPECT_EQ(g.can_quote, c.expected_can);
        EXPECT_EQ(g.cancel_mm, c.expected_cancel);
        EXPECT_STRNE(quoteBlockReasonName(g.reason), "UNKNOWN");
    }
}

TEST(QuoteGateState, PriorityOrderAndPurityDeterminism)
{
    // InternalFailSafe 优先于一切
    QuoteGateInputs in = healthyInputs();
    in.has_trading_state = false;
    in.rm_trading_halted = true;
    in.zombie_halted = true;
    EXPECT_EQ(evaluateQuoteGateState(in).reason, QuoteBlockReason::InternalFailSafe);

    // RM halt 优先于 zombie (cancel_mm=false, 撤单归 halt owner 而非 zombie 分支)
    in = healthyInputs();
    in.rm_trading_halted = true;
    in.zombie_halted = true;
    {
        const auto g = evaluateQuoteGateState(in);
        EXPECT_EQ(g.reason, QuoteBlockReason::RiskHalt);
        EXPECT_FALSE(g.cancel_mm);
    }

    // q_error 优先于 zombie
    in = healthyInputs();
    in.q_error = true;
    in.zombie_halted = true;
    EXPECT_EQ(evaluateQuoteGateState(in).reason, QuoteBlockReason::ErrorBackoff);

    // zombie (cancel_mm=true) 优先于 market/toxic/quoting_paused (cancel_mm=false)
    in = healthyInputs();
    in.zombie_halted = true;
    in.market_paused = true;
    in.toxic_paused = true;
    in.rm_quoting_paused = true;
    {
        const auto g = evaluateQuoteGateState(in);
        EXPECT_EQ(g.reason, QuoteBlockReason::ZombieHalt);
        EXPECT_TRUE(g.cancel_mm);
        // 重复 10000 次纯函数确定性: 输入结构不被改写, 输出恒等
        for (int i = 0; i < 10000; ++i) {
            const QuoteGateResult g2 = evaluateQuoteGateState(in);
            EXPECT_EQ(g2.reason, g.reason);
            EXPECT_EQ(g2.can_quote, g.can_quote);
            EXPECT_EQ(g2.cancel_mm, g.cancel_mm);
        }
    }

    // market 优先于 toxic/quoting_paused
    in = healthyInputs();
    in.market_paused = true;
    in.toxic_paused = true;
    in.rm_quoting_paused = true;
    EXPECT_EQ(evaluateQuoteGateState(in).reason, QuoteBlockReason::MarketPause);

    in.market_paused = false;
    EXPECT_EQ(evaluateQuoteGateState(in).reason, QuoteBlockReason::ToxicPause);
    in.toxic_paused = false;
    EXPECT_EQ(evaluateQuoteGateState(in).reason, QuoteBlockReason::QuotingPaused);
}

TEST(DirectionBlockSingleSource, LinkedRmAndTsShareSameAtomicAndEdgeAlertOnce)
{
    TradingState ts;
    FutuRiskMonitor rm;
    rm.setTradingStateForGate(&ts);

    std::vector<std::string> alerts;
    rm.setAlertBridgeSink([&](const std::string& t, const std::string&) { alerts.push_back(t); });

    // 裸 TS 直写立即可被 RM 读到 (证明单源, 非镜像)
    ts.blockLong();
    EXPECT_TRUE(rm.isLongBlocked());
    ts.unblockLong();
    EXPECT_FALSE(rm.isLongBlocked());

    // RM 写直达 TS, 且 false->true 边沿告警只发一次
    rm.blockLong();
    EXPECT_TRUE(ts.long_blocked.load());
    EXPECT_TRUE(rm.isLongBlocked());
    for (int i = 0; i < 50; ++i)
        rm.blockLong();
    size_t long_alerts = 0;
    for (const auto& a : alerts)
        if (a == "LONG_BLOCKED") ++long_alerts;
    EXPECT_EQ(long_alerts, 1u) << "50 次重复 blockLong 只能有 1 次 LONG_BLOCKED 边沿告警";

    rm.blockShort();
    EXPECT_TRUE(ts.short_blocked.load());
    EXPECT_TRUE(rm.isShortBlocked());
    rm.unblockLong();
    rm.unblockShort();
    EXPECT_FALSE(ts.long_blocked.load());
    EXPECT_FALSE(ts.short_blocked.load());
    EXPECT_FALSE(rm.isLongBlocked());
    EXPECT_FALSE(rm.isShortBlocked());
}

TEST(DirectionBlockSingleSource, InternalPathsUseAccessorsAndBareRmFallbackWorks)
{
    // resetDaily 内部清除必须写穿到 TS (而非只清 RM 本地旧成员)
    TradingState ts;
    FutuRiskMonitor rm;
    rm.setTradingStateForGate(&ts);
    ts.blockLong();
    ts.blockShort();
    rm.resetDaily();
    EXPECT_FALSE(ts.long_blocked.load()) << "resetDaily 未清 TS 单源 long_blocked (读了/写了旧本地成员)";
    EXPECT_FALSE(ts.short_blocked.load());
    EXPECT_FALSE(rm.isLongBlocked());

    // checkAndRecover 的 862 行判定与 unblock 同样走访问器写穿 TS
    FutuPortfolio pf;
    pf.addContract("SHFE.ao2609", 10.0, 1.0, 1.0, 1000.0, 200.0, 0.0);
    pf.seedDayAnchor("SHFE.ao2609", 1000.0);
    pf.resetDailyPnl();
    PortfolioParams pp = pf.getParams();
    pp.max_exposure = 1e12;
    pp.max_loss = 1e12;
    pf.setParams(pp);

    RecoveryConfig rc = RecoveryConfig{};
    rc.cooldown_ms = 0;
    rc.check_interval_ms = 0;
    rc.max_recovery_count = 10;
    rc.recovery_threshold = 0.95;
    rm.setRecoveryConfig(rc);
    rm.setCurrentTime(1'000'000ULL);

    rm.blockLong();  // 经访问器置 TS true
    rm.blockShort();
    ASSERT_TRUE(ts.long_blocked.load());
    ASSERT_TRUE(ts.short_blocked.load());
    ASSERT_TRUE(rm.canRecover(&pf)) << "测试前提: 空仓干净组合 canRecover 应通过";
    const bool recovered = rm.checkAndRecover(&pf);
    EXPECT_TRUE(recovered);
    EXPECT_FALSE(ts.long_blocked.load()) << "checkAndRecover 未解除 TS 单源 long_blocked";
    EXPECT_FALSE(ts.short_blocked.load());

    // 未注入 TS 的裸 RM: 本地兜底成员自洽 (兼容 test_p0_risk_guards 等独立 RM 测试)
    FutuRiskMonitor bare_rm;
    bare_rm.blockLong();
    EXPECT_TRUE(bare_rm.isLongBlocked());
    bare_rm.blockShort();
    EXPECT_TRUE(bare_rm.isShortBlocked());
    bare_rm.resetDaily();
    EXPECT_FALSE(bare_rm.isLongBlocked());
    EXPECT_FALSE(bare_rm.isShortBlocked());
}

TEST(DirectionBlockSingleSource, RiskCoordinatorSetDepsAutoLinksAndBlockSideConsistent)
{
    FutuPortfolio pf;
    FutuRiskMonitor rm;
    TradingState ts;
    OrderRouter router;
    CoordinatorConfig cfg;

    ApplicationDeps deps;
    deps.portfolio = &pf;
    deps.risk_monitor = &rm;
    deps.trading_state = &ts;
    deps.order_router = &router;
    deps.cfg = &cfg;

    RiskCoordinator rc;
    rc.setDeps(deps); // 即使未经 StrategyCoordinator::wireDeps, setDeps 也自动注入单源指针

    // ts->block* 先置 true 后, 再走 rm->block* 不重复告警; 这里直接模拟 RiskCoordinator 顺序:
    // rm->blockLong() 先 (发边沿告警+写 TS), ts->blockLong() 后 (幂等)
    std::vector<std::string> alerts;
    rm.setAlertBridgeSink([&](const std::string& t, const std::string&) { alerts.push_back(t); });

    rm.blockLong();
    ts.blockLong();
    rm.blockLong();
    EXPECT_TRUE(rm.isLongBlocked());
    EXPECT_TRUE(ts.long_blocked.load());
    int n = 0;
    for (const auto& a : alerts) if (a == "LONG_BLOCKED") ++n;
    EXPECT_EQ(n, 1);

    rm.unblockLong();
    EXPECT_FALSE(rm.isLongBlocked());
    EXPECT_FALSE(ts.long_blocked.load());
}

TEST(TradingStateV3, ExitToQuotingClearsErrorOriginAndTransitionWhitelistUnchanged)
{
    TradingState ts;
    ASSERT_TRUE(ts.setQuotingPhaseWithErrorOrigin(QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_RATE));
    ASSERT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_ORDER_RATE);
    ts.enterCloseout();
    ASSERT_EQ(ts.phase.load(), MmPhase::CLOSEOUT);

    ts.exitToQuoting();
    EXPECT_EQ(ts.phase.load(), MmPhase::QUOTING);
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE) << "exitToQuoting 残留旧 _error_origin";

    // canTransitionQuoting 代码白名单保持原样 (本批仅注释纠偏, 不改转移矩阵)
    ASSERT_TRUE(ts.setQuotingPhase(QuotingPhase::RISK_HALTED));
    EXPECT_TRUE(ts.canTransitionQuoting(QuotingPhase::NORMAL));
    EXPECT_FALSE(ts.canTransitionQuoting(QuotingPhase::TOXICITY));
    EXPECT_FALSE(ts.setQuotingPhase(QuotingPhase::TOXICITY));
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::RISK_HALTED);
    ts.resumeFromRisk();
    EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
}
