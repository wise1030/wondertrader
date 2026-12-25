//==============================================================================
// F-core P1-6 阶段 3 前置回归(2026-09-19): 收盘清算状态机不变式
//   背景: 阶段 3 要把清算状态收敛为"单一权威"; 收敛前先用用例钉住现状不变式:
//     ① 合法/非法转移矩阵 ② 失败→限时重试链 ③ **卡死守卫**(非 force reset 被状态机拒绝,
//     session begin 必须用 force=true 硬清) —— 对应 2026-08-31 R8-c 立案的
//     "closeout FAILED 后重试死锁/上一日残留 FLATTENING 导致永久死锁" 同类缺陷;
//     ④ 触发即 pauseQuoting ⇒ P1-6 原因位图应出现 QUOTING_PAUSED (跨阶段一致性)。
//==============================================================================

#include <gtest/gtest.h>

#include "../WtFutuCore/FutuRiskMonitor.h"
#include "../WtFutuCore/HaltReason.h"
#include "../WtFutuCore/HaltGate.h"

using namespace futu;

namespace
{
void driveTo(FutuRiskMonitor& rm, CloseoutSub target, uint64_t ts)
{
	// 按合法路径推进: IDLE→TRIGGERED→DRAINING→ASSESSING→EXECUTING→COMPLETED/FAILED
	switch (target)
	{
	case CloseoutSub::TRIGGERED:
		rm.markCloseoutTriggered(ts);
		break;
	case CloseoutSub::DRAINING:
		rm.markCloseoutTriggered(ts);
		rm.markCloseoutDraining(ts + 1);
		break;
	case CloseoutSub::FAILED:
		rm.markCloseoutTriggered(ts);
		rm.markCloseoutDraining(ts + 1);
		rm.markCloseoutFailed(ts + 2);
		break;
	case CloseoutSub::EXECUTING:
		rm.markCloseoutTriggered(ts);
		rm.markCloseoutDraining(ts + 1);
		rm.transitionCloseoutSub(CloseoutSub::ASSESSING, ts + 2);
		rm.transitionCloseoutSub(CloseoutSub::EXECUTING, ts + 3);
		break;
	default:
		break;
	}
}
} // namespace

// 初态 + 触发链 + 时间戳落地
TEST(FutuCloseoutState, TriggerChainAndTimestamps)
{
	FutuRiskMonitor rm;
	HaltReasons hr;                 // §20.9 批 1: 实例位图
	rm.setHaltReasons(&hr);
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
	EXPECT_FALSE(rm.isCloseoutTriggered());

	hr.clearAll();
	rm.markCloseoutTriggered(1000);
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::TRIGGERED);
	EXPECT_TRUE(rm.isCloseoutTriggered());           // 非 IDLE 即视为"清算进行中"
	EXPECT_GT(rm.getCloseoutSubInfo().trigger_time, 0u); // CORE-11c: trigger_time 内部 steadyNowMs 域 (忽略外部 ts)
	// 触发时 pauseQuoting() ⇒ P1-6 原因位图必须同步出现 QUOTING_PAUSED (跨阶段一致性)
	EXPECT_TRUE(hr.has(HR_QUOTING_PAUSED));

	rm.markCloseoutDraining(2000);
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::DRAINING);
	EXPECT_GE(rm.getCloseoutSubInfo().flatten_start, rm.getCloseoutSubInfo().trigger_time); // steady 单调不减

	rm.markCloseoutCompleted(3000);
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);
	EXPECT_TRUE(rm.isCloseoutCompleted());
	EXPECT_GE(rm.getCloseoutSubInfo().complete_time, rm.getCloseoutSubInfo().flatten_start); // steady 单调不减

	hr.clearAll();
}

// 非法转移必须被状态机拒绝且不改状态 (IDLE 只能 → TRIGGERED)
TEST(FutuCloseoutState, IllegalTransitionsRejected)
{
	FutuRiskMonitor rm;
	HaltReasons hr;
	rm.setHaltReasons(&hr);
	EXPECT_FALSE(rm.transitionCloseoutSub(CloseoutSub::EXECUTING, 1));
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
	EXPECT_FALSE(rm.transitionCloseoutSub(CloseoutSub::COMPLETED, 1));
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);

	// TRIGGERED 不能直接跳 ASSESSING (必须经 DRAINING)
	rm.markCloseoutTriggered(10);
	EXPECT_FALSE(rm.transitionCloseoutSub(CloseoutSub::ASSESSING, 11));
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::TRIGGERED);

	hr.clearAll();
}

// 失败 → 限时重试: 早于 retry_interval 拒绝, 到点放行; 超过 max_retries 后不再重试
TEST(FutuCloseoutState, FailedRetriesAreBoundedAndTimed)
{
	FutuRiskMonitor rm;
	HaltReasons hr;
	rm.setHaltReasons(&hr);
	uint64_t fake_steady = 100000; // CORE-11c: checkCloseoutRetry 内部只读单调时钟, 注入可控时钟替代外部 ts 参数
	rm.setMonotonicClockForTest([&]() { return fake_steady; });
	driveTo(rm, CloseoutSub::FAILED, 100);
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED);
	const auto info = rm.getCloseoutSubInfo();
	ASSERT_GT(info.retry_interval_ms, 0u);

	// 未到重试间隔 ⇒ 拒绝 (同步推进注入的 fake_steady 到间隔前 1ms, 确保真实测试时间边界而非停在 fail_time)
	fake_steady = info.fail_time + info.retry_interval_ms - 1;
	EXPECT_FALSE(rm.checkCloseoutRetry(info.fail_time + info.retry_interval_ms - 1));
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED);

	// 到点 ⇒ 进入 RETRYING
	fake_steady = info.fail_time + info.retry_interval_ms;
	EXPECT_TRUE(rm.checkCloseoutRetry(info.fail_time + info.retry_interval_ms));
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::RETRYING);

	// 重试预算耗尽 (retry_count >= max_retries) ⇒ 不再重试 (需人工干预)
	FutuRiskMonitor rm2;
	HaltReasons hr2;
	rm2.setHaltReasons(&hr2);
	uint64_t fake_steady2 = 500000;
	rm2.setMonotonicClockForTest([&]() { return fake_steady2; });
	for (uint32_t i = 0; i < 5; ++i)
	{
		rm2.transitionCloseoutSub(CloseoutSub::TRIGGERED, 1 + i * 100000);
		rm2.transitionCloseoutSub(CloseoutSub::DRAINING, 2 + i * 100000);
		rm2.transitionCloseoutSub(CloseoutSub::FAILED, 3 + i * 100000);
		rm2.transitionCloseoutSub(CloseoutSub::RETRYING, 4 + i * 100000);
	}
	EXPECT_GE(rm2.getCloseoutSubInfo().retry_count, rm2.getCloseoutSubInfo().max_retries);
	// 将内部时钟推进到 retry_interval 之后: 仍拒绝重试才证明是预算耗尽闩锁拦截而非仅时间未到
	fake_steady2 = rm2.getCloseoutSubInfo().fail_time + rm2.getCloseoutSubInfo().retry_interval_ms + 500;
	EXPECT_FALSE(rm2.checkCloseoutRetry(fake_steady2));

	hr.clearAll();
}

// 卡死守卫: 非 force 的 reset 被状态机拒绝 (EXECUTING → IDLE 非法), force=true 必须硬清
//   —— 对应 FutuRuntimeOps::onSessionBegin 的 resetCloseout(true) 语义 (R8-c 同类缺陷)
TEST(FutuCloseoutState, SessionBeginForceResetBreaksStuckState)
{
	FutuRiskMonitor rm;
	HaltReasons hr;
	rm.setHaltReasons(&hr);
	driveTo(rm, CloseoutSub::EXECUTING, 100);
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::EXECUTING);

	rm.resetCloseout(false); // 非 force: 状态机不允许 EXECUTING → IDLE
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::EXECUTING) << "非 force reset 不应能清掉活动态";

	rm.resetCloseout(true); // session begin: 强制清态 (硬边界)
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
	EXPECT_FALSE(rm.isCloseoutTriggered());
	const auto info = rm.getCloseoutSubInfo();
	EXPECT_EQ(info.trigger_time, 0u);
	EXPECT_EQ(info.flatten_start, 0u);
	EXPECT_EQ(info.retry_count, 0u);

	// session begin 的实际序列 (FutuRuntimeOps::onSessionBegin): resetDaily + resetCloseout(true)
	rm.markCloseoutTriggered(5000);
	rm.resetDaily();
	rm.resetCloseout(true);
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);

	hr.clearAll();
}

// COMPLETED → IDLE 是唯一允许的"回 IDLE"转移 (夜盘收尾后复位)
TEST(FutuCloseoutState, CompletedAllowsResetToIdle)
{
	FutuRiskMonitor rm;
	HaltReasons hr;
	rm.setHaltReasons(&hr);
	rm.markCloseoutTriggered(1);
	rm.markCloseoutDraining(2);
	rm.markCloseoutCompleted(3);
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::COMPLETED);

	rm.resetCloseout(false); // COMPLETED → IDLE 在矩阵内, 无需 force
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);

	hr.clearAll();
}

// 12-06 U2-3 回归: 重试耗尽 → FAILED_FINAL 一次性升级闩锁 ——
// 原实现 checkCloseoutRetry 在耗尽态每 tick 打一条 ERROR (11-17 实测 85s×157 行)
// 且无外送告警; 现首次耗尽置闩锁 + broadcastAlert(CLOSEOUT_FAILED_FINAL) 一次,
// 之后静默; 闩锁仅由 resetCloseout 复位, 复位后新失败周期可重新走重试链。
TEST(FutuCloseoutState, MaxRetryExhaustionLatchesFailedFinalOnce)
{
	FutuRiskMonitor rm;
	HaltReasons hr;
	rm.setHaltReasons(&hr);

	// 耗尽重试预算 (默认 max_retries=3): 驱动 4 个 FAILED 周期
	for (uint32_t i = 0; i < 4; ++i)
	{
		rm.transitionCloseoutSub(CloseoutSub::TRIGGERED, 1 + i * 100000);
		rm.transitionCloseoutSub(CloseoutSub::DRAINING, 2 + i * 100000);
		rm.transitionCloseoutSub(CloseoutSub::FAILED, 3 + i * 100000);
		if (i + 1 < 4)
			rm.transitionCloseoutSub(CloseoutSub::RETRYING, 4 + i * 100000);
	}
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED);
	ASSERT_GE(rm.getCloseoutSubInfo().retry_count, rm.getCloseoutSubInfo().max_retries);

	// 耗尽态: 反复调用均拒绝 (首次置闩锁+告警, 后续静默 —— 日志/告警不可断言,
	// 行为不变式: 永不进入 RETRYING, 状态保持 FAILED)
	for (int i = 0; i < 5; ++i)
	{
		EXPECT_FALSE(rm.checkCloseoutRetry(1'000'000'000ull + i * 10000));
		EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED)
			<< "FAILED_FINAL 闩锁后不得再进入 RETRYING (第 " << i << " 次调用)";
	}

	// session 复位 (force) → 闩锁清除, 新失败周期恢复有界重试能力
	rm.resetCloseout(true);
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::IDLE);
	ASSERT_EQ(rm.getCloseoutSubInfo().retry_count, 0u);

	uint64_t fake_steady = 50'000'000; // CORE-11c: 单调时钟注入验证退避间隔
	rm.setMonotonicClockForTest([&]() { return fake_steady; });
	driveTo(rm, CloseoutSub::FAILED, 2'000'000'000ull);
	ASSERT_EQ(rm.getCloseoutSub(), CloseoutSub::FAILED);
	const auto info = rm.getCloseoutSubInfo();
	fake_steady = info.fail_time + info.retry_interval_ms;
	EXPECT_TRUE(rm.checkCloseoutRetry(0)) // 外部时间戳参数被忽略 (传 0 亦只按内部单调时钟判)
		<< "resetCloseout 后闩锁必须清除, 新周期首个重试应放行";
	EXPECT_EQ(rm.getCloseoutSub(), CloseoutSub::RETRYING);

	hr.clearAll();
}
