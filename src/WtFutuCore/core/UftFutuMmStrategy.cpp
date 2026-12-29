#include <csignal>
#include <filesystem>
#include <mutex>
#include <cerrno>
/*!
* \file UftFutuMmStrategy.cpp
* \brief GLFT+Alpha Market-Making Strategy Implementation (as UFT Strategy)
*
* 集成业务模块：
*   - FutuPortfolio: 持仓管理、Delta计算、对冲
*   - FutuQuoter: 多档位报价执行
*   - SpreadOptimizer: GLFT价差优化
*   - MicroAlphaEngine: Alpha预测引擎
*   - ToxicFlowDetector: VPIN毒性检测
*   - AutoCancelPolicy: 自动撤单策略
*   - FutuRiskMonitor: 风险监控
*   - Level2DataAdapter: Level2数据适配
*   - PerformanceAnalyzer: 绩效分析
*/
#include "core/UftFutuMmStrategy.h"
#include <cstring>
#include <cstdio>
#include "core/FutuModuleAssembler.h"
#include "infra/FutuTime.h"  // 19.35: replayMsFromTick
#include "core/FutuRuntimeOps.h"
#include "config/FutuConfigAudit.h" // F-core P1-4(2026-09-19): 配置读取审计
#include "core/FutuEnginePort.h" // 唯一的引擎实现依赖入口 (UftStraContext/EventNotifier)
#include "../../Includes/IUftStraCtx.h"
#include "order/OrderApiGuard.h"
#include "order/OrderIdUtils.h"
#include <map>

namespace
{
/// F-core P1-4(2026-09-19): 配置审计白名单 —— 命中前缀不计入 unknown。
///   来源: CONFIG.md §7 死键清单 + 框架/外部拥有键 + 运行态差异键 (评审约束 2)。
void registerConfigAuditWhitelist(futu::ConfigAudit& audit)
{
    // CONFIG.md §7 死键 (配了也不生效, 历史遗留)
    audit.addWhitelistPrefix("modules");                    // 主配置 modules 整节零读取
    audit.addWhitelistPrefix("stpMinPriceGap");             // 根级, STP 权威在 coordinator.yaml
    audit.addWhitelistPrefix("portfolio.hedgeDeltaThreshold");
    audit.addWhitelistPrefix("portfolio.hedgeCooldownMs");
    audit.addWhitelistPrefix("quoting.alwaysObligation");
    audit.addWhitelistPrefix("useHedging");

    // 归档死键 (代码已删, 仅残留在历史 BT 配置/hotparams):
    //   - quoting.maxObligationSpread / obligationOnlyL0 / qtyDecay
    //     (config.yaml:112 注释: 旧 obligationOnlyL0/alwaysObligation 已从代码移除)
    //   - risk.frequency.flattenThreshold / pauseThreshold (现行阈值键为 positionBreach*/sameSide*)
    //   - 历史死键 delta_skew_threshold / delta_skew_factor
    //     (coordinator.yaml:138 注释: R14 已删除 deltaSkewThreshold/deltaSkewFactor 键)
    //   历史注释，见 CONFIG.md §7; 在此之前按白名单豁免。
    audit.addWhitelistPrefix("quoting.maxObligationSpread");
    audit.addWhitelistPrefix("quoting.obligationOnlyL0");
    audit.addWhitelistPrefix("quoting.qtyDecay");
    // v2.1 退役死键/假开关白名单 (线上/历史 yaml 残留仍兼容忽略, unknown=0, 绝不假读取装生效):
    //   - qtyDecayFactor: 历史 F1 手数衰减参数, v2.0 拍板三模式主手数统一为 base_qty 满手数后已废止不再生效;
    //   - obligTargetSpreadTicks: 内钳软目标宽度从未参与 v2.0 内钳计算, 同步删除有害超范围拒载校验;
    //   - scoutCancelOnFill / scoutEscalateMain: scout 成交恒快撤 scout 并强制连带撤主单, 布尔开关无意义;
    //   - requoteAfterFillMinIntervalMs: requoteAfterFill 已退役, 重挂统一在下一 tick processQuoting (coordinator 根路径)。
    audit.addWhitelistPrefix("quoting.qtyDecayFactor");
    audit.addWhitelistPrefix("quoting.obligTargetSpreadTicks");
    audit.addWhitelistPrefix("quoting.scoutCancelOnFill");
    audit.addWhitelistPrefix("quoting.scoutEscalateMain");
    audit.addWhitelistPrefix("requoteAfterFillMinIntervalMs");
    audit.addWhitelistPrefix("risk.frequency.flattenThreshold");
    audit.addWhitelistPrefix("risk.frequency.pauseThreshold");
    audit.addWhitelistPrefix("delta_skew_threshold");
    audit.addWhitelistPrefix("delta_skew_factor");
    // 批次E(2026-09-19③) 删除的死键 (解析存在但逻辑从不消费), 远程旧文件过渡期豁免
    // (全路径匹配: 白名单为精确或"前缀+."匹配, 裸键名不匹配嵌套路径):
    audit.addWhitelistPrefix("modules.selfTradePrevention.allowSamePrice");
    audit.addWhitelistPrefix("modules.selfTradePrevention.priceAdjustTicks");
    audit.addWhitelistPrefix("modules.selfTradePrevention.stpMinPriceGap");
    audit.addWhitelistPrefix("modules.correlationManager.spreadZThreshold");

    // 文档化可选/说明性键 (缺失属预期, 不重复告警)
    audit.addWhitelistPrefix("contracts.alias");     // 人工可读别名, 无消费点
    audit.addWhitelistPrefix("contracts.multiplier"); // loader 注释: 可选, 缺省从基础数据取
    audit.addWhitelistPrefix("contracts.tickSize");   // 同上

    // 未启用特性/休眠子策略的子键 (P1-4 阶段 2 审计首次覆盖 spread_arbitrage.yaml 时发现;
    //   启用对应特性后这些键会被读取, 届时白名单不影响其正常记账)
    audit.addWhitelistPrefix("spread_arbitrage.arb_close");            // C0 分级平仓默认 enabled:false
    audit.addWhitelistPrefix("spread_arbitrage.statistical.pairsTrading"); // 子策略未启用 (仅 mean_reversion 生效)

    // 框架/外部模块拥有 (runer 侧消费, 策略不读)
    audit.addWhitelistPrefix("basefiles");
    audit.addWhitelistPrefix("parsers");
    audit.addWhitelistPrefix("traders");
    audit.addWhitelistPrefix("bspolicy");
    audit.addWhitelistPrefix("env");                        // env.slippage 仅 cta/sel mocker 用
    audit.addWhitelistPrefix("data");
    audit.addWhitelistPrefix("share_domain");
    audit.addWhitelistPrefix("notifier");
    audit.addWhitelistPrefix("writer");
    audit.addWhitelistPrefix("replayer");                   // 回测专用
}
} // namespace
#include "../../Includes/WTSVariant.hpp"
#include "../../Includes/WTSDataDef.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../Includes/WTSMarcos.h"
#include "../../WTSTools/WTSLogger.h"
#include "../../Includes/WTSSessionInfo.hpp"
#include "../../Share/CodeHelper.hpp"
#include "../../Share/TimeUtils.hpp"

// 业务模块头文件
#include "core/FutuPortfolio.h"
#include "quoting/FutuQuoter.h"
#include "quoting/SpreadOptimizer.h"

#include "order/UnifiedOrderTracker.h"
#include "signals/MarketDataContext.h"
#include "closeout/CloseoutExecutor.h"
#include "risk/FutuRiskMonitor.h"
#include "toxicity/ToxicFlowDetector.h"
#include "monitor/PerformanceAnalyzer.h"
#include "monitor/PerformanceMonitor.h"
#include "monitor/TscClock.h"
#include "risk/RiskLiquidator.h"
#include "arb/SpreadArbitrageManager.h"
#include "core/FutuComponentFactory.h"
#include "config/FutuConfigLoader.h"
#include "config/FutuConfig.h"
#include "order/SelfTradePrevention.h"
#include "order/OrderRouter.h"
#include "core/StrategyCoordinator.h"
#include "arb/AsyncArbitrageExecutor.h"
#include "quoting/BilateralQuoteStats.h"
#include "arb/CorrelationManager.h"

// 综合信号组件头文件
#include "signals/TickTransactionInferer.h"
#include "toxicity/SelfTradeCalibrator.h"
#include "signals/SignalAggregator.h" // 新增：信号聚合器
#include "config/FutuConfigValidator.h" // 配置校验

#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <limits>

//==========================================================================
// 回调串行化大锁 (无条件)。历史: V8-R4/P0-3 删 FUTU_CALLBACK_LOCK=0 细粒度
// 开关 (=0 存在 ≥6 处假无锁); V8-R6/WS-F 曾恢复 FUTU_CB_LOCK_BIG 两态宏;
// §20.7 (2026-10-22) 去大锁重评估经数据否决 none 切换 (OCW p99=18.5µs,
// 收益被框架 orderApiMutex 封顶), 宏删除, 大锁无条件化。
//==========================================================================
#define FUTU_CB_LOCK_GUARD() std::lock_guard<std::recursive_mutex> _cb_lock(_cb_mtx)

namespace futu
{

namespace
{
bool isPidAliveForBridgeReg(int pid)
{
    if (pid <= 0) return false;
    return (::kill(pid, 0) == 0 || errno == EPERM);
}

std::mutex g_uiRegMtx;

void registerLiveUiBridgeFile(const std::string& stateDirCfg, const std::string& sid, uint16_t port, const std::string& anchor)
{
    const std::string dir = stateDirCfg.empty() ? std::string("generated/param_store") : stateDirCfg;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string path = dir + "/ui_bridges.json";
    std::lock_guard<std::mutex> lk(g_uiRegMtx);
    std::string cur;
    hotReadTextFile(path, cur);
    const std::string next = upsertUiBridgeRegistryJson(cur, sid.c_str(), port, static_cast<int>(::getpid()),
                                                        anchor.c_str(), isPidAliveForBridgeReg);
    if (!hotAtomicWriteTextFile(path, next))
        WTSLogger::warn("UftFutuMmStrategy[{}] failed to write ui_bridges registry '{}'", sid, path);
}
} // namespace


namespace
{
// §4.5-2: 同合约 owner 静态表收编为文件级命名空间变量, 析构/失败清理可精确按本实例 id() 移除
std::mutex g_contract_owner_mtx;
std::map<std::string, std::string> g_contract_owner_by_code;
} // namespace

//==========================================================================
// 构造/析构
//==========================================================================

UftFutuMmStrategy::UftFutuMmStrategy(const char* id)
    : UftStrategy(id)
{
    // 全部非基类成员均在类内 NSDMI 或默认构造初始化, 避免成员声明重排引发 -Wreorder
}

UftFutuMmStrategy::~UftFutuMmStrategy()
{
    // 1. 提前置停机原子标志: 立即让在途/新回调入口早退 (不持 _cb_mtx)
    _shutting_down.store(true, std::memory_order_release);

    // 2. 不持 _cb_mtx 停异步 arb 线程: arbThreadFunc 不抢 _cb_mtx (仅 _cmd_mtx 短临界区 post 命令,
    //    而 handleRiskAlert 已因 _shutting_down 早退), stop 内置 _stop_requested + notify_all + join 安全退出。
    if (_async_arb)
        _async_arb->stop();

    // 3. 不持 _cb_mtx 停 closeout timer 线程: timer 循环仅 try_lock(_cb_mtx), 10ms 分片睡眠快速响应 stop
    _closeout_timer_stop.store(true, std::memory_order_release);
    if (_closeout_timer_thread.joinable())
        _closeout_timer_thread.join();

    // 4. timer 与 arb 线程均已 join, 不再访问桥; 断开告警 sink 后停 UI/Mon 桥与热参写盘线程
    if (_risk_monitor)
        _risk_monitor->setAlertBridgeSink({});
    if (_order_router)
        _order_router->setMmCancelRequestHook(nullptr);
    _ui_bridge.stop();
    _mon_bridge.stop();
    _hot_mgr.stopLivePersistence();

    // 5. 精确清理静态合约 owner 表中本实例条目
    releaseOwnedContractOwners();

    // 6. 最后持 _cb_mtx 做纯内存标志/队列收尾 (锁内绝不 join 任何线程)
    {
        std::lock_guard<std::recursive_mutex> lk(_cb_mtx);
        _channel_ready.store(false, std::memory_order_release);
        _main_ctx = nullptr;
        _timer_ctx.store(nullptr, std::memory_order_release);
        {
            std::lock_guard<std::mutex> cg(_cmd_mtx);
            _pending_cmds.clear();
            _cmd_has_pending.store(false, std::memory_order_release);
        }
        _rejected_ids_fifo.clear();
        _rejected_ids_set.clear();
        _consumed_reject_ids_fifo.clear();
        _consumed_reject_ids_set.clear();
        _ack_ids_fifo.clear();
        _ack_ids_set.clear();
        _channel_cancel_resweep_ids.clear();
    }
}

//==========================================================================
// 初始化
//==========================================================================

void UftFutuMmStrategy::releaseOwnedContractOwners()
{
    std::lock_guard<std::mutex> lk(g_contract_owner_mtx);
    const std::string self_id = id() ? id() : "";
    for (auto it = g_contract_owner_by_code.begin(); it != g_contract_owner_by_code.end();) {
        // 只删 owner 等于本实例 id 的项, 不误删其它实例后来持有的条目
        if (it->second == self_id)
            it = g_contract_owner_by_code.erase(it);
        else
            ++it;
    }
}

bool UftFutuMmStrategy::init(WTSVariant* cfg)
{
    _init_failed.store(false, std::memory_order_release);
    struct InitFailGuard
    {
        UftFutuMmStrategy* self;
        bool ok = false;
        ~InitFailGuard()
        {
            if (!ok) {
                self->_init_failed.store(true, std::memory_order_release);
                self->releaseOwnedContractOwners();
            }
        }
    } fail_guard{this};
    fail_guard.self = this;

    // 重入 init 先释放本实例上一轮登记的 owner 条目 (只删 owner==id() 项)
    releaseOwnedContractOwners();

    if (!cfg)
        return false;

    // 配置解析与校验已拆分至 FutuConfigLoader (架构重构 C1)
    if (!FutuConfigLoader::load(cfg, _config, _contract_infos, id()))
        return false;

    // per-合约静态报价覆盖表移至 on_init 在 ci.code 最终格式定稿后构建 (防回测 raw_code 恢复三段后键失配)。

    // 2026-12-22: 同进程同合约跨 FutuMM 子策略重复配置检查 (fail-fast 拒绝重复加载)
    // 本地账本按策略独立, 同一合约若分给两个子策略会导致双边各自管理部分库存、物理账户净额互抵/20031。
    {
        std::lock_guard<std::mutex> lk(g_contract_owner_mtx);
        const std::string self_id = id() ? id() : "";
        // 先全量检查再插入 (全有或全无, 不会留下半插入的静态条目)
        for (const auto& ci : _contract_infos) {
            auto it = g_contract_owner_by_code.find(ci.code);
            if (it != g_contract_owner_by_code.end() && it->second != self_id) {
                WTSLogger::error("UftFutuMmStrategy[{}] DUPLICATE CONTRACT CONFIG: {} already owned by strategy [{}] -> init rejected",
                                 id(), ci.code, it->second);
                return false;
            }
        }
        for (const auto& ci : _contract_infos)
            g_contract_owner_by_code[ci.code] = self_id;
    }
    fail_guard.ok = true;
    return true;
}

//==========================================================================
// R1: 告警通道注入 + 套利 alert 转发 (策略层作为组合根)
//==========================================================================

void UftFutuMmStrategy::setEventNotifier(wtp::EventNotifier* notifier)
{
    _event_notifier = notifier;
    // RiskMonitor: 直达 (既有 22 处 broadcastAlert 立即生效)
    if (_risk_monitor)
        _risk_monitor->setEventNotifier(notifier);
    // ArbManager: 经回调 → 本策略 handleRiskAlert → EventNotifier
    // (解耦: ArbManager 不直接依赖 EventNotifier, 保持模块边界清晰)
    if (_spread_arb_manager) {
        _spread_arb_manager->setAlertCallback([this](const RiskAlert& alert) { this->handleRiskAlert(alert); });
    }
}

void UftFutuMmStrategy::handleRiskAlert(const RiskAlert& alert)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    // 2026-08-26: WARNING 级持续态告警 (相关性破裂等) 按 pair+type 60s 节流 --
    // 原实现每 tick 打一行, 2026-08-26 单日 3.4 万行; 附带 value/threshold 便于核对。
    // V10-P1-1b: 节流扩展至 CRITICAL 10s —— drawdown 长停 [0.8x,1.0x]xstop 区间时
    // updateAlerts 每 arb 周期全量重建 STOP_LOSS CRITICAL, 不节流将以 ~200 行/秒
    // 重演刷屏事故 (只换等级)。EMERGENCY 不节流, halt+disable 处置不变。
    uint64_t throttle_window_ms = arbAlertThrottleWindowMs(alert.level);
    bool throttled = false;
    if (throttle_window_ms > 0) {
        const int64_t now_ms = TimeUtils::getLocalTimeNow();
        const std::string key = fmt::format("{}#{}", alert.pair_id, static_cast<int>(alert.type));
        SpinLockGuard _g(_arb_alert_lock);
        int64_t& last = _arb_alert_last_ms[key];
        if (now_ms - last < static_cast<int64_t>(throttle_window_ms))
            throttled = true;
        else
            last = now_ms;
    }

    if (!throttled) {
        WTSLogger::warn("[ARB_RISK] pair={} level={} type={} val={:.4f}/thr={:.4f}: {}{}",
                        alert.pair_id,
                        static_cast<int>(alert.level),
                        static_cast<int>(alert.type),
                        alert.value,
                        alert.threshold,
                        alert.message,
                        (throttle_window_ms > 0) ? fmt::format(" (throttled {}ms)", throttle_window_ms).c_str() : "");
    }

    // CORE-12c / §4.4: 本函数可由 arb 线程上下文调用且不持 _cb_mtx。
    // EMERGENCY 不在 arb 线程多步裸写 haltTrading/setQuotingPhase/disable 状态,
    // 统一投递 ArbEmergency 命令 (Channel/紧急域) 到 _cb_mtx 域执行; 由 Td/on_tick/timer(≤200ms) 兜底消费。
    // 告警日志与桥 risk_alert 外送保留 (无锁有界 pushEvent)。
    if (alert.level == RiskAlert::Level::EMERGENCY) {
        const std::string detail = fmt::format("sid={} pair={} drawdown={:.2f} threshold={:.2f} {}", id(), alert.pair_id,
                                               alert.value, alert.threshold, alert.message);
        pushRiskAlertToBridge("ARB_EMERGENCY", detail);
        postCommand(PendingCommand::Type::ArbEmergency, 0, alert.value, detail);
        WTSLogger::error("[ARB_RISK] EMERGENCY alert received, queued ArbEmergency command for _cb_mtx execution: "
                         "pair={} drawdown={:.2f} >= {:.2f}",
                         alert.pair_id,
                         alert.value,
                         alert.threshold);
    }

    // 转发到 EventNotifier (运维侧订阅 nanomsg topic="ARB_RISK")
    // 节流命中的 WARNING 不外发, 避免运维通道同步被刷爆
    if (_event_notifier && !throttled) {
        std::string msg = fmt::format("[L{}] pair={} type={} val={:.2f}/thr={:.2f}: {}",
                                      static_cast<int>(alert.level),
                                      alert.pair_id,
                                      static_cast<int>(alert.type),
                                      alert.value,
                                      alert.threshold,
                                      alert.message);
        futu::notifyAlert(_event_notifier, "ARB_RISK", msg.c_str());
    }
}

//==========================================================================
// §20.4 测试钩子实现 (2026-10-21)
//==========================================================================

void UftFutuMmStrategy::testInjectEmergencyAlert(double drawdown, double threshold)
{
    // 未装配 RiskMonitor 时自建 (等价生产 FutuModuleAssembler 装配产物;
    // haltTrading 仅触碰原子量/atomic_flag 临界区, 无配置依赖)
    if (!_risk_monitor)
        _risk_monitor.reset(new FutuRiskMonitor());
    RiskAlert alert;
    alert.pair_id = "TEST";
    alert.level = RiskAlert::Level::EMERGENCY;
    alert.type = RiskAlert::Type::STOP_LOSS;
    alert.message = "test emergency";
    alert.value = drawdown;
    alert.threshold = threshold;
    handleRiskAlert(alert);
    // 测试钩子语义为同步走完整处置链: 在 _cb_mtx 域立即消费刚投递的命令 (生产路径不调用本钩子)
    {
        std::lock_guard<std::recursive_mutex> lk(_cb_mtx);
        if (!_shutting_down.load(std::memory_order_acquire))
            drainPendingCommands(_main_ctx, false);
    }
}

bool UftFutuMmStrategy::testIsTradingHalted() const
{
    return _risk_monitor && _risk_monitor->isTradingHalted();
}

bool UftFutuMmStrategy::testCanQuote() const
{
    return _trading_state.canQuote();
}

//==========================================================================
// 业务模块初始化
//==========================================================================

void UftFutuMmStrategy::pushRiskAlertToBridge(const std::string& alert_type, const std::string& detail)
{
    // FutuUiBridge::pushEvent(type, code, v1, v2, text):
    //   ev.type 存 "risk_alert" (前端/middleware 按 e.etype=="risk_alert" 过滤),
    //   ev.code 存具体 alertType (前端 topic 显示), text 带 "sid=<sid> " 前缀供 sid 归属解析。
    if (!_ui_bridge.isEnabled())
        return;
    const std::string text = "sid=" + std::string(id() ? id() : "") + " " + detail;
    _ui_bridge.pushEvent("risk_alert", alert_type.c_str(), 0.0, 0.0, text.c_str());
}

void UftFutuMmStrategy::executeArbEmergencyLocked(double alert_value, const std::string& reason, wtp::IUftStraCtx* ctx)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    wtp::IUftStraCtx* use_ctx = ctx ? ctx : _main_ctx;

    // 若已是 IRREVERSIBLE halt 不重复降级/改写停机快照; 仅确保报价门禁与撤单动作闭合
    const bool already_irrev_halted =
        (_risk_monitor && _risk_monitor->isTradingHalted() &&
         _risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE);

    if (_risk_monitor && !already_irrev_halted) {
        const bool basis_invalid = (_portfolio && _portfolio->hasInvalidCloseBasis());
        const RiskCategory category = basis_invalid ? RiskCategory::REVERSIBLE : RiskCategory::IRREVERSIBLE;
        _risk_monitor->haltTrading(category, -alert_value, /*loss_triggered=*/true);
        if (basis_invalid) {
            WTSLogger::error("[ARB_RISK] EMERGENCY degraded to REVERSIBLE (close-basis missing, drawdown untrusted): {}",
                             reason);
            _risk_monitor->broadcastRiskAlert("ARB_RISK_DEGRADED",
                                              "sid=" + std::string(id()) + " EMERGENCY downgraded to REVERSIBLE: " + reason);
        } else {
            WTSLogger::error("[ARB_RISK] EMERGENCY halt triggered in _cb_mtx domain: {}", reason);
        }
    }

    // §20.4: 报价门禁读 TradingState.qphase, 必须同步提升 RISK_HALTED
    _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);

    // 幂等撤全部 MM 报价 (closeout 执行器不使用 quoter, 不受干扰)
    for (auto& [code, quoter] : _quoters) {
        if (quoter)
            quoter->cancelAll(use_ctx);
    }

    // 撤 router 非 closeout 在途单 (豁免 CLOSEOUT, 不盲清 tracker 活单槽)
    if (_order_router && use_ctx) {
        _order_router->cancelAllBySource(use_ctx, Source::ARBITRAGE);
        _order_router->cancelAllBySource(use_ctx, Source::HEDGING);
        _order_router->cancelAllBySource(use_ctx, Source::RISK_REDUCE);
    }

    if (_async_arb)
        _async_arb->setEnabled(false);
    if (_spread_arb_manager) {
        _spread_arb_manager->disable();
        _arb_disabled_by_emergency.store(true, std::memory_order_release);
    }
}

void UftFutuMmStrategy::syncArbManagerWithHaltRecovery()
{
    if (!_arb_disabled_by_emergency.load(std::memory_order_acquire))
        return;
    if (_startup_aborted.load(std::memory_order_acquire) || _shutting_down.load(std::memory_order_acquire))
        return;
    if (!_spread_arb_manager || !_risk_monitor)
        return;
    if (_risk_monitor->isTradingHalted() || _risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE)
        return;
    // 触发源 (组合止损越限区间) 未消除绝不复活 manager/executor
    if (_spread_arb_manager->hasActivePortfolioStopLossAlert())
        return;

    _spread_arb_manager->enable();
    if (_async_arb)
        _async_arb->setEnabled(true);
    _arb_disabled_by_emergency.store(false, std::memory_order_release);
    WTSLogger::info("UftFutuMmStrategy[{}] [ARB_RISK] stop-loss trigger cleared, arb manager & executor re-enabled", id());
}

void UftFutuMmStrategy::recordRejectLocalId(uint32_t localid)
{
    if (!isValidLocalId(localid))
        return;
    if (!_rejected_ids_set.insert(localid).second)
        return; // 已登记 (localid 唯一, 同号不重复入队, 保持 fifo 与 set 1:1 不变量)
    _rejected_ids_fifo.push_back(localid);
    static constexpr size_t kRejectFifoCap = 4096;
    while (_rejected_ids_fifo.size() > kRejectFifoCap) {
        _rejected_ids_set.erase(_rejected_ids_fifo.front());
        _rejected_ids_fifo.pop_front();
    }
}

bool UftFutuMmStrategy::consumeRejectLocalId(uint32_t localid)
{
    if (!isValidLocalId(localid))
        return false;
    // 已消费过的重复伪撤回调: 命中独立已消费伴生窗口, 仍按伴生幂等处理 (不补挂/不计撤速率)
    if (_consumed_reject_ids_set.find(localid) != _consumed_reject_ids_set.end())
        return true;
    // 首次消费: 从待识别集合移除 (保持 _rejected_ids_set 消费后移除的原契约), 移入独立已消费窗口
    if (_rejected_ids_set.erase(localid) == 0)
        return false;
    for (auto it = _rejected_ids_fifo.begin(); it != _rejected_ids_fifo.end(); ++it) {
        if (*it == localid) {
            _rejected_ids_fifo.erase(it);
            break;
        }
    }
    if (_consumed_reject_ids_set.insert(localid).second)
        _consumed_reject_ids_fifo.push_back(localid);
    static constexpr size_t kConsumedCap = 4096;
    while (_consumed_reject_ids_fifo.size() > kConsumedCap) {
        _consumed_reject_ids_set.erase(_consumed_reject_ids_fifo.front());
        _consumed_reject_ids_fifo.pop_front();
    }
    return true;
}

void UftFutuMmStrategy::initBusinessModules(wtp::IUftStraCtx* ctx)
{
    // 5A-3: 模块装配外移至 FutuModuleAssembler (friend, 引用别名, 零逻辑改动)
    FutuModuleAssembler::assemble(*this, ctx);
}

//==========================================================================
// UFT 策略回调
//==========================================================================

void UftFutuMmStrategy::on_init(IUftStraCtx* ctx)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;

    // D1-03: init 失败后框架仍回调 on_init 时 fail-closed 自救, 绝不启动 timer/arb/订阅/报价
    if (_init_failed.load(std::memory_order_acquire)) {
        _startup_aborted.store(true, std::memory_order_release);
        _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
        if (_risk_monitor)
            _risk_monitor->haltTrading(RiskCategory::IRREVERSIBLE);
        releaseOwnedContractOwners();
        WTSLogger::fatal("UftFutuMmStrategy[{}] on_init entered with _init_failed=true -> _startup_aborted=true, "
                         "startup aborted (fail-closed, no timer/arb/subscribe/quote)",
                         id());
        return;
    }

    // v7.4 P0-2: 实盘回调多线程 (框架核实: MdSpi/TdSpi/ticker 三线程), 全部回调由 _cb_mtx 串行化

    // 保存ctx指针
    _main_ctx = ctx;

    // CORE-14: 按真实宿主 RTTI 校准回测/实盘模式, 不轻信 yaml isBacktest 配置
    // (UftStraContext=实盘引擎宿主; mocker/mock/其它 IUftStraCtx 实现一律视为回测隔离环境)。
    const bool host_live = futu::isLiveEngineContext(ctx);
    if (host_live) {
        if (_config.is_backtest)
            WTSLogger::warn("UftFutuMmStrategy[{}] LIVE host UftStraContext detected but yaml isBacktest=true -> "
                            "force _is_backtest=false", id());
        _is_backtest = false;
    } else {
        if (!_config.is_backtest)
            WTSLogger::warn("UftFutuMmStrategy[{}] non-UftStraContext host (backtest mocker) detected but yaml "
                            "isBacktest=false -> force _is_backtest=true", id());
        _is_backtest = true;
        // 回测热参快照目录隔离: 绝不读写实盘 generated/param_store/hotparam_state_<sid>.json
        if (_config.hotparam.stateDir.empty())
            _config.hotparam.stateDir = "generated/param_store";
        if (_config.hotparam.stateDir.size() < 3 || _config.hotparam.stateDir.compare(_config.hotparam.stateDir.size() - 3, 3, "_bt") != 0)
            _config.hotparam.stateDir += "_bt";
    }
    _config.is_backtest = _is_backtest;
    // D1-02/CORE-14: 在 RTTI 确定最终 _is_backtest 后、装配构建合约表之前, 从原串幂等决定 ci.code 格式:
    //   实盘: 统一两段 EXCH.CODE (TraderAdapter::getContract 按首点切分查裸合约);
    //   回测: 保留 yaml 原串 (HisDataReplayer 的 CodeHelper 以中间段作 pid 查 session, 2段码会把 ec2607 当 pid 导致无 session 跳过全部 tick)。
    if (!_config.anchor_raw_code.empty()) {
        if (_is_backtest) {
            _config.anchor_code = _config.anchor_raw_code;
        } else {
            std::string norm_a;
            if (!FutuConfigLoader::normalizeTwoSegCode(_config.anchor_raw_code, norm_a)) {
                WTSLogger::fatal("UftFutuMmStrategy[{}] invalid anchorCode '{}' for live host -> fail closed", id(), _config.anchor_raw_code);
                _init_failed = true;
                _startup_aborted = true;
                return;
            }
            _config.anchor_code = norm_a;
        }
    }
    for (auto& ci : _contract_infos) {
        if (ci.raw_code.empty())
            continue;
        if (_is_backtest) {
            ci.code = ci.raw_code;
        } else {
            std::string norm_c;
            if (!FutuConfigLoader::normalizeTwoSegCode(ci.raw_code, norm_c)) {
                WTSLogger::fatal("UftFutuMmStrategy[{}] invalid contract code '{}' for live host -> fail closed", id(), ci.raw_code);
                _init_failed = true;
                _startup_aborted = true;
                return;
            }
            ci.code = norm_c;
        }
    }
    // 复核修复 (D1-02c): 以定稿后的 ci.code (实盘两段 / 回测 raw_code 原串) 为键构建 per-合约静态报价覆盖表,
    // 与后续 assembler 建 quoter 的 code 键完全一致, 避免回测三段原串查不到两段 static_ov 被全局默认覆盖。
    _per_contract_quotes.clear();
    for (const auto& ci : _contract_infos) {
        if (ci.base_spread > 0 || ci.base_qty > 0)
            _per_contract_quotes[ci.code] = {ci.base_spread, ci.base_qty};
    }

    WTSLogger::info(
        "UftFutuMmStrategy[{}] mode: {} (isBacktest={}, host_live={})", id(), _is_backtest ? "BACKTEST" : "LIVE", _is_backtest, host_live);

    // R1: 从 ctx 获取 EventNotifier (WtUftRunner 创建 UftStraContext 时已注入 &_notifier)
    if (auto* notifier = futu::resolveEventNotifier(ctx)) {
        setEventNotifier(notifier);
        WTSLogger::info("UftFutuMmStrategy[{}] EventNotifier injected via ctx", id());
    }

    // 默认收盘时间: loader 已设 150000, loadContractInfos 按 anchor 合约 session 推导覆盖
    if (ctx)
        FutuModuleAssembler::loadContractInfos(*this, ctx);

    // 初始化业务模块（在热参初始化/UI 启动之前完成装配）
    initBusinessModules(ctx);

    // D1-03/B4-03/C3-06①: 装配 fail-closed 检查 —— 关键模块缺失或 assembler 判失败一律中止启动
    if (_startup_aborted.load(std::memory_order_acquire) ||
        !_coordinator || !_risk_monitor || !_order_router || !_portfolio || !_order_tracker) {
        _startup_aborted.store(true, std::memory_order_release);
        _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
        if (_risk_monitor)
            _risk_monitor->haltTrading(RiskCategory::IRREVERSIBLE);
        if (_async_arb)
            _async_arb->setEnabled(false);
        releaseOwnedContractOwners();
        WTSLogger::fatal("UftFutuMmStrategy[{}] on_init half-assembled or startup_aborted -> FAIL-CLOSED "
                         "(no timer, no arb, no subscribe, no quoting)", id());
        return;
    }

    if (_performance_monitor)
        _performance_monitor->setStrategyTag(id());

    //============================================================
    // 配置校验（在 initBusinessModules 之后，所有模块参数已加载）
    //============================================================
    {
        FutuConfigValidator::ValidationResult vr;

        // 信号权重校验
        if (!_signal_aggregators.empty()) {
            const auto& sig_cfg = _signal_aggregators.begin()->second->getConfig();
            FutuConfigValidator::validateSignalWeights(sig_cfg.ofi_weight,
                                                       sig_cfg.trade_weight,
                                                       sig_cfg.book_imbalance_weight,
                                                       sig_cfg.momentum_weight,
                                                       sig_cfg.lead_lag_weight,
                                                       vr);
        }

        // GLFT 参数范围校验
        if (!_spread_optimizers.empty()) {
            const auto& glft = _spread_optimizers.begin()->second->getParams();
            FutuConfigValidator::checkRange("base_spread", glft.base_spread, param_spec::BASE_SPREAD.min_val, param_spec::BASE_SPREAD.max_val, vr); // param_spec 统一口径
            FutuConfigValidator::checkRange("phi", glft.phi, 0.01, 2.0, vr);
            FutuConfigValidator::checkPositive("tick_size", glft.tick_size, vr);
            FutuConfigValidator::checkRange("skew_tick_max", glft.skew_tick_max, 1.0, 20.0, vr);
            FutuConfigValidator::checkRange("skew_hysteresis", glft.skew_hysteresis, 0.0, 0.5, vr);
            FutuConfigValidator::checkRange("delta_skew_power", glft.delta_skew_power, 0.5, 3.0, vr);
        }

        // Portfolio 参数校验
        FutuConfigValidator::checkPositive("portfolio_max_delta", _portfolio->getParams().portfolio_max_delta, vr);

        // 单合约 delta/position 语义边界校验 (2026-08-19):
        //   maxDelta = 策略库存软限 (skew/qty衰减/义务/穿越的归一化基准)
        //   maxPosition = 风控硬顶 (仅 halt 闸门)
        for (const auto& ci : _contract_infos) {
            if (ci.max_position > 0 && ci.max_delta <= 0) {
                vr.addWarning(fmt::format("{}: maxDelta 未配置(<=0) — 策略库存调控(skew/衰减/义务)失效, "
                                          "仅剩 maxPosition 硬停",
                                          ci.code));
            } else if (ci.max_position > 0 && ci.max_delta > ci.max_position) {
                vr.addWarning(fmt::format("{}: maxDelta({:.0f}) > maxPosition({:.0f}) — 策略软限高于风控硬顶, "
                                          "义务/穿越等调节到达前即被硬停, 软限无意义",
                                          ci.code,
                                          ci.max_delta,
                                          ci.max_position));
            }
        }

        // 输出结果
        for (const auto& err : vr.errors) {
            WTSLogger::error("UftFutuMmStrategy[{}] Config validation ERROR: {}", id(), err);
        }
        for (const auto& warn : vr.warnings) {
            WTSLogger::warn("UftFutuMmStrategy[{}] Config validation WARNING: {}", id(), warn);
        }
        if (vr.valid) {
            WTSLogger::info(
                "UftFutuMmStrategy[{}] Config validation passed (0 errors, {} warnings)", id(), vr.warningCount());
        } else {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] Config validation FAILED ({} errors, {} warnings) — strategy may misbehave!",
                id(),
                vr.errorCount(),
                vr.warningCount());
        }
    }

    //============================================================
    // 注册热更新参数（运行时可修改，无需重启策略）
    // 仅包含直接影响报价价格计算的参数
    // 仓位管理/风控/对冲等参数需重启生效
    // 注意：必须在 initBusinessModules() 之后注册，
    //       以便从已初始化的模块读取实际参数值作为默认值
    //============================================================

    const auto& coord_mp = _coordinator->getConfig().modules;

    // 从第一个 SpreadOptimizer 读取 GLFTParams 作为默认值
    GLFTParams glft_defaults;
    if (!_spread_optimizers.empty()) {
        auto it = _spread_optimizers.begin();
        if (it->second)
            glft_defaults = it->second->getParams();
    }

    // 从第一个 SignalAggregator 读取权重作为默认值
    SignalAggregatorConfig sig_defaults;
    if (!_signal_aggregators.empty()) {
        auto it = _signal_aggregators.begin();
        if (it->second)
            sig_defaults = it->second->getConfig();
    }

    // 热参数注册已拆分至 FutuHotParamManager (架构重构 C2)
    // B2: 合约级 maxDelta 默认取 anchor 合约配置值 (热更新应用于全部合约)
    double contract_max_delta_default = 0.0;
    for (const auto& ci : _contract_infos) {
        if (ci.code == _config.anchor_code) {
            contract_max_delta_default = ci.max_delta;
            break;
        }
    }
    // 唯一热参内核：JSON 快照持久化 + 命令执行器（原 yaml watcher / sync_param 通道已删除）
    {
        FutuHotParamManager::Targets t;
        t.config = &_config;
        t.quoters = &_quoters;
        t.spread_opts = &_spread_optimizers;
        t.aggregators = &_signal_aggregators;
        t.coordinator = _coordinator.get();
        t.portfolio = _portfolio.get();
        t.per_contract_quotes = &_per_contract_quotes;

        FutuHotParamManager::HotCrossCheckInput cc{};
        cc.num_levels = _config.quoting.num_levels;
        cc.obligation_level = _config.quoting.obligation_level;
        cc.scout_qty = _config.quoting.scout_qty;
        cc.obligation_min_qty = _config.quoting.obligation_min_qty;
        std::vector<double> mps;
        if (_portfolio) {
            for (const auto& cs : _portfolio->getAllContractsSnapshot()) {
                if (cs.max_position > 0) mps.push_back(cs.max_position);
            }
        }
        cc.contract_max_positions = mps.empty() ? nullptr : &mps;

        FutuHotParamManager::LiveOptions lopts;
        lopts.restore_persisted = _is_backtest ? false : _config.hotparam.restorePersisted;
        lopts.allow_risk = _config.hotparam.allowRiskHotUpdate;
        lopts.state_dir = _config.hotparam.stateDir;
        lopts.sid = id();

        // 显式静态 per-合约 contract_max_delta 表 (key=ci.code, 与 portfolio 合约 code 一致)
        {
            std::map<std::string, double> static_cmd;
            for (const auto& ci : _contract_infos) {
                if (ci.max_delta > 0.0 && std::isfinite(ci.max_delta))
                    static_cmd[ci.code] = ci.max_delta;
            }
            _hot_mgr.setStaticContractMaxDelta(static_cmd);
        }

        if (!_hot_mgr.initLiveParams(t, glft_defaults, sig_defaults, coord_mp.alpha_sensitivity,
                                     contract_max_delta_default, _contract_infos, cc, lopts, _is_backtest)) {
            WTSLogger::error("UftFutuMmStrategy[{}] live hot param init failed; components keep static config values", id());
        } else {
            _hot_mgr.applyLiveStateNow(id());
            if (!_is_backtest)
                _hot_mgr.startLivePersistence();
        }
    }

    // F-core P1-4(2026-09-19): 配置读取审计报告 —— 全部配置源读取完毕后统一输出 present/read/unknown/read_missing。
    {
        auto& audit = ConfigAudit::instance();
        registerConfigAuditWhitelist(audit);
        const size_t unknown = audit.report("startup");
        if (unknown > 0)
            WTSLogger::warn("UftFutuMmStrategy[{}] config audit: {} unknown key(s) -- 见上方 [CONFIG-AUDIT] 明细 "
                            "(拼错/死键需加白名单, 或代码缺读取点)",
                            id(),
                            unknown);
    }

    // 输出初始化日志
    WTSLogger::info("UftFutuMmStrategy[{}] initialized: {} contracts, single main pair (mode={})",
                    id(),
                    _contract_infos.size(),
                    quoteModeName(_config.quoting.quote_mode));
    WTSLogger::info("MaxDelta={} (soft)", _config.portfolio.max_delta);
    WTSLogger::info("Modules: spreadOpt={}, toxicity={}",
                    _config.modules.use_spread_optimizer,
                    _config.modules.use_toxicity_detector);

    // 设置跨期套利信号回调
    if (_spread_arb_manager) {
        _spread_arb_manager->setSignalCallback([this](const SpreadSignal& signal) {
            // 信号回调只记录，实际执行在 processSpreadArbitrage 中
            WTSLogger::info("SpreadArb signal: pair={}, type={}, confidence={}",
                            signal.pair_id,
                            (int)signal.type,
                            signal.confidence);
        });
    }

    // 订阅所有合约行情 (ci.code 为 loader 归一化后的两段式 EXCH.CODE)
    if (ctx) {
        for (const auto& ci : _contract_infos) {
            if (_startup_aborted.load(std::memory_order_acquire) || _shutting_down.load(std::memory_order_acquire))
                return;
            ctx->stra_sub_ticks(ci.code.c_str());
            WTSLogger::info("UftFutuMmStrategy[{}] subscribed: {}", id(), ci.code);
        }
    }

    // MonitorBridge: 原 MonSvr 格式契约，仅供离线工具（FutuConsole 不读）(stradata 资金/持仓落盘, 默认关)
    {
        MonitorBridge::Config mbCfg;
        mbCfg.enabled = _config.monitor.enabled;
        mbCfg.flush_interval_ms = _config.monitor.flush_interval_ms;
        _mon_bridge.init(id(), _portfolio.get(), mbCfg);
    }

    // FutuConsole 只读实时 UI 桥 (默认关, 回测强制关; bind 失败仅告警不影响交易)
    if (_config.ui.enabled && !_is_backtest) {
        FutuUiBridge::Config ucfg;
        ucfg.enabled = true;
        ucfg.port = _config.ui.port;
        ucfg.interval_ms = _config.ui.interval_ms;
        ucfg.token = _config.ui.token;
        ucfg.sid = id();
        ucfg.param_control_enabled = _config.hotparam.controlEnabled && !_config.hotparam.controlToken.empty() &&
                                     _hot_mgr.isLiveMode() && !_is_backtest;
        if (_config.hotparam.controlEnabled && _config.hotparam.controlToken.empty())
            WTSLogger::error("UftFutuMmStrategy[{}] params.hotparam.controlEnabled=true but controlToken empty -> bridge write disabled (fail-closed)", id());
        ucfg.control_token = _config.hotparam.controlToken;
        ucfg.param_codes.clear();
        for (const auto& ci : _contract_infos)
            ucfg.param_codes.push_back(ci.code);
        if (_ui_bridge.start(ucfg)) {
            WTSLogger::info("UftFutuMmStrategy[{}] FutuUiBridge listening on 127.0.0.1:{} (market readonly, param_control={}, interval {}ms)",
                            id(), _ui_bridge.boundPort(), ucfg.param_control_enabled, _config.ui.interval_ms);
            {
                FUTU_CB_LOCK_GUARD();
                publishParamStateToBridge(true);
            }
            registerLiveUiBridgeFile(_config.hotparam.stateDir, id(), _ui_bridge.boundPort(), _config.anchor_code);
        } else {
            WTSLogger::error("UftFutuMmStrategy[{}] FutuUiBridge start failed on 127.0.0.1:{} (port busy? trading continues without UI)",
                             id(), _config.ui.port);
        }
    }

    // 2026-12-23 §4.4 / CORE-14 / CORE-11d:
    //   - timer 线程只在实盘 (!is_backtest) 且未中止启动时创建, 消除回测墙钟 timer 随机抢 _cb_mtx 导致不可复现;
    //   - 放到 on_init 尾部 (热参初始化、UI 桥启动、初始 param_state 发布全部完成之后) 再起跑, 防并发读未初始化组件。
    if (!_is_backtest && !_startup_aborted.load(std::memory_order_acquire) &&
        !_shutting_down.load(std::memory_order_acquire)) {
        _timer_ctx.store(ctx, std::memory_order_release);
        if (!_closeout_timer_thread.joinable()) {
            _closeout_timer_stop.store(false, std::memory_order_release);
            _closeout_timer_thread = std::thread([this] { closeoutTimerLoop(); });
        }
    }
}

void UftFutuMmStrategy::on_session_begin(IUftStraCtx* ctx, uint32_t uTDate)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    // V8-R6/WS-E: 命令化 —— big 下 post 后同回调内 drain, 与旧内联逐比特一致。
    // §20.7: none 模式已退役, 恒同回调内 drain。
    postCommand(PendingCommand::Type::SessionBegin, uTDate);
    drainPendingCommands(ctx, true);
}

void UftFutuMmStrategy::on_session_end(IUftStraCtx* ctx, uint32_t uTDate)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    postCommand(PendingCommand::Type::SessionEnd, uTDate);
    drainPendingCommands(ctx, true);
}

//============================================================
// on_tick 子函数 (P2-1a: 从 on_tick 拆出)
//============================================================

void UftFutuMmStrategy::closeoutTimerLoop()
{
    // 200ms 周期 (10ms 分片睡眠确保析构 stop 快速响应), 全程 try_lock(_cb_mtx) 非阻塞, 绝不与回调线程互等。
    while (!_closeout_timer_stop.load(std::memory_order_acquire) &&
           !_shutting_down.load(std::memory_order_acquire))
    {
        for (int i = 0; i < 20; i++)
        {
            if (_closeout_timer_stop.load(std::memory_order_acquire) ||
                _shutting_down.load(std::memory_order_acquire))
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (_closeout_timer_stop.load(std::memory_order_acquire) ||
            _shutting_down.load(std::memory_order_acquire))
            return;

        // 热参命令 200ms 兜底 drain (try_lock 非阻塞)
        if (_ui_bridge.isEnabled() && _ui_bridge.hasPendingParamCmds() &&
            !_closeout_timer_stop.load(std::memory_order_acquire) &&
            !_shutting_down.load(std::memory_order_acquire))
        {
            std::unique_lock<std::recursive_mutex> ulk(_cb_mtx, std::try_to_lock);
            if (ulk.owns_lock() && !_closeout_timer_stop.load(std::memory_order_acquire) &&
                !_shutting_down.load(std::memory_order_acquire))
                drainLiveHotParamsLocked();
        }

        // FutuUiBridge 静默期快照兜底: 按「距上次快照成功发布超过 300ms」判断 (而非距上次 tick),
        // 消除 publish 被 interval 节流延迟或其它路径停更导致的快照冻结。
        if (_ui_bridge.isEnabled() && !_closeout_timer_stop.load(std::memory_order_acquire) &&
            !_shutting_down.load(std::memory_order_acquire))
        {
            const uint64_t nowS = FutuUiBridge::steadyMsNow();
            if (nowS >= _ui_next_pub_ms.load(std::memory_order_relaxed))
            {
                const uint64_t lastPubS = _ui_last_pub_steady_ms.load(std::memory_order_acquire);
                if (lastPubS == 0 || nowS >= lastPubS + 300)
                {
                    wtp::IUftStraCtx* uctx = _timer_ctx.load(std::memory_order_acquire);
                    if (uctx)
                    {
                        std::unique_lock<std::recursive_mutex> ulk(_cb_mtx, std::try_to_lock);
                        if (ulk.owns_lock() && !_closeout_timer_stop.load(std::memory_order_acquire) &&
                            !_shutting_down.load(std::memory_order_acquire))
                            publishUiSnapshotIfDue(uctx, nowS);
                    }
                }
            }
        }

        wtp::IUftStraCtx* ctx = _timer_ctx.load(std::memory_order_acquire);
        if (!ctx || _shutting_down.load(std::memory_order_acquire) ||
            _startup_aborted.load(std::memory_order_acquire))
            continue;

        std::unique_lock<std::recursive_mutex> lk(_cb_mtx, std::try_to_lock);
        if (!lk.owns_lock())
            continue; // 抢不到直接跳过本轮等下一轮, 绝不阻塞锁
        if (_closeout_timer_stop.load(std::memory_order_acquire) ||
            _shutting_down.load(std::memory_order_acquire))
            break;

        // D1-09: Channel 域命令兜底 drain —— 在 closeout 任何提前 continue 判断之前执行。
        // 即使 _cmd_executing 曾被 Td 占住且此后再无新 Td 回调, ChannelLost / ArbEmergency 也在 ≤200ms 被消费。
        drainPendingCommands(ctx, false);

        // CORE-09: closeout FAILED_FINAL 边沿补推 risk_alert (含精确 CLOSEOUT_FAILED_FINAL 关键字与 sid)
        if (_risk_monitor) {
            if (_risk_monitor->isCloseoutFailedFinal()) {
                if (!_closeout_failed_final_alerted) {
                    _closeout_failed_final_alerted = true;
                    pushRiskAlertToBridge("CLOSEOUT_FAILED_FINAL",
                        "CLOSEOUT_FAILED_FINAL closeout reached final failure state, manual intervention required");
                }
            } else {
                _closeout_failed_final_alerted = false;
            }
        }

        // CORE-11d: IDLE 不再跳过 —— R 的 onTimer 内部走 processTriggerImpl 支持 IDLE 窗口首触发,
        // 非交易时段也不在外层 continue (onTimer 继续做在途跟踪, 发单由 Executor is_trading_session 严格拦截)。
        // 心跳门控: 仅在 tick 静默超过 1 秒(或启动后无 tick)时介入, 正常 tick 活跃期由 tick 路径驱动不重复。
        if (_risk_monitor) {
            const uint64_t wall_now = futu::wallNowMs();
            const uint64_t last_tick_wall = _last_tick_wall_ms.load(std::memory_order_acquire);
            const bool tick_silent = (last_tick_wall == 0 || wall_now < last_tick_wall || wall_now - last_tick_wall >= 1000);
            if (tick_silent)
                FutuRuntimeOps::onCloseoutTimer(*this, ctx);
        }
    }
}

void UftFutuMmStrategy::handleQuotingAutoResume()
{
    if (_trading_state.qphase != QuotingPhase::ERROR || _quoting_paused_since == 0)
        return;
    // P0 解耦: ORDER_RATE (R8-a) 进入的 ERROR 由 RiskCoordinator 在速率恢复后自行恢复,
    // 不走拒单退避时长, 也绝不改写 _order_error_count 为 threshold-1。
    if (_trading_state.errorOrigin() == TradingState::ERR_ORIGIN_ORDER_RATE)
        return;

    // 读侧时钟与写入侧一致: 回测恒用 _exchange_time_ms 纯回放域; 实盘 _exchange_time_ms>0 ? _exchange_time_ms : wallNowMs(), 同域非负差值
    const uint64_t now_clock = (_is_backtest || _exchange_time_ms.load(std::memory_order_acquire) > 0)
                                   ? _exchange_time_ms.load(std::memory_order_acquire)
                                   : futu::wallNowMs();
    const uint64_t since_clock = _quoting_paused_since.load(std::memory_order_acquire);
    const int64_t diff_ms = static_cast<int64_t>(now_clock) - static_cast<int64_t>(since_clock);
    const uint64_t paused_ms = diff_ms > 0 ? static_cast<uint64_t>(diff_ms) : 0ULL;

    // CORE-03-4: 退避指数改用连续熔断轮数 _error_pause_streak (每次新进入 ERROR 才 +1),
    // 不再用累计 _order_error_count (>=5 恒 60s 且试探期立刻连撞)。
    // streak=1 -> 10s, 2 -> 20s, 3 -> 40s, 4 -> 80s(封顶60s) ... (基准 10s 与原实现一致)。
    const uint32_t streak = _error_pause_streak.load(std::memory_order_acquire);
    const uint32_t shift = (streak > 0) ? std::min<uint32_t>(streak - 1, 4u) : 0u;
    const uint64_t exp_wait = 10000ULL << shift;
    const uint64_t wait_threshold = (exp_wait > 60000ULL) ? 60000ULL : exp_wait;

    if (paused_ms > wait_threshold) {
        if (_trading_state.tryResumeFrom(QuotingPhase::ERROR)) {
            _quoting_paused_since = 0;
            // 试探期不再裸恢复: 将 _order_error_count 置为 threshold-1 (threshold<2 置 0),
            // 试探期再被拒 1 笔即立即重进 ERROR 并递增 _error_pause_streak。
            const uint32_t threshold = _config.order_control.order_error_threshold > 0
                                           ? _config.order_control.order_error_threshold : 10u;
            const uint32_t probe_count = (threshold >= 2) ? (threshold - 1) : 0u;
            _order_error_count.store(probe_count, std::memory_order_release);
            WTSLogger::info("UftFutuMmStrategy[{}] Quoting auto-resumed after {}ms (streak={}, probing, count={})",
                            id(),
                            paused_ms,
                            streak,
                            probe_count);
        }
    }
}

void UftFutuMmStrategy::maybeDecayErrorQuotingState()
{
    if (_trading_state.qphase.load(std::memory_order_acquire) != QuotingPhase::NORMAL)
        return;
    if (_error_pause_streak.load(std::memory_order_acquire) == 0 &&
        _order_error_count.load(std::memory_order_acquire) == 0)
        return;

    const uint64_t last_err = _last_order_error_steady_ms.load(std::memory_order_acquire);
    // 回测装配回放衰减模式: 30s 无错衰减与写入侧 (FutuRuntimeOps onEntrust 拒单) 统一使用 _exchange_time_ms 纯回放域
    const uint64_t now_s = _error_decay_replay_clock ? _exchange_time_ms.load(std::memory_order_acquire) : futu::steadyNowMs();
    if (last_err == 0) {
        _last_order_error_steady_ms.store(now_s, std::memory_order_release);
        return;
    }
    if (now_s >= last_err && now_s - last_err >= 30000ULL) {
        const uint32_t old_streak = _error_pause_streak.exchange(0, std::memory_order_acq_rel);
        _order_error_count.store(0, std::memory_order_release);
        _last_order_error_steady_ms.store(0, std::memory_order_release);
        if (old_streak > 0)
            WTSLogger::info("UftFutuMmStrategy[{}] error pause streak ({}) decayed to 0 after 30s error-free NORMAL quoting",
                            id(), old_streak);
    }
}

void UftFutuMmStrategy::handleMarketDataUpdate(const char* stdCode, WTSTickData* tick, double mid)
{
    if (!stdCode || !tick || !_portfolio)
        return;
    if (mid > 0) {
        // 报告遗留一-5: 首拍 markToMarket 触发 daily_pnl 重算前先播种 tick 自带 preclose 日锚,
        // 消除 _portfolio->onTick 尚未执行导致 cs->preclose=0 而提前永久锁存「日锚缺失」一次性告警的顺序问题。
        // seedDayAnchor 仅在 cs->preclose<=0 且值>0 时写入 (不覆盖外部 replayer.preClose/已缓存值, 绝不拿 pre_settle 顶替);
        // 数据源真无 preclose 时原一次性告警与 hasInvalidCloseBasis 抑制链保持不变。
        if (tick->preclose() > 0)
            _portfolio->seedDayAnchor(stdCode, tick->preclose());
        _portfolio->markToMarket(stdCode, mid);
        // V8-R4: _last_mid 写入删除 -- Coordinator 在 processTick 组合更新段
        // 以 tc.mid 写同一时点的 mid (单一属主, 时序等价)

        if (_price_stale) {
            _price_stale = false;
            WTSLogger::info("UftFutuMmStrategy[{}] Price recovered (first tick after channel ready)", id());
        }
    }

    if (_correlation_manager && (!_coordinator || _coordinator->backlogLevel() < 1)) {
        _correlation_manager->onTick(tick);

        if (_portfolio) {
            const std::string& anchor = _config.anchor_code;
            if (stdCode != anchor) {
                double beta = _correlation_manager->getHedgeRatio(stdCode, anchor);
                auto stats = _correlation_manager->getCorrelation(stdCode, anchor);

                // v7.6: 裸指针直写收编为 portfolio 锁内方法 (逻辑原样内聚)
                _portfolio->smoothUpdateHedgeRatio(stdCode, beta, stats.sample_count);
            }
        }
    }
    // 12-06 U3.5: 积压降级 L1 跳过相关性/对冲平滑更新 (非必要 stage)
}

void UftFutuMmStrategy::updateBacklogGauge()
{
    // 报告遗留一-4: 回测为同步回放, 无实时行情队列积压概念; 原「真实墙钟 - 回放时间」差随 CPU 速度漂移,
    // 会随机触发 backlog L1/L2 降级跳过 STP 校准/相关性/统计, 破坏回测可复现性。回测恒保持 backlog=0 (level 0)。
    if (_is_backtest) {
        _backlog_offset_min_ms = std::numeric_limits<int64_t>::max();
        if (_coordinator && _coordinator->backlogLevel() != 0)
            _coordinator->setBacklog(0);
        return;
    }

    int64_t wall_ms = static_cast<int64_t>(TimeUtils::getLocalTimeNow());
    int64_t offset = wall_ms - static_cast<int64_t>(_exchange_time_ms.load(std::memory_order_relaxed));
    if (offset < _backlog_offset_min_ms)
        _backlog_offset_min_ms = offset;
    uint64_t backlog = static_cast<uint64_t>(std::max<int64_t>(0, offset - _backlog_offset_min_ms));
    if (_coordinator) {
        int prev_level = _coordinator->backlogLevel();
        int level = _coordinator->setBacklog(backlog);
        if (level != prev_level)
            WTSLogger::warn("UftFutuMmStrategy[{}] backlog degradation level {} -> {} (backlog={}ms)",
                            id(),
                            prev_level,
                            level,
                            backlog);
    }
}

void UftFutuMmStrategy::handleLeadLagPush(const char* stdCode, WTSTickData* tick, double mid)
{
    if (_config.anchor_code.empty() || mid <= 0 || !stdCode || !tick)
        return;

    // LeadLag 调试: 确认 push 是否到达
    static uint64_t ll_dbg_counter = 0;
    if (ll_dbg_counter++ % 10000 == 0) {
        WTSLogger::debug("[LEADLAG_DBG] stdCode={} anchor={} mid={:.2f} aggregators={}",
                         stdCode,
                         _config.anchor_code,
                         mid,
                         _signal_aggregators.size());
    }

    if (stdCode != _config.anchor_code)
        return;

    // CORE-11/T: 不按 volume 归零; 走 T 显式包装 (内部将 actiontime 转线性 ms 给 updateLeadContract)
    if (!tick)
        return;
    const uint32_t actiontime = tick->actiontime();
    for (auto& [code, aggregator] : _signal_aggregators) {
        if (code != _config.anchor_code && aggregator) {
            aggregator->updateLeadContractActionTime(_config.anchor_code, mid, actiontime);
        }
    }
}

void UftFutuMmStrategy::drainTdSpiLogs()
{
    uint64_t dropped = (_tdspi_logs_dropped.load(std::memory_order_relaxed) != 0)
                           ? _tdspi_logs_dropped.exchange(0, std::memory_order_relaxed)
                           : 0;
    if (dropped > 0)
        WTSLogger::warn("TdSpi log queue full: {} entries dropped (deferred debug logs)", dropped);
    _tdspi_log_queue.popAll([](const TdSpiLogEvent& e) {
        if (e.level == 0)
            WTSLogger::debug("UftFutuMmStrategy TRADE(deferred): {} {} {:.0f}@{:.1f} | Delta: {:.0f} {}",
                             e.code.c_str(), e.action.c_str(), e.vol, e.price, e.delta, e.effect.c_str());
        else
            WTSLogger::info("UftFutuMmStrategy TRADE(deferred): {} {} {:.0f}@{:.1f} | Delta: {:.0f} {}",
                            e.code.c_str(), e.action.c_str(), e.vol, e.price, e.delta, e.effect.c_str());
    });
}

void UftFutuMmStrategy::handleCoordinatorTick(IUftStraCtx* ctx, const char* stdCode, WTSTickData* tick, uint64_t now_ms)
{
    if (_startup_aborted.load(std::memory_order_acquire) || _shutting_down.load(std::memory_order_acquire))
        return;
    drainTdSpiLogs();  // C11: drain deferred TdSpi logs (moved from fill path to tick path)

    // CORE-07: onChannelReady 中同步返回 false 的 zombie 撤单重试 —— tracker/quoter 槽位均保留,
    // 直到真实撤成终态回报清账 (或在 tracker/槽位中消失) 才移出重撤表, 绝不制造孤儿活单。
    if (!_channel_cancel_resweep_ids.empty() && _order_tracker && ctx) {
        // 回测: zombie 撤单重扫 1s 节流与 onChannelReady 写入侧统一使用 _exchange_time_ms 纯回放域
        const uint64_t now_s = _is_backtest ? _exchange_time_ms.load(std::memory_order_acquire) : futu::steadyNowMs();
        if (now_s < _last_cancel_resweep_steady_ms || now_s - _last_cancel_resweep_steady_ms >= 1000ULL) {
            _last_cancel_resweep_steady_ms = now_s;
            size_t keep_n = 0;
            for (size_t r = 0; r < _channel_cancel_resweep_ids.size(); ++r) {
                const uint32_t oid = _channel_cancel_resweep_ids[r];
                UnifiedOrderInfo oi;
                if (!_order_tracker->getOrderInfoCopy(oid, oi) || !oi.isActive())
                    continue; // 已终结 (tracker 已 untrack), 移出重撤表
                bool in_slot = false;
                for (auto& kv : _quoters) {
                    if (kv.second && kv.second->isMyOrder(oid)) {
                        in_slot = true;
                        break;
                    }
                }
                if (!in_slot)
                    continue;
                const bool ok = orderApiCall([&] { return ctx->stra_cancel(oid); });
                if (_risk_monitor)
                    _risk_monitor->recordCancelRequest(); // 请求尝试 (含 false) 均计入撤单请求压力
                if (ok) {
                    // ok=true 移出即时重撤表; 槽位/tracker 仍保留等真实撤成终态
                } else {
                    _channel_cancel_resweep_ids[keep_n++] = oid; // false 保留 1s 后再试
                }
            }
            _channel_cancel_resweep_ids.resize(keep_n);
        }
    }

    if (!_coordinator || _price_stale) {
        // Fallback: no coordinator (or stale price), trigger fail-safe
        if (!_coordinator) {
            WTSLogger::error("UftFutuMmStrategy[{}] Coordinator is null, triggering FAIL-SAFE!", id());
            _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
        }
        // B-4: _price_stale=true（通道恢复后尚未收到有效 mid tick）同样撤掉全部 MM 存量报价；
        // cancelAll 幂等去重，只撤本 Quoter 的 MM 主报价与 scout，绝不触碰 Router/closeout 平仓逃生单。
        for (auto& [code, quoter] : _quoters) {
            if (quoter)
                quoter->cancelAll(ctx);
        }
        return;
    }

    auto result = _coordinator->processTick(ctx, stdCode, tick, now_ms, _tsc_tick0);

    // 记录报价到绩效分析器
    if (result.quote_placed && _perf_analyzer) {
        double qmid = _coordinator ? _coordinator->getLastMid(stdCode) : 0.0;
        _perf_analyzer->recordQuote(stdCode,
                                    qmid,
                                    qmid,
                                    0,
                                    0,
                                    ctx->stra_get_date() * 1000000ULL + ctx->stra_get_time() * 100ULL +
                                        ctx->stra_get_secs());
    }

    // === Closeout 驱动 (已拆分至 CloseoutOrchestrator, 架构重构 C3) ===
    _closeout_orch.onTick(ctx, tick, now_ms);  // 19.34/19.35: 触发态成员 + 时钟参数下发
}

//============================================================
// on_tick 主控 (P2-1a: 从 285 行 → ~35 行)
//============================================================

void UftFutuMmStrategy::on_tick(IUftStraCtx* ctx, const char* stdCode, WTSTickData* tick)
{
    if (_shutting_down.load(std::memory_order_acquire)) {
        if (_performance_monitor)
            _performance_monitor->recordEarlyExit(0);
        return;
    }
    // 2026-12-22: 心跳记录 (~ns 原子写, 与 timer 读侧同为 futu::wallNowMs epoch ms 域)
    _last_tick_wall_ms.store(futu::wallNowMs(), std::memory_order_release);
    const uint64_t lock_enter_ns = (_performance_monitor != nullptr) ? futu::steadyNowNs() : 0;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire)) {
        if (_performance_monitor)
            _performance_monitor->recordEarlyExit(0);
        return;
    }

    struct OnTickFullGuard
    {
        PerformanceMonitor* pm;
        uint64_t t0_ns;
        ~OnTickFullGuard()
        {
            if (pm)
                pm->recordOnTickFull(futu::steadyNowNs() - t0_ns);
        }
    } tick_full_guard{_performance_monitor.get(), lock_enter_ns};
    if (_performance_monitor && lock_enter_ns != 0)
        _performance_monitor->recordCbLockWait(futu::steadyNowNs() - lock_enter_ns);

    // D1-03/B4-03: 启动失败/半装配状态在 handleCoordinatorTick 前早退, 绝不发出任何委托
    if (_startup_aborted.load(std::memory_order_acquire)) {
        if (_performance_monitor)
            _performance_monitor->recordEarlyExit(0);
        return;
    }

    // UI tick 到达时间戳放在早退分支之前
    uint64_t uiNowS = 0;
    if (_ui_bridge.isEnabled() && tick && stdCode)
    {
        uiNowS = FutuUiBridge::steadyMsNow();
        const uint64_t nowW = FutuUiBridge::wallMsNow();
        _ui_last_tick_steady_ms.store(uiNowS, std::memory_order_relaxed);
        for (size_t i = 0; i < _contract_infos.size() && i < UI_MAX_CONTRACTS; ++i)
        {
            if (std::strcmp(_contract_infos[i].code.c_str(), stdCode) == 0)
            {
                _ui_last_tick_wall_ms[i] = nowW;
                break;
            }
        }
    }

    drainPendingCommands(ctx, true);  // V8-R6/WS-E Md 检查点: Session 域
    // ArbEmergency (Channel/紧急域) 也在 tick 回调内、主处理前消费: 同步回测无 timer 时也能立即执行止损动作;
    // live 下另由 timer ≤200ms 兜底与 Td 检查点消费, 所有执行都在 _cb_mtx 域串行。
    drainPendingCommands(ctx, false);

    if (_startup_aborted.load(std::memory_order_acquire) || _shutting_down.load(std::memory_order_acquire)) {
        if (_performance_monitor)
            _performance_monitor->recordEarlyExit(0);
        return;
    }

    // 热参命令检查点：仅一次原子 load
    if (_ui_bridge.hasPendingParamCmds())
        drainLiveHotParamsLocked();

    if (!_channel_ready || !tick) {
        if (_performance_monitor)
            _performance_monitor->recordEarlyExit(!tick ? 0u : 1u);

        // §4.6: _channel_ready=false 早退前也允许一次节流快照发布 (带未 ready 真实状态, 1s 节流防每 tick 重活),
        // 消除前端在行情有 tick 但通道未就绪时误报 persisted_version 落盘滞后红警。
        if (_ui_bridge.isEnabled()) {
            publishUiSnapshotIfDue(ctx, uiNowS != 0 ? uiNowS : FutuUiBridge::steadyMsNow());
        }

        if (!_channel_ready && _channel_lost_since_ms > 0) {
            uint64_t wall = TimeUtils::getLocalTimeNow();
            uint64_t dark = wall - _channel_lost_since_ms;
            uint64_t& last_warn = _last_channel_dark_warn_ms;
            if (dark >= 30000 && (last_warn == 0 || wall - last_warn >= 300000)) {
                last_warn = wall;
                WTSLogger::warn(
                    "[CHANNEL] trading channel not ready for {}s — pipeline dark (no quoting/risk/recovery). "
                    "If >5min, check settlement-confirm stuck in TraderCTP (framework-level)",
                    dark / 1000);
            }
        }
        return;
    }

    _tsc_tick0 = (_performance_monitor && TscClock::calibrated()) ? TscClock::now() : 0;

    // 1. 报价暂停恢复 (ERROR → NORMAL with exponential backoff by _error_pause_streak)
    handleQuotingAutoResume();
    maybeDecayErrorQuotingState();
    syncArbManagerWithHaltRecovery();

    // 2. v7.1 主时钟: 全策略决策逻辑统一用 replay 时间 (tick actiondate/actiontime)
    {
        _exchange_time_ms = futu::replayMsFromTick(tick);
        if (_coordinator)
            _coordinator->setExchangeTime(_exchange_time_ms);
        if (_order_router)
            _order_router->setNowMs(_exchange_time_ms);
        if (_spread_arb_manager)
            _spread_arb_manager->setNowMs(_exchange_time_ms);
        if (_async_arb)
            _async_arb->setReplayNowUs(_exchange_time_ms * 1000ULL);
    }
    uint64_t now_ms = _exchange_time_ms;

    // 12-06 U3.5: 积压检测 offset 最小滤波 (回测同步回放恒不触发降级, 抽取至 updateBacklogGauge)
    updateBacklogGauge();
    if (_risk_monitor)
        _risk_monitor->setCurrentTime(now_ms);

    // 3. 行情数据更新 (markToMarket + correlation + hedge_ratio)
    const double bid0 = tick->bidprice(0);
    const double ask0 = tick->askprice(0);
    double mid = (bid0 > 0 && ask0 > 0) ? (bid0 + ask0) / 2.0 : 0.0;
    handleMarketDataUpdate(stdCode, tick, mid);

    // 3.5 PerformanceAnalyzer tick 更新
    if (_perf_analyzer && mid > 0 && (!_coordinator || _coordinator->backlogLevel() < 2))
        _perf_analyzer->onTickUpdate(stdCode, mid, _exchange_time_ms);

    // 4. LeadLag 跨合约推送
    handleLeadLagPush(stdCode, tick, mid);

    // 5. Coordinator 主处理 + closeout 驱动 (内部亦检查 _startup_aborted)
    handleCoordinatorTick(ctx, stdCode, tick, now_ms);

    // 6. 跨期价差套利 (启动失败态绝不触发套利发单)
    if (!_startup_aborted.load(std::memory_order_acquire) &&
        _spread_arb_manager && _config.modules.use_spread_arbitrage && _trading_state.phase != MmPhase::CLOSEOUT &&
        !(_coordinator && _coordinator->isSectionBreakActive())) {
        _arb_bridge.onTick(ctx, stdCode, tick, now_ms);
    } else {
        // B-1: 外层跳过窗口绝不冻结套利队列 —— 每拍清排并释放 in_flight，防恢复窗口重放陈旧开仓单。
        _arb_bridge.drainQueueOnly(ctx, now_ms);
    }

    _tick_count++;

    // MonitorBridge: 节流投递
    _mon_bridge.maybeFlush(ctx);

    // FutuUiBridge: 1Hz 节流快照
    if (_ui_bridge.isEnabled() && uiNowS != 0) {
        publishUiSnapshotIfDue(ctx, uiNowS);
    }
}

void UftFutuMmStrategy::publishUiSnapshotIfDue(wtp::IUftStraCtx* ctx, uint64_t nowSteadyMs)
{
    if (!_ui_bridge.isEnabled() || !_portfolio)
        return;
    const uint64_t nowS = nowSteadyMs;
    const uint64_t nextPub = _ui_next_pub_ms.load(std::memory_order_relaxed);
    if (nowS < nextPub)
        return;
    _ui_next_pub_ms.store(nowS + _config.ui.interval_ms, std::memory_order_relaxed);

    FutuUiSnapshotData s;
    s.wall_ms = FutuUiBridge::wallMsNow();
    s.tdate = ctx ? ctx->stra_get_date() : 0;
    std::snprintf(s.sid, sizeof(s.sid), "%s", id());
    std::snprintf(s.anchor_code, sizeof(s.anchor_code), "%s", _config.anchor_code.c_str());

    s.phase = static_cast<int>(_trading_state.phase.load(std::memory_order_acquire));
    s.qphase = static_cast<int>(_trading_state.qphase.load(std::memory_order_acquire));
    if (_risk_monitor) {
        s.halted = _risk_monitor->isTradingHalted() ? 1 : 0;
        s.halt_category = static_cast<int>(_risk_monitor->getHaltCategory());
        s.closeout_sub = static_cast<int>(_risk_monitor->getCloseoutSub());
    }
    s.close_basis_valid = !_portfolio->hasInvalidCloseBasis() ? 1 : 0;
    s.cost_basis_stale = _portfolio->hasStaleCostBasis() ? 1 : 0;
    s.backlog_level = _coordinator ? _coordinator->backlogLevel() : 0;

    const auto agg = _portfolio->getAggregates();
    s.daily_pnl = agg.total_pnl;
    s.unrealized_pnl = agg.unrealized_pnl;
    s.total_delta = agg.total_delta;
    s.net_delta = agg.net_delta;
    s.gross_exposure = agg.gross_exposure;
    const auto& pp = _portfolio->getParams();
    s.max_loss = pp.max_loss;
    s.max_delta_soft = pp.portfolio_max_delta;
    s.tick_count = _tick_count;

    auto snapList = _portfolio->getAllContractsSnapshot();
    std::vector<std::string> codes;
    std::vector<std::pair<const char*, const char*>> tags;
    codes.reserve(snapList.size());
    for (const auto& cs : snapList) codes.push_back(cs.code);
    _hot_mgr.getQuotingSourceTagsBatch(codes, _per_contract_quotes, tags); // 单次批量快照 + 字面量指针，零重复构 map

    uint32_t n = 0;
    for (const auto& cs : snapList) {
        if (n >= UI_MAX_CONTRACTS) break;
        FutuUiContractItem& c = s.contracts[n];
        std::snprintf(c.code, sizeof(c.code), "%s", cs.code.c_str());
        c.last_price = cs.last_price;
        c.bid1 = cs.bid1;
        c.ask1 = cs.ask1;
        c.preclose = cs.preclose;
        c.multiplier = cs.multiplier;
        c.tick_size = cs.tick_size;
        c.position = cs.position;
        c.shadow_net = cs.shadow_net;
        c.pos_bod = cs.pos_bod;
        c.max_position = cs.max_position;
        c.daily_pnl = cs.daily_pnl;
        c.realized_pnl = cs.realized_pnl;
        c.unrealized_pnl = cs.unrealized_pnl;
        c.close_basis_ok = (cs.close_basis_anchor_valid && cs.preclose > 0) ? 1 : 0;
        c.shadow_stale = cs.shadow_stale ? 1 : 0;
        c.is_active = cs.is_active ? 1 : 0;

        auto qit = _quoters.find(cs.code);
        if (qit != _quoters.end() && qit->second) {
            c.base_spread = qit->second->config().base_spread;
            c.base_qty = qit->second->config().base_qty;
        } else {
            c.base_spread = _config.quoting.base_spread;
            c.base_qty = _config.quoting.base_qty;
        }
        if (n < tags.size()) {
            std::snprintf(c.bs_src, sizeof(c.bs_src), "%s", tags[n].first);
            std::snprintf(c.bq_src, sizeof(c.bq_src), "%s", tags[n].second);
        }

        for (size_t k = 0; k < _contract_infos.size() && k < UI_MAX_CONTRACTS; ++k) {
            if (_contract_infos[k].code == cs.code) {
                c.last_tick_wall_ms = _ui_last_tick_wall_ms[k];
                if (c.max_position <= 0) c.max_position = _contract_infos[k].max_position;
                if (c.tick_size <= 0) c.tick_size = _contract_infos[k].tick_size;
                if (c.multiplier <= 0) c.multiplier = _contract_infos[k].multiplier;
                break;
            }
        }
        n++;
    }
    s.contract_count = n;
    _ui_bridge.publishSnapshot(s);
    _ui_last_pub_steady_ms.store(nowS, std::memory_order_release); // 仅实际成功发布处更新, 供快照防冻结兜底
    publishParamStateToBridge(false); // 内部仅 version/persisted_version/can_undo 变化才写槽，稳态零成本（顺带把落盘进度同步到 UI）
}

void UftFutuMmStrategy::on_order_queue(IUftStraCtx* ctx, const char* stdCode, WTSOrdQueData* newOrdQue)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire) || !stdCode)
        return;
    auto it = _market_data.find(stdCode);
    if (it != _market_data.end())
        it->second->onOrderQueue(newOrdQue);
}

void UftFutuMmStrategy::on_order_detail(IUftStraCtx* ctx, const char* stdCode, WTSOrdDtlData* newOrdDtl)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire) || !stdCode)
        return;
    auto it = _market_data.find(stdCode);
    if (it != _market_data.end())
        it->second->onOrderDetail(newOrdDtl);
}

void UftFutuMmStrategy::on_transaction(IUftStraCtx* ctx, const char* stdCode, WTSTransData* newTrans)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire) || !newTrans || !stdCode)
        return;

    // 更新 MarketDataContext (canonical 方向分类在其内部完成); fills 计数在 on_trade 权威路径
    auto md_it = _market_data.find(stdCode);
    if (md_it != _market_data.end())
        md_it->second->onTransaction(newTrans);
}

void UftFutuMmStrategy::on_trade(
    IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    drainPendingCommands(ctx, false); // Td 检查点: Channel 域
    if (_startup_aborted.load(std::memory_order_acquire))
        return;
    FutuRuntimeOps::processTradeFill(*this, ctx, localid, stdCode, isLong, offset, vol, price);
    if (_performance_monitor)
        _performance_monitor->recordFillReceived();
}

void UftFutuMmStrategy::on_order(IUftStraCtx* ctx,
                                 uint32_t localid,
                                 const char* stdCode,
                                 bool isLong,
                                 uint32_t offset,
                                 double totalQty,
                                 double leftQty,
                                 double price,
                                 bool isCanceled)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    drainPendingCommands(ctx, false); // Td 检查点: Channel 域
    FutuRuntimeOps::onOrderEvent(*this, ctx, localid, stdCode, isLong, offset, totalQty, leftQty, price, isCanceled);
}

void UftFutuMmStrategy::on_position(
    IUftStraCtx* ctx, const char* stdCode, bool isLong, double prevol, double preavail, double newvol, double newavail)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire) || !ctx || !stdCode || !_portfolio)
        return;

    // 框架本地持仓同步缓存口径 (保留原语义, 不改持仓匹配/归属过滤)
    double local_pos = prevol;
    WTSLogger::debug("UftFutuMmStrategy[{}] Local position update: {} {}={}",
                     id(),
                     stdCode,
                     isLong ? "long" : "short",
                     std::abs(local_pos));

    double local_net = ctx->stra_get_local_position(stdCode);
    double current = _portfolio->getPosition(stdCode);
    if (std::abs(current - local_net) > 0.01) {
        WTSLogger::info(
            "UftFutuMmStrategy[{}] Position sync: {} portfolio={} -> local_net={}", id(), stdCode, current, local_net);
        _portfolio->onPositionUpdate(stdCode, local_net);
        _portfolio_ctx_dirty = true;
    }
}

void UftFutuMmStrategy::on_channel_ready(IUftStraCtx* ctx)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    postCommand(PendingCommand::Type::ChannelReady, 0);
    drainPendingCommands(ctx, false);
}

void UftFutuMmStrategy::on_channel_lost(IUftStraCtx* ctx)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    postCommand(PendingCommand::Type::ChannelLost, 0);
    drainPendingCommands(ctx, false);
}

void UftFutuMmStrategy::finalizeOrder(uint32_t localid)
{
    FutuRuntimeOps::finalizeOrder(*this, localid);
}

//==========================================================================
// V8-R6/WS-E: 罕见重操作命令通道
//==========================================================================

void UftFutuMmStrategy::postCommand(PendingCommand::Type type, uint32_t uTDate, double alert_value, const std::string& reason)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> _g(_cmd_mtx);
        _pending_cmds.push_back({type, uTDate, alert_value, reason});
    }
    _cmd_has_pending.store(true, std::memory_order_release);
}

void UftFutuMmStrategy::drainPendingCommands(wtp::IUftStraCtx* ctx, bool session_domain)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    auto isSessionCmd = [](PendingCommand::Type t) {
        return t == PendingCommand::Type::SessionBegin || t == PendingCommand::Type::SessionEnd;
    };
    // 快速路径: 无待处理命令时一次 acquire load 即返回
    if (!_cmd_has_pending.load(std::memory_order_acquire))
        return;
    // 单飞 claim: 他线程执行中 => 由其后同域检查点或 timer ≤200ms 兜底
    if (_cmd_executing.exchange(1, std::memory_order_acq_rel) != 0)
        return;
    struct ExecGuard
    {
        std::atomic<uint8_t>& f;
        ~ExecGuard() { f.store(0, std::memory_order_release); }
    } _exec_guard{_cmd_executing};

    for (;;) {
        if (_shutting_down.load(std::memory_order_acquire))
            break;
        std::vector<PendingCommand> batch;
        {
            std::lock_guard<std::mutex> _g(_cmd_mtx);
            std::vector<PendingCommand> remain;
            remain.reserve(_pending_cmds.size());
            for (const auto& c : _pending_cmds) {
                // ArbEmergency 不在 isSessionCmd 中 -> 归 Channel/紧急域 (session_domain=false)
                if (isSessionCmd(c.type) == session_domain)
                    batch.push_back(c);
                else
                    remain.push_back(c);
            }
            _pending_cmds.swap(remain);
        }
        if (batch.empty())
            break;
        for (const auto& cmd : batch) {
            switch (cmd.type) {
            case PendingCommand::Type::ChannelReady:
                FutuRuntimeOps::onChannelReady(*this, ctx);
                break;
            case PendingCommand::Type::ChannelLost:
                FutuRuntimeOps::onChannelLost(*this, ctx);
                break;
            case PendingCommand::Type::SessionBegin:
                FutuRuntimeOps::onSessionBegin(*this, ctx, cmd.uTDate);
                break;
            case PendingCommand::Type::SessionEnd:
                FutuRuntimeOps::onSessionEnd(*this, ctx, cmd.uTDate);
                break;
            case PendingCommand::Type::ArbEmergency:
                executeArbEmergencyLocked(cmd.alert_value, cmd.reason, ctx);
                break;
            }
        }
    }
    {
        std::lock_guard<std::mutex> _g(_cmd_mtx);
        _cmd_has_pending.store(!_pending_cmds.empty(), std::memory_order_release);
    }
}

void UftFutuMmStrategy::on_entrust(uint32_t localid, bool bSuccess, const char* message)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    // on_entrust 无 ctx 入参 (框架契约), 复用 on_init 缓存的主 ctx
    if (_main_ctx)
        drainPendingCommands(_main_ctx, false); // Td 检查点: Channel 域
    FutuRuntimeOps::onEntrust(*this, _main_ctx, localid, bSuccess, message);
}

void UftFutuMmStrategy::on_cancel_reject(uint32_t localid, WTSCancelRejectType type)
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    // UftStraContext::on_cancel_reject 直接同步调用策略此方法 (不持 _cb_mtx), 必须自行加锁;
    // 只转框架枚举给 coordinator, 策略层绝不解析柜台错误码或 message 文本。
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    if (_coordinator)
        _coordinator->handleCancelReject(localid, type);
}

//==========================================================================
// 参数热更新回调
//==========================================================================

void UftFutuMmStrategy::on_params_updated()
{
    if (_shutting_down.load(std::memory_order_acquire))
        return;
    FUTU_CB_LOCK_GUARD();
    if (_shutting_down.load(std::memory_order_acquire) || _startup_aborted.load(std::memory_order_acquire))
        return;
    if (_hot_mgr.isLiveMode())
        _hot_mgr.applyLiveStateNow(id());
}

void UftFutuMmStrategy::publishParamStateToBridge(bool force)
{
    if (!_ui_bridge.isEnabled() || !_hot_mgr.isLiveMode())
        return;
    FutuUiParamStatePOD ps;
    const bool controlOn = _config.hotparam.controlEnabled && !_config.hotparam.controlToken.empty();
    _hot_mgr.buildParamStatePOD(ps, controlOn);
    _ui_bridge.publishParamState(ps, force);
}

void UftFutuMmStrategy::drainLiveHotParamsLocked()
{
    if (!_hot_mgr.isLiveMode() || !_ui_bridge.isEnabled())
        return;

    // CORE-13-6 (H 交接): 单批最多 16 条 (防单批 32 条连续 executeLiveCommand 长时间占 _cb_mtx);
    // 先执行收集 ack -> 先 publishParamState(force=true) -> 再逐条 pushParamAck -> 最后 wakeIo(),
    // 消除前端先收 ack 后拉读到旧 param_state version 的竞态。
    static constexpr uint32_t kMaxDrainPerRound = 16;
    HotLiveCommand cmds[8];
    std::vector<HotLiveAck> acks;
    acks.reserve(kMaxDrainPerRound);
    uint32_t totalHandled = 0;
    while (totalHandled < kMaxDrainPerRound)
    {
        const uint32_t want = std::min<uint32_t>(8u, kMaxDrainPerRound - totalHandled);
        const uint32_t n = _ui_bridge.popParamCmds(cmds, want);
        if (n == 0)
            break;
        for (uint32_t i = 0; i < n; ++i)
        {
            HotLiveAck ack;
            _hot_mgr.executeLiveCommand(cmds[i], ack); // 内部已刷组件并完成回读校验
            acks.push_back(ack);
        }
        totalHandled += n;
        if (totalHandled >= kMaxDrainPerRound || !_ui_bridge.hasPendingParamCmds())
            break;
    }
    if (totalHandled > 0)
    {
        // 1. 先把新 param_state (version/persisted_version) 写入桥 SeqLock 槽
        publishParamStateToBridge(true);
        // 2. 再逐条投递回执
        for (const auto& ack : acks)
            _ui_bridge.pushParamAck(ack);
        // 3. 最后显式唤醒 IO 线程
        _ui_bridge.wakeIo();

        WTSLogger::info("UftFutuMmStrategy[{}] [HOTPARAM-LIVE] drained {} command(s), version={} persisted={}",
                        id(), totalHandled, _hot_mgr.liveVersion(), _hot_mgr.persistedVersion());
    }
}

} // namespace futu

//==========================================================================
// 策略工厂导出
//==========================================================================

#include "../../Includes/UftStrategyDefs.h"

class FutuStrategyFact : public IUftStrategyFact
{
public:
    FutuStrategyFact() {}
    virtual ~FutuStrategyFact() {}

    virtual const char* getName() override { return "FutuStraFact"; }

    virtual void enumStrategy(FuncEnumUftStrategyCallback cb) override { cb(getName(), "FutuMM", true); }

    virtual UftStrategy* createStrategy(const char* name, const char* id) override
    {
        if (strcmp(name, "FutuMM") == 0)
            return new futu::UftFutuMmStrategy(id);
        return nullptr;
    }

    virtual bool deleteStrategy(UftStrategy* stra) override
    {
        delete stra;
        return true;
    }
};

extern "C" {
EXPORT_FLAG IUftStrategyFact* createStrategyFact()
{
    return new FutuStrategyFact();
}

EXPORT_FLAG void deleteStrategyFact(IUftStrategyFact*& fact)
{
    if (fact) {
        delete fact;
        fact = nullptr;
    }
}
}
