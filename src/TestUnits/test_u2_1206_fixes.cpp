//==============================================================================
// 2026-12-06 U2 修复批回归 (审计报告 WT_FUTUCORE_CODE_LOG_AUDIT_2026-12-05):
//   ① LimitPricePolicy mid<=0 守卫 —— 原实现 dist_lower=(0-lower)/tick 为负
//      恒 <=0.5, 空盘口/脏 tick 误判 L3 锁板 → 双边暂停 (2.9-5);
//   ② LimitPricePolicy L2/L3 边沿语义 —— 进入阻断/退出恢复的行为不变式
//      (日志边沿节流不可断言, 行为标志可断言) (2.9-6);
//   ③ RealizedToxicity 跨线程收编 —— TdSpi(onCalibration) × MdSpi(analyze)
//      并发冒烟 (原裸读写 7-double struct 可撕裂, C++ UB) (2.8)。
//==============================================================================

#include <gtest/gtest.h>

#include <thread>
#include <vector>

#include "../WtFutuCore/quoting/QuotePolicyChain.h"
#include "../WtFutuCore/toxicity/RealizedToxicity.h"

using namespace futu;

namespace
{
QuotePolicyContext makeCtx(double mid, double last_price = 0.0)
{
	QuotePolicyContext ctx;
	ctx.code = "SHFE.ao2701";
	ctx.mid = mid;
	ctx.tick_size = 1.0;
	ctx.upper_limit = 100.0;
	ctx.lower_limit = 90.0;
	ctx.last_price = last_price;
	ctx.timestamp = 1000;
	return ctx;
}
} // namespace

// ① mid=0 (空盘口/脏 tick): 不得误判 L3 锁板, 双边保持允许
TEST(U2LimitPrice, ZeroMidDoesNotTriggerLocked)
{
	LimitPricePolicy policy;
	QuotePolicyContext ctx = makeCtx(0.0); // mid=0, last=0 (无成交)
	QuoteState st;
	st.l0_bid = 99.0;
	st.l0_ask = 101.0;

	policy.apply(ctx, st);

	EXPECT_TRUE(st.allow_bid) << "mid=0 时 dist_lower 为负, 原实现恒触发 L3 双边暂停";
	EXPECT_TRUE(st.allow_ask);
	EXPECT_DOUBLE_EQ(st.spread_mult, 1.0) << "mid=0 时不应进入 L1 加宽";
}

// ② L3 锁板: mid 贴板 (dist<=0.5) → 双边阻断; 离开锁板 → 恢复
TEST(U2LimitPrice, LockedEdgeEnterAndExit)
{
	LimitPricePolicy policy;
	QuoteState st;

	// 进入 L3: mid=99.6, dist_upper=0.4 <= 0.5
	QuotePolicyContext locked = makeCtx(99.6);
	policy.apply(locked, st);
	EXPECT_FALSE(st.allow_bid);
	EXPECT_FALSE(st.allow_ask);

	// 持续锁板: 行为保持阻断 (日志只报一次, 不可断言; 行为必须幂等)
	QuoteState st2;
	policy.apply(locked, st2);
	EXPECT_FALSE(st2.allow_bid);
	EXPECT_FALSE(st2.allow_ask);

	// 离开锁板: mid=95, dist=5/5 → L2 区间 (block 双侧加仓) 但非 L3
	QuotePolicyContext near = makeCtx(95.0);
	QuoteState st3;
	policy.apply(near, st3);
	EXPECT_FALSE(st3.allow_bid) << "dist_upper=5<=10 → L2 block bid";
	EXPECT_FALSE(st3.allow_ask) << "dist_lower=5<=10 → L2 block ask";

	// 远离涨跌停: mid=95 但上下限放宽 → 全恢复
	QuotePolicyContext far_ctx;
	far_ctx.code = "SHFE.ao2701";
	far_ctx.mid = 500.0;
	far_ctx.tick_size = 1.0;
	far_ctx.upper_limit = 600.0;
	far_ctx.lower_limit = 400.0;
	QuoteState st4;
	policy.apply(far_ctx, st4);
	EXPECT_TRUE(st4.allow_bid);
	EXPECT_TRUE(st4.allow_ask);
}

// ②b L2 单侧: 仅距涨停 <=10 → 只 block bid, ask 保留
TEST(U2LimitPrice, L2SingleSideBlock)
{
	LimitPricePolicy policy;
	QuotePolicyContext ctx = makeCtx(92.0); // dist_upper=8<=10, dist_lower=2<=10 → 双侧
	QuoteState st;
	policy.apply(ctx, st);
	EXPECT_FALSE(st.allow_bid);
	EXPECT_FALSE(st.allow_ask);

	// 距涨停 8 ticks、距跌停 12 ticks → 仅 block bid
	QuotePolicyContext ctx2;
	ctx2.code = "SHFE.ao2701";
	ctx2.mid = 92.0;
	ctx2.tick_size = 1.0;
	ctx2.upper_limit = 100.0;
	ctx2.lower_limit = 80.0;
	QuoteState st2;
	policy.apply(ctx2, st2);
	EXPECT_FALSE(st2.allow_bid);
	EXPECT_TRUE(st2.allow_ask);
}

// ③ RealizedToxicity 跨线程并发冒烟: TdSpi 写 × MdSpi 读, 不得崩溃/撕裂
TEST(U2RealizedToxicity, ConcurrentCalibrationAndAnalyze)
{
	RealizedToxicity rt;
	RealizedToxicityConfig cfg;
	cfg.min_samples = 3;
	rt.setConfig(cfg);

	std::atomic<bool> stop{false};
	std::thread writer([&] {
		CalibrationResult cal{};
		cal.direction_bias = 0.1;
		cal.toxicity_level = 0.5;
		cal.high_toxicity = false;
		cal.recommended_side = 0;
		cal.sample_size = 10;
		cal.confidence = 0.8;
		cal.buy_adverse_ratio = 0.4;
		cal.sell_adverse_ratio = 0.6;
		for (int i = 0; i < 20000 && !stop.load(); ++i) {
			cal.toxicity_level = 0.3 + 0.4 * (i % 2);
			rt.onCalibration(cal);
		}
	});
	std::thread reader([&] {
		for (int i = 0; i < 20000 && !stop.load(); ++i) {
			RealizedToxicityResult r = rt.analyze();
			// 撕裂检测: 任一字段出现 NaN/越界即失败 (struct 拷贝撕裂的典型症状)
			EXPECT_TRUE(std::isfinite(r.adverse_ratio));
			EXPECT_TRUE(std::isfinite(r.decayed_score));
			EXPECT_LE(r.adverse_ratio, 1.0);
			EXPECT_GE(r.adverse_ratio, 0.0);
		}
	});
	writer.join();
	stop.store(true);
	reader.join();

	// 终态一致: 至少一次校准后 hasData, analyze 产出有限值
	EXPECT_TRUE(rt.hasData());
	RealizedToxicityResult fin = rt.analyze();
	EXPECT_TRUE(std::isfinite(fin.decayed_score));
}

//==============================================================================
// 2026-12-06 U3-5 "保护失效"修复批回归 (审计报告 2.9):
//   ④ SpreadOptimizer base_spread=0 除零 → spread_mult NaN → runaway 熔断静默旁路;
//   ⑤ VPIN 桶余量结转 (原关桶整体重置丢弃溢单余量, 与注释矛盾);
//   ⑥ TickTransactionInferer 容量满覆盖路径对称扣减 (原绕过 prune 扣减 → 单调漂移)。
//==============================================================================

#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/toxicity/PredictiveToxicity.h"
#include "../WtFutuCore/signals/TickTransactionInferer.h"

// ④a fromVariant 边界校验: 0 值被钳到安全默认
TEST(U3SpreadOptimizer, FromVariantClampsZeroValues)
{
	GLFTParams p = GLFTParams::fromVariant(nullptr, 0.0, 0.0, 30.0);
	EXPECT_DOUBLE_EQ(p.base_spread, 1.0) << "base_spread=0 必须被钳制 (除零 NaN 源头)";
	EXPECT_DOUBLE_EQ(p.tick_size, 1.0);
	EXPECT_DOUBLE_EQ(p.depth_normalization, 100.0);
	EXPECT_DOUBLE_EQ(p.vol_percentile_scale, 50.0);
	EXPECT_GT(p.max_spread_mult, 0.0);
}

// ④b 运行期纵深防御: setParams 直灌 base_spread=0 (绕过 fromVariant) →
//     spread_mult 不得为 NaN/inf (原: 0/0=NaN → runaway 熔断比较恒 false)
TEST(U3SpreadOptimizer, ZeroBaseSpreadProducesFiniteMult)
{
	SpreadOptimizer opt("SHFE.ao2701");
	GLFTParams p;
	p.base_spread = 0.0; // 非法值直灌 (模拟配置绕过校验路径)
	p.tick_size = 1.0;
	p.portfolio_max_delta = 30.0;
	opt.setParams(p);

	SignalContext sig;
	PortfolioContext pctx;
	GLFTResult res = opt.computeOptimalQuote(100.0, 0.0, sig, 0.0, &pctx);
	EXPECT_TRUE(std::isfinite(res.spread_mult)) << "base_spread=0 → spread_mult NaN (12-06 修复前形态)";
	EXPECT_DOUBLE_EQ(res.spread_mult, 1.0);
	EXPECT_TRUE(std::isfinite(res.bid_price));
	EXPECT_TRUE(std::isfinite(res.ask_price));
}

// ⑤ VPIN 桶余量结转: 溢单在桶边界拆分, 闭桶恰好 bucket_size, 余量带入下桶。
//   bucket=1000: 买1200 → 桶1=1000买(imb=1.0)+结转200买; 卖800 → 桶2=200买+800卖
//   (imb=|200-800|/1000=0.6); 买1000 → 桶3=1000买(imb=1.0)。
//   vpin=(1.0+0.6+1.0)/3≈0.8667; 修复前 (余量丢弃): 三桶 imb 全 1.0 → vpin=1.0。
TEST(U3Vpin, BucketRemainderCarriedToNextBucket)
{
	PredictiveToxicity pt;
	PredictiveToxicityConfig cfg;
	cfg.vpin_bucket_size = 1000;
	cfg.min_warmup_buckets = 2;
	cfg.vpin_window = 50;
	pt.setConfig(cfg);
	pt.setBucketSize(1000);

	pt.onTrade(100.0, 1200, true, 1000);  // 桶1 闭 (恰好1000买), 结转 200 买
	pt.onTrade(100.0, 800, false, 2000);  // 桶2 闭 (200买+800卖=1000), 结转 0
	pt.onTrade(100.0, 1000, true, 3000);  // 桶3 闭 (1000买)

	PredictiveToxicityResult res = pt.analyze();
	ASSERT_TRUE(res.vpin_ready);
	EXPECT_NEAR(res.vpin, (1.0 + 0.6 + 1.0) / 3.0, 1e-9)
		<< "桶余量未结转 (修复前形态: vpin=1.0, 溢单 200 买被丢弃)";
}

// ⑥ 容量满覆盖对称扣减: 256 容量环, 等音量买单推断灌 300 条 ——
//    稳态 buy_volume 应恒等于 256 条时的值 (每覆盖一条先对称扣减);
//    修复前: 覆盖不扣减 → buy_volume 单调膨胀到 300 条口径。
TEST(U3Inferer, CapacityOverwriteDeductsSymmetrically)
{
	TickTransactionInferer inf;
	inf.setContract("INE.ec2701");
	const uint64_t T0 = 1000000;
	const double per_record = 10.0 * (0.2 + 10.0 / 30.0); // volume×confidence (既有测试口径)

	inf.inferFromTick(99.0, 99.5, 100000, 100000, 99.2, 0, T0); // prime
	// 灌满 256 容量环 (ask 每 tick 消耗 10 → 买方向推断, volume=10, conf=0.2+10/30)
	for (int i = 1; i <= 256; ++i) {
		auto t = inf.inferFromTick(99.0, 99.5, 100000, 100000.0 - 10 * i, 99.5, 10, T0 + i);
		ASSERT_TRUE(t.is_buy_initiated) << "iter " << i;
	}
	const double vol_at_256 = inf.getFlowStats().buy_volume;
	EXPECT_NEAR(vol_at_256, 256 * per_record, 1e-6);

	// 再灌 44 条 (覆盖 44 条最旧记录): 稳态下 buy_volume 不得增长
	for (int i = 257; i <= 300; ++i) {
		auto t = inf.inferFromTick(99.0, 99.5, 100000, 100000.0 - 10 * i, 99.5, 10, T0 + i);
		ASSERT_TRUE(t.is_buy_initiated) << "iter " << i;
	}
	const double vol_at_300 = inf.getFlowStats().buy_volume;
	EXPECT_NEAR(vol_at_300, vol_at_256, 1e-6)
		<< "容量覆盖未对称扣减: buy_volume 随覆盖单调膨胀 (修复前形态: 300 条口径)";
	EXPECT_NEAR(vol_at_300, 256 * per_record, 1e-6);
}
