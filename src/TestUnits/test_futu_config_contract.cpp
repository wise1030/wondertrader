//==============================================================================
// F-core P1-4 阶段 3(2026-09-19): 配置契约测试
//   目的: 把"权威静态配置必须与代码读取集一致"变成可执行断言, 并固化热参注册表一致性:
//     ① 代码读了但权威静态配置漏键 ⇒ 静默用默认值 (19.10 审计发现 live 22 处; 本次又发现
//        权威 src 漏 performance.alertThrottleMs / zombieLatch.maxHoldMs 两个键)
//     ② 热参注册表内部一致性: paramNames() 与 hotLiveSpecs() 单一规格表一一对应、无重复键漂移
//        (热参运行期持久化走 JSON 快照 hotparam_state_<sid>.json 显式覆盖项, 不再读 hotparams.yaml 文件热更)
//   另外固化 P1-4 阶段 2 的"派生值单一来源"行为 (min_profit_threshold_ticks)。
//==============================================================================

#include <gtest/gtest.h>

#include <string>
#include <algorithm>
#include <set>
#include <vector>

#include "../WTSUtils/WTSCfgLoader.h"
#include "../WtFutuCore/config/FutuHotParamManager.h"
#include "../WtFutuCore/config/FutuHotParamLive.h"
#include "../WtFutuCore/arb/AsyncArbitrageExecutor.h"
#include "../WtFutuCore/arb/SpreadArbitrageManager.h"

using namespace futu;

namespace
{
/// 权威配置目录 (src/WtFutuCore/config/):
/// 优先使用 CMake 注入的本源树绝对路径 WT_FUTU_AUTHORITY_CONFIG_DIR (rsync 原生沙箱/异目录构建时
/// 也严格指向当前被编译的同一份 src/WtFutuCore/config/, 不依赖编译器 __FILE__ 是相对还是绝对路径);
/// 未注入宏时回退 __FILE__ 同级推导。
std::string authorityDir()
{
#ifdef WT_FUTU_AUTHORITY_CONFIG_DIR
	const std::string dir = WT_FUTU_AUTHORITY_CONFIG_DIR;
	return (!dir.empty() && dir.back() == '/') ? dir : (dir + "/");
#else
	const std::string src(__FILE__);
	const size_t slash = src.find_last_of('/');
	const std::string dir = (slash == std::string::npos) ? std::string(".") : src.substr(0, slash);
	return dir + "/../WtFutuCore/config/";
#endif
}

bool hasKey(wtp::WTSVariant* node, const char* key) { return node != nullptr && node->get(key) != nullptr; }

/// 断言一组键存在; 失败信息逐键列出, 便于定位
void expectKeys(wtp::WTSVariant* node, const std::vector<const char*>& keys, const char* what)
{
	ASSERT_NE(node, nullptr) << what << ": 节点缺失";
	for (const char* k : keys)
		EXPECT_TRUE(hasKey(node, k)) << what << ": 权威配置缺键 '" << k << "' (代码读了但配置没写 ⇒ 静默用默认值)";
}
} // namespace

// 权威 src 配置: 四源存在 + 关键键齐备 (P1-4 显式化清单)
TEST(FutuConfigContract, AuthorityConfigsContainAllExplicitKeys)
{
	const std::string dir = authorityDir();

	// ---- 主配置: 策略参数节点 ----
	wtp::WTSVariant* root = WTSCfgLoader::load_from_file(dir + "config.yaml");
	ASSERT_NE(root, nullptr) << "无法加载当前编译源树权威配置 " << dir << "config.yaml (请确认该目录来自本构建 src 树)";
	wtp::WTSVariant* strategies = root->get("strategies");
	ASSERT_NE(strategies, nullptr);
	wtp::WTSVariant* uft = strategies->get("uft");
	ASSERT_NE(uft, nullptr);
	wtp::WTSVariant* params = uft->get(static_cast<uint32_t>(0));
	ASSERT_NE(params, nullptr);
	params = params->get("params");

	expectKeys(params, {"maxOrders", "maxPendingPerSide"}, "config.yaml 根级");
	expectKeys(params, {"coordinatorConfig", "spreadArbitrageConfig"}, "config.yaml 路径键");
	expectKeys(params->get("hotparam"), {"controlEnabled", "restorePersisted", "allowRiskHotUpdate", "stateDir"}, "config.yaml hotparam");
	expectKeys(params->get("logging"), {"hotQuoteEnabled", "hotQuoteSampleEvery"}, "config.yaml logging");
	expectKeys(params->get("performance"), {"alertThrottleMs", "criticalThresholdNs"}, "config.yaml performance");
	expectKeys(params->get("quoting"),
	           {"levelQtyMultiplier", "obligationLevel", "scoutQty", "improveRetreatRatio", "maxPriceDeviation",
	            "useBilateralQuote", "obligationMaxSpreadTicks", "quoteMode"},
	           "config.yaml quoting");
	expectKeys(params->get("closeout"),
	           {"closeOnly", "drainTimeoutMs", "sweepThresholdMs", "sweepTicks", "depthRatioPassive", "depthRatioMid",
	            "depthRatioAggressive"},
	           "config.yaml closeout");
	expectKeys(params->get("risk")->get("frequency"),
	           {"checkIntervalMs", "cooldownMs", "recoveryThreshold", "orderRatePauseMs",
	            "autoClearIrreversibleOnReset", "maxConsecutiveSameSide", "sameSideWindowMs", "sameSidePauseMs",
	            "positionWarningL1", "positionWarningL2", "positionHardBlockRatio"},
	           "config.yaml risk.frequency");
	root->release();

	// ---- coordinator.yaml ----
	wtp::WTSVariant* croot = WTSCfgLoader::load_from_file(dir + "coordinator.yaml");
	ASSERT_NE(croot, nullptr);
	wtp::WTSVariant* coord = croot->get("coordinator");
	ASSERT_NE(coord, nullptr);
	wtp::WTSVariant* modules = coord->get("modules");
	expectKeys(modules->get("zombieLatch"), {"reprobeMs", "telemetryMs", "maxHoldMs"}, "coordinator zombieLatch");
	wtp::WTSVariant* sig = modules->get("signalAggregator");
	expectKeys(sig->get("model"), {"rollingWindow", "rollingInterval", "icUpdateInterval"}, "coordinator model");
	expectKeys(sig->get("signals")->get("lead_lag"), {"window", "maxAgeMs"}, "coordinator lead_lag");
	croot->release();

	// ---- spread_arbitrage.yaml ----
	wtp::WTSVariant* aroot = WTSCfgLoader::load_from_file(dir + "spread_arbitrage.yaml");
	ASSERT_NE(aroot, nullptr);
	wtp::WTSVariant* arb = aroot->get("spread_arbitrage");
	ASSERT_NE(arb, nullptr);
	expectKeys(arb, {"minProfitThresholdTicks", "minSignalConfidence", "signalCooldownMs"}, "spread_arbitrage 根级");
	expectKeys(arb->get("asyncExecutor"),
	           {"signalIntervalUs", "maxWaitUs", "ticksPerSignal", "waitMode", "tickQueueSize", "orderQueueSize"},
	           "spread_arbitrage asyncExecutor");
	wtp::WTSVariant* pair0 = arb->get("pairs")->get(static_cast<uint32_t>(0));
	expectKeys(pair0, {"leg1Multiplier", "leg2Multiplier", "ratio2"}, "spread_arbitrage pairs[0]");
	aroot->release();
}

// 热参注册表内部一致性（无文件依赖）：paramNames 与 hotLiveSpecs 一一对应、无重复键
TEST(FutuConfigContract, HotParamRegistryMatchesSpecTableWithoutDuplicates)
{
	const char* const* names = FutuHotParamManager::paramNames();
	const HotLiveSpec* specs = hotLiveSpecs();
	std::set<std::string> seen;
	for (uint32_t i = 0; i < static_cast<uint32_t>(HP_COUNT); ++i)
	{
		ASSERT_NE(names[i], nullptr);
		EXPECT_STREQ(names[i], specs[i].key);
		EXPECT_EQ(specs[i].id, i);
		EXPECT_TRUE(seen.insert(names[i]).second) << "duplicate hot param key: " << names[i];
	}
}

// 派生值单一来源: executor 实时读 manager (P1-4 阶段 2), manager 未接线时回退注入值
TEST(FutuConfigContract, MinProfitThresholdHasSingleSource)
{
	SpreadArbitrageManager mgr;
	SpreadArbitrageConfig cfg;
	cfg.min_profit_threshold_ticks = 2.5;
	mgr.setConfig(cfg);

	AsyncArbitrageExecutor exec;
	exec.setArbitrageManager(&mgr);
	EXPECT_DOUBLE_EQ(exec.minProfitThreshold(), 2.5);

	// manager 侧变更必须立刻可见 (此前是 assembly 期一次性拷贝 ⇒ 变更不传导)
	cfg.min_profit_threshold_ticks = 7.0;
	mgr.setConfig(cfg);
	EXPECT_DOUBLE_EQ(exec.minProfitThreshold(), 7.0);

	// 未接线回退到注入值 (保持既有行为/单测可用性)
	exec.setArbitrageManager(nullptr);
	exec.setMinProfitThreshold(3.0);
	EXPECT_DOUBLE_EQ(exec.minProfitThreshold(), 3.0);
}
