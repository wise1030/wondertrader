//==============================================================================
// 2026-12-06 U3-6 零测试模块补测 (审计报告 2.7/2.9 "补测最高优先"):
//   ① SessionPhaseManager::sectionIndex 跨午夜节回绕 (U3-4 修复回归 ——
//      原实现午夜后恒 -1, 统计沉默 watchdog 判定在夜盘后半夜失效);
//   ② BilateralQuoteStats::onSessionStart 段起点复位 (U3-4 修复回归 ——
//      原遗漏致每日首段 live 行 el/cov 恒 0, 义务考核覆盖率失真);
//   ③ QuotePolicyChain 策略表驱动: RiskWidenPolicy 软/硬/复位语义、
//      ColdStartPolicy 保守重算、ObligationBand retreat 硬边界与 tick_size 守卫 (v2.0)。
//==============================================================================

#include <gtest/gtest.h>

#include "../Includes/WTSSessionInfo.hpp"
#include "../WtFutuCore/closeout/SessionPhaseManager.h"
#include "../WtFutuCore/quoting/BilateralQuoteStats.h"
#include "../WtFutuCore/quoting/QuotePolicyChain.h"
#include "../WtFutuCore/quoting/QuoteMode.h"
#include "../WtFutuCore/toxicity/SelfTradeCalibrator.h"
#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/monitor/PerformanceMonitor.h"

using namespace futu;
using namespace wtp;

namespace
{
WTSSessionInfo* makeNightSession()
{
	// 夜盘节 21:00 → 02:30 (+1d), 框架 addTradingSection 经 offsetTime 处理跨日
	WTSSessionInfo* sess = WTSSessionInfo::create("NIGHT", "NIGHT", 0);
	sess->addTradingSection(2100, 230);
	return sess;
}

WTSSessionInfo* makeDaySession()
{
	WTSSessionInfo* sess = WTSSessionInfo::create("DAY", "DAY", 0);
	sess->addTradingSection(900, 1500);
	return sess;
}

ValidQuoteSnapshot makeBilateralSnap()
{
	ValidQuoteSnapshot snap;
	snap.has_valid_bid = true;
	snap.has_valid_ask = true;
	snap.weighted_bid_price = 99.0;
	snap.weighted_ask_price = 101.0;
	snap.tick_size = 1.0;
	snap.best_bid_price = 99.0;
	snap.best_ask_price = 101.0;
	return snap;
}

// 解析 live 行 el/cov 字段 (格式: ts=... el=%llu cov=%.6f ...)
bool parseElCov(const std::string& line, uint64_t& el, double& cov)
{
	unsigned long long el_ll = 0;
	double cov_d = 0.0;
	int n = std::sscanf(line.c_str(), "ts=%*u:%*u type=%*s code=%*s bil=%*llu ses=%*llu ratio=%*f el=%llu cov=%lf",
	                    &el_ll, &cov_d);
	el = el_ll;
	cov = cov_d;
	return n == 2;
}
} // namespace

// ① 跨午夜节: 21:00→02:30, 午夜后 (00:10) 必须归属该节 (修复前恒 -1)
TEST(U3SessionPhase, SectionIndexOvernightWrap)
{
	SessionPhaseManager mgr;
	mgr.setSessionInfo("INE.ec2701", makeNightSession());

	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 2115), 0) << "21:15 节内";
	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 10), 0)
		<< "00:10 (HHMM=0010) 午夜后必须归属跨午夜节 (12-06 修复前恒 -1)";
	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 100), 0) << "01:00 午夜后节内";
	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 230), 0) << "02:30 节末边界";
	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 300), -1) << "03:00 节外";
	EXPECT_EQ(mgr.sectionIndex("INE.ec2701", 2000), -1) << "20:00 节前节外";
}

// ② 日切复位: 昨日末段起点残留不得使今日首段 el/cov 恒 0
TEST(U3BilateralStats, SessionStartResetsSectionAnchor)
{
	BilateralQuoteStats stats;
	stats.setSessionInfo(makeDaySession(), "TEST");

	ValidQuoteSnapshot snap = makeBilateralSnap();
	// 昨日 14:59: 段起点播种 (lazy) + 双边计时
	stats.update(snap, 1459, 0);
	stats.update(snap, 1459, 30);

	// 日切: onSessionStart 必须复位 _section_start_units/_last_update_units
	stats.onSessionStart(900);

	// 今日 09:00 起 update (间隔 60s < 120s 间隙钳制阈值, 避免触发休市重播语义)
	stats.update(snap, 900, 0);
	stats.update(snap, 901, 0);

	std::string line = stats.formatLiveString(901, 30);
	ASSERT_FALSE(line.empty());
	uint64_t el = 0;
	double cov = 0.0;
	ASSERT_TRUE(parseElCov(line, el, cov)) << "live 行解析失败: " << line;
	EXPECT_EQ(el, 90u) << "今日首段 el 应为 09:00→09:01:30=90s; "
	                       "修复前形态: 昨日段起点残留 → el=0 全天 (line: "
	                       << line << ")";
	EXPECT_GT(cov, 0.0) << "段内覆盖率不得恒 0 (line: " << line << ")";
}

// ③a RiskWidenPolicy: 软响应无状态分档 + 硬闩锁 max + reset 归一
TEST(U3QuotePolicy, RiskWidenSoftHardReset)
{
	RiskWidenPolicy pol;

	// 软响应: util 分档 (l1=0.8 → ×1.2, l2=0.9 → ×1.5), 无状态回落
	pol.tickSoft(0.85, 0.8, 0.9, false);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.2);
	pol.tickSoft(0.95, 0.8, 0.9, false);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.5);
	pol.tickSoft(0.5, 0.8, 0.9, false);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.0) << "软响应无状态: util 回落即归 1.0";

	// risk_halted 期软响应冻结
	pol.tickSoft(0.95, 0.8, 0.9, true);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.0) << "halted 期 tickSoft 不得改倍数";

	// 硬闩锁: max 语义 (低档位不降级), reset 归一
	pol.onHardWiden(0.95, 0.9);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.5);
	pol.onHardWiden(0.85, 0.9);
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.5) << "硬闩锁 max: 低档位不得降级";
	pol.reset();
	EXPECT_DOUBLE_EQ(pol.multiplier(), 1.0);

	// apply: spread_mult 乘倍数 + l0 绕中心对称拉宽 (v7.8 死写修复语义)
	pol.onHardWiden(0.95, 0.9);
	QuotePolicyContext ctx;
	ctx.code = "SHFE.ao2701";
	ctx.tick_size = 1.0;
	QuoteState st;
	st.spread_mult = 2.0;
	st.l0_bid = 98.0;
	st.l0_ask = 102.0;
	pol.apply(ctx, st);
	EXPECT_DOUBLE_EQ(st.spread_mult, 3.0) << "2.0 × 1.5";
	EXPECT_DOUBLE_EQ(st.l0_bid, 97.0) << "中心 100 半宽 2→3 对称拉宽";
	EXPECT_DOUBLE_EQ(st.l0_ask, 103.0);
}

// ③b ColdStartPolicy: 冷启动保守重算 —— spread_mult 提至 max, l0 绕 mid 含 skew 重建
TEST(U3QuotePolicy, ColdStartConservativeRebuild)
{
	SpreadOptimizer opt("SHFE.ao2701");
	GLFTParams p;
	p.base_spread = 2.0;
	p.tick_size = 1.0;
	p.max_spread_mult = 3.0;
	p.portfolio_max_delta = 30.0;
	opt.setParams(p);

	ColdStartPolicy pol;
	QuotePolicyContext ctx;
	ctx.code = "SHFE.ao2701";
	ctx.mid = 100.0;
	ctx.tick_size = 1.0;
	ctx.cold_start = true;
	ctx.spread_opt = &opt;

	QuoteState st;
	st.skew = 1.0; // +1 tick
	st.spread_mult = 1.0;
	pol.apply(ctx, st);

	EXPECT_DOUBLE_EQ(st.spread_mult, 3.0);
	// half = tick×base×max/2 = 1×2×3/2 = 3; bid=mid-half+skew=98, ask=mid+half+skew=104
	EXPECT_DOUBLE_EQ(st.l0_bid, 98.0);
	EXPECT_DOUBLE_EQ(st.l0_ask, 104.0);

	// 非冷启动: 不动
	QuotePolicyContext ctx2 = ctx;
	ctx2.cold_start = false;
	QuoteState st2;
	st2.spread_mult = 1.0;
	st2.l0_bid = 99.0;
	st2.l0_ask = 101.0;
	pol.apply(ctx2, st2);
	EXPECT_DOUBLE_EQ(st2.spread_mult, 1.0);
	EXPECT_DOUBLE_EQ(st2.l0_bid, 99.0);
}

// ③c (v2.0): ObligationBand retreat 硬边界检验 (内钳不抬回 retreat 上限) + tick_size=0 守卫
TEST(U3QuotePolicy, ObligationBandRetreatHardBoundAndTickGuard)
{
	ObligationBandInput in;
	in.mid = 100.0; in.tick_size = 0.0; // tick_size=0 守卫: 不得崩溃/除零
	in.best_bid = 99.0; in.best_ask = 101.0;
	in.upper_limit = 130.0; in.lower_limit = 70.0;
	in.max_spread_ticks = 10; in.protect_ticks = 1.0; in.price_protection = true;
	in.raw_bid = 99.0; in.raw_ask = 101.0;
	in.bid_retreat_active = true; in.bid_retreat_price = 98.0;
	EXPECT_FALSE(computeObligationBand(in).valid) << "tick_size=0 必须安全拒绝";

	in.tick_size = 1.0;
	const ObligationBandResult r = computeObligationBand(in);
	ASSERT_TRUE(r.valid);
	EXPECT_LE(r.bid, 98.0 + 1e-9) << "retreat 硬检验: bid 不得高于 成交价-2跳 的退锚价";
	EXPECT_GT(r.bid, 0.0);

	// retreat 与 W_max 冲突: 卖腿 retreat 下限抬到 112 (买 teenie 上限 100, 间距需 >10) -> pt_max=2 内装不下
	in.bid_retreat_active = false;
	in.ask_retreat_active = true; in.ask_retreat_price = 112.0;
	EXPECT_FALSE(computeObligationBand(in).valid) << "retreat 硬边界导致装不进 W_max 时必须 invalid 触发暂停风控";

	// 对照: 关闭 retreat 硬边界后同一盘口同一 W_max 可正常报价
	in.ask_retreat_active = false;
	EXPECT_TRUE(computeObligationBand(in).valid);
}

// ④ U3.7-L2: P² 在线分位数精度 (替代 getSummary 锁内 7×16K 排序) ——
//    均匀分布 1..10000, p50/p99 误差 <5%; getSummary 冒烟 (无排序路径)。
TEST(U3PerfOnlineQuantiles, P2AccuracyAndSummarySmoke)
{
	OnlineQuantiles q;
	for (uint64_t v = 1; v <= 10000; ++v)
		q.add(v);
	EXPECT_EQ(q.count(), 10000u);
	EXPECT_NEAR(q.mean(), 5000.5, 1.0);
	EXPECT_NEAR(q.p50(), 5000.0, 250.0) << "P² p50 误差应 <5%";
	EXPECT_NEAR(q.p99(), 9900.0, 250.0) << "P² p99 误差应 <5%";
	EXPECT_DOUBLE_EQ(q.max(), 10000.0);

	// reset 清零 (日切语义)
	q.reset();
	EXPECT_EQ(q.count(), 0u);
	EXPECT_DOUBLE_EQ(q.p99(), 0.0);

	// getSummary 冒烟: 各通道记录后摘要含通道行且无异常
	PerformanceMonitor pm;
	for (uint64_t v = 100; v <= 200; ++v) {
		pm.recordTickToQuote(v * 1000);
		pm.recordOrderToAck(v * 2000);
		pm.recordCancelToAck(v * 1500);
	}
	std::string summary = pm.getSummary();
	EXPECT_NE(summary.find("Tick-to-Quote:"), std::string::npos) << summary;
	EXPECT_NE(summary.find("Order-to-Ack:"), std::string::npos) << summary;
	EXPECT_NE(summary.find("Cancel-to-Ack:"), std::string::npos) << summary;
	EXPECT_NE(summary.find("(n=101)"), std::string::npos) << summary;

	// reset 后摘要通道行消失 (当日累计口径清零)
	pm.reset();
	std::string after = pm.getSummary();
	EXPECT_EQ(after.find("Tick-to-Quote:"), std::string::npos) << after;
}

//==============================================================================
// 2026-12-06 U3 设计实施批回归 (U3_DESIGN_2026-12-06 用户确认后实施):
//   ⑦ U3.1 昨收盘价基准恒等式法 (用户裁定口径, 三场景+退化);
//   ⑧ U3.3 RiskResume 恢复公共核 (halt 态全清);
//   ⑨ U3.5 积压降级梯子滞回;
//   ⑩ U3.6 adverse 评估窗上限 [win/2, win]。
//==============================================================================

#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/risk/RiskResumeHelper.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"

// ⑦ U3.1: 恒等式三场景 + 退化路径
TEST(U3DailyPnl, CloseBasisIdentity)
{
	// 场景1: 隔夜持仓跳空归入新一日 —— BOD=5, 昨收99, mark103 → 5×(103−99)×10=200
	{
		FutuPortfolio pf;
		pf.addContract("SHFE.ao2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
		pf.setShadowFromEngine("SHFE.ao2701", 5.0, 0.0, 0.0); // 昨持仓 5
		pf.resetDailyPnl();                                    // BOD 快照 pos_bod=5
		pf.seedDayAnchor("SHFE.ao2701", 99.0);
		pf.markToMarket("SHFE.ao2701", 103.0);
		EXPECT_NEAR(pf.getTotalPnL(), 200.0, 1e-9) << "隔夜跳空必须计入新一日 (无日界漏损)";
	}

	// 场景2: 当日开平精确 —— 买5@100 卖5@101, mult=10 → +50
	{
		FutuPortfolio pf;
		pf.addContract("SHFE.ao2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
		pf.resetDailyPnl(); // BOD=0
		pf.seedDayAnchor("SHFE.ao2701", 99.0);
		pf.onTradeFill("SHFE.ao2701", true, 0, 5.0, 100.0);  // 买开
		pf.setShadowFromEngine("SHFE.ao2701", 5.0, 0.0, 0.0);
		pf.onTradeFill("SHFE.ao2701", true, 1, 5.0, 101.0);  // 平多 (卖)
		pf.setShadowFromEngine("SHFE.ao2701", 0.0, 0.0, 0.0);
		pf.markToMarket("SHFE.ao2701", 101.0);
		EXPECT_NEAR(pf.getTotalPnL(), 50.0, 1e-9) << "当日开平: 现金流恒等式精确";
	}

	// 场景3: 设计稿例 —— BOD=5@昨收99, 平3@101, 余2@mark103 → (206−495)×10+3030=140
	{
		FutuPortfolio pf;
		pf.addContract("SHFE.ao2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
		pf.setShadowFromEngine("SHFE.ao2701", 5.0, 0.0, 0.0);
		pf.resetDailyPnl();
		pf.seedDayAnchor("SHFE.ao2701", 99.0);
		pf.onTradeFill("SHFE.ao2701", true, 1, 3.0, 101.0); // 平昨仓 (卖)
		pf.setShadowFromEngine("SHFE.ao2701", 2.0, 0.0, 0.0);
		pf.markToMarket("SHFE.ao2701", 103.0);
		EXPECT_NEAR(pf.getTotalPnL(), 140.0, 1e-9);
	}

	// 场景4: 无昨收退化 —— 镜像口径 (realized + unrealized 锚定差)
	{
		FutuPortfolio pf;
		pf.addContract("SHFE.ao2701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
		pf.resetDailyPnl();
		pf.markToMarket("SHFE.ao2701", 101.0); // last_price>0 但 preclose=0 → 退化
		pf.setShadowFromEngine("SHFE.ao2701", 5.0, 7.0, 11.0); // 首镜像: 锚=11 → unrealized 差=0
		EXPECT_NEAR(pf.getTotalPnL(), 7.0, 1e-9) << "退化=镜像口径: realized(7)+锚定差(0)";
		pf.setShadowFromEngine("SHFE.ao2701", 5.0, 7.0, 15.0); // unrealized 差=15−11=4
		EXPECT_NEAR(pf.getTotalPnL(), 11.0, 1e-9) << "退化=镜像口径: 7+4";
	}
}

// ⑧ U3.3: 恢复公共核 —— halt 全态清除 + 幂等
TEST(U3RiskResume, ApplyClearsAllHaltState)
{
	TradingState ts;
	FutuRiskMonitor rm;
	RiskWidenPolicy widen;

	ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
	ts.blockLong();
	ts.blockShort();
	rm.pauseQuoting();
	rm.blockLong();
	rm.blockShort();
	widen.onHardWiden(0.95, 0.9);
	ASSERT_EQ(widen.multiplier(), 1.5);
	ASSERT_EQ(ts.qphase.load(), QuotingPhase::RISK_HALTED);

	RiskResume::apply(ts, rm, widen, nullptr, "test");

	EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
	EXPECT_TRUE(ts.canBuy()) << "方向软禁必须解除";
	EXPECT_TRUE(ts.canSell());
	EXPECT_FALSE(rm.isQuotingPaused());
	EXPECT_FALSE(rm.isLongBlocked());
	EXPECT_FALSE(rm.isShortBlocked());
	EXPECT_DOUBLE_EQ(widen.multiplier(), 1.0) << "riskWiden 必须归一 (残留会永久放大报价宽度)";
	EXPECT_EQ(ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);

	// 幂等: 二次调用无副作用
	RiskResume::apply(ts, rm, widen, nullptr, "test2");
	EXPECT_EQ(ts.qphase.load(), QuotingPhase::NORMAL);
	EXPECT_DOUBLE_EQ(widen.multiplier(), 1.0);
}

// ⑨ U3.5: 梯子滞回 (进入/保持/退出阈值)
TEST(U3Backlog, LadderHysteresis)
{
	// 2026-12-22: 阈值上调至 1000/4000 (滞回 500/2000), 断言同步更新
	StrategyCoordinator::BacklogLadder l;
	EXPECT_EQ(l.update(100), 0);
	EXPECT_EQ(l.update(1200), 1) << ">1000ms 进入 L1";
	EXPECT_EQ(l.update(600), 1) << "滞回保持 (500~1000 不降)";
	EXPECT_EQ(l.update(480), 0) << "<500ms 退出 L1";
	EXPECT_EQ(l.update(4500), 1) << "单步进入 (0→1, 不跳级)";
	EXPECT_EQ(l.update(4100), 2) << ">4000ms L1→L2";
	EXPECT_EQ(l.update(2500), 2) << "滞回保持 (2000~4000 不降)";
	EXPECT_EQ(l.update(1900), 1) << "<2000ms L2→L1";
	EXPECT_EQ(l.update(480), 0);
}

// ⑩ U3.6: adverse 评估窗 [win/2, win] —— 出窗 fill 剔除
TEST(U3Calibrator, AdverseEvaluationWindowBound)
{
	SelfTradeCalibrator cal;
	SelfTradeCalibratorConfig cfg;
	cfg.tick_size = 1.0;
	cfg.toxicity_window_ms = 1000;
	cal.setConfig(cfg);

	cal.recordFill("SHFE.ao2701", 100.0, 5.0, true, 100.0, 2.0, 0);
	cal.onTick("SHFE.ao2701", 101.0, 600); // elapsed=600 ∈ [500,1000] → 计入
	EXPECT_DOUBLE_EQ(cal.getCalibration("SHFE.ao2701").sample_size, 1.0);

	// 新成交置脏触发重析 (缓存门控: 无新 fill 不重算 —— 既有语义)
	cal.recordFill("SHFE.ao2701", 100.0, 5.0, true, 100.0, 2.0, 1400);
	cal.onTick("SHFE.ao2701", 101.0, 1600);
	// fill@0: elapsed=1600 > win → 出窗剔除; fill@1400: elapsed=200 < win/2 → 未成熟
	EXPECT_DOUBLE_EQ(cal.getCalibration("SHFE.ao2701").sample_size, 0.0)
		<< "出窗 fill 不得再参与 (修复前: 10× 保留期内持续计入, was_adverse 随行情翻转)";
}
