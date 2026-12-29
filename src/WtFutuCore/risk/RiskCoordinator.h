/*!
 * \file RiskCoordinator.h
 * \brief 风控协调器 (从 StrategyCoordinator 拆分, P1.3 Step 2a/2b)
 *
 * 职责: 承载从 coordinator 错位归属迁出的风控逻辑 (复核§3.2)。
 * Step 2a: checkTakerReduce (taker 减仓)。
 * Step 2b: checkRisk (风控中枢: HALT/PAUSE 相位切换 + forceFlat + arb 禁用;
 *          V10-R10 起 TOXICITY 相位翻转收编至 StrategyCoordinator)。
 */
#pragma once
#include "../../WTSTools/WTSLogger.h"
#include "core/ApplicationDeps.h"  // 19.33: 统一聚合 (成员 _deps 为按值切片)
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <atomic>
#include <functional>
#include <mutex>
#include "risk/RiskLiquidator.h"   // _liquidator 值成员 + clampReduceQty
#include "risk/FutuRiskMonitor.h"  // FutuRiskMonitor / RiskViolation / CloseoutSub / RiskAction
namespace wtp { class IUftStraCtx; }
namespace futu {
struct TickContext;

class RiskCoordinator
{
public:
    /// ORDER_RATE 持续违规窗口是否活跃 (R8-a 持续时长判定用;
    ///   Md 单写者, 读侧一次 load, 无锁)
    bool isRateBreachActive() const { return _rate_breach_since_ms != 0; }

    // 19.33: 依赖统一走 ApplicationDeps 按值切片 (原嵌套 Deps 删除)
    void setDeps(const ApplicationDeps& deps)
    {
        _deps = deps;
        _deps.validate("RiskCoordinator");
        // 方向软禁单源接线: 覆盖 StrategyCoordinator::wireDeps 与裸 RiskCoordinator 单测
        if (_deps.risk_monitor && _deps.trading_state)
            _deps.risk_monitor->setTradingStateForGate(_deps.trading_state);
        // 19.33-cleanup: cfg 消费者契约固化 (checkRisk 配置读取)
        if (!_deps.cfg)
            WTSLogger::error("[DEPS] RiskCoordinator: required dep 'cfg' is null");
        // 19.33: 内部 liquidator 随本 setDeps 一次性接线 (消费 order_router/portfolio 切片;
        // 原 checkRisk HALT 分支的按次 setDeps 已收编删除)
        _liquidator.setDeps(deps);
    }

    /// taker 减仓 (Step 2a). exchange_time_ms = replay 时钟 (0=回退墙钟).
    bool checkTakerReduce(wtp::IUftStraCtx* ctx, uint64_t exchange_time_ms);

    /// 风控中枢检查 (Step 2b). in_cooloff = 调用点预计算的毒性暂停态 (含 resume-hold;
    /// V10-R10 起 TOXICITY 相位翻转已收编至 StrategyCoordinator, 本处仅消费该态做
    /// 自成交校准衰减)。
    bool checkRisk(wtp::IUftStraCtx* ctx, const TickContext& tc, bool in_cooloff);

    /// 任意状态硬闸监控入口 (供 processTick 各早退分支调用, 保证早退期 IRREVERSIBLE 强平收敛与 halt 硬闸升级不中断):
    ///   ① 驱动 IRREVERSIBLE / _pending_force_flat 持续强平收敛 (复用 _drivePersistentForceFlat: 自带 500ms steady
    ///      节流与 isCloseoutActivelyFlattening 让位, 与 checkRisk 同窗口重复调用幂等不超发);
    ///   ② isTradingHalted() 且非 IRREVERSIBLE (REVERSIBLE halt) 时执行 _monitorHardGatesWhileHalted,
    ///      绝不用 isCloseoutActiveForMmPause() 拦截硬闸升级 (closeout 非 IDLE 只拦恢复报价, 不拦强平升级);
    ///   ③ 非 halt 且非 _pending_force_flat 时轻量直接返回。
    void monitorHardGatesAnyState(wtp::IUftStraCtx* ctx, const TickContext& tc);

    /// CORE-12: IRREVERSIBLE 持续强平收敛待完成标志 (持仓全部归零后自动清除)
    bool hasPendingForceFlat() const { return _pending_force_flat; }
    /// 风控 WARN case 已处理计数 (非静默 default, 便于巡检与单测断言)
    uint64_t getWarnActionCount() const { return _warn_action_count; }

    /// 非虚测试接缝: 注入持续强平节流/告警限频用的单调时钟 (默认 steadyNowMs)
    void setMonotonicClockForTest(std::function<uint64_t()> clock_fn);

    /// 回测统一回放时钟源 (报告遗留一-4, 非虚): 仅由装配层在回测模式注入; 优先级低于 setMonotonicClockForTest,
    /// 高于默认 steadyNowMs。使 IRREVERSIBLE 持续强平 500ms 节流 (_drivePersistentForceFlat) 按回放时间推进。
    void setReplayClockSource(std::function<uint64_t()> clock_fn);

private:
    /// CORE-12: halt 期间持续收敛强平 (≥500ms 节流, 交易时段与盘口有效门, closeout 活跃时安全让位)
    uint64_t monotonicNowMs() const;
    void _drivePersistentForceFlat(wtp::IUftStraCtx* ctx, const TickContext& tc, bool force_immediate = false);
    /// 单轮补平: 扣除该合约同方向未终态 RISK_REDUCE 在途量后逐合约 reduceContract
    double _forceFlatPass(wtp::IUftStraCtx* ctx, const char* reason);
    /// §20.9 批 2 / B-10 (2026-12-24): halt 期硬闸监视子集 —— 在 REVERSIBLE halt 未恢复分支与
    ///   monitorHardGatesAnyState 中调用 (closeout 非 IDLE 不再拦截硬闸监视)。持仓硬顶/日亏盯市在 halt 期
    ///   继续评估, 恶化到 IRREVERSIBLE 类别即升级 (升级后 state 立即变为 IRREVERSIBLE, 下次调用首行 return,
    ///   升级动作天然幂等; 强平经 _drivePersistentForceFlat 自带 500ms 节流与 closeout 让位)。
    void _monitorHardGatesWhileHalted(wtp::IUftStraCtx* ctx, const TickContext& tc);

private:
    ApplicationDeps _deps;  // 19.33: 按值切片 (消费点 _deps.xxx 零改动)
    struct CooldownStamp
    {
        uint64_t ts_ms = 0;
        uint64_t cooldown_ms = 0;
    };
    std::unordered_map<std::string, CooldownStamp> _last_taker_reduce; // 2a: taker 冷却戳 + 每次对应冷却时长
    std::unordered_map<std::string, bool> _taker_cover_today_prefer;  // CoverToday 平今/平昨交替游标
    struct ReduceCandidate {
        std::string code;
        double position;
        double max_position;
        double target;
        double qty;
        double price;
        bool is_long;
        double util;
    };
    std::vector<ReduceCandidate> _taker_candidates; // 成员复用消除每拍 malloc
    RiskLiquidator _liquidator;                  // 2b: 统一强平原语 (从 coordinator 迁入)
    uint64_t _last_halt_log_ms = 0;              // 2b: halted 日志限频 (从 coordinator 迁入)
    std::vector<RiskViolation> _violations_buf;  // 2b: 风控违规复用缓冲 (从 coordinator 迁入)
    uint32_t _close_basis_alert_date = 0;        // 2026-12-22: 日亏锚缺失 ERROR 告警的每日去重戳
    uint64_t _rate_breach_since_ms = 0;          // V10-R8-a: ORDER_RATE 持续违规起点 (0=无违规; Md 单写者)
    bool _pending_force_flat = false;            // CORE-12: IRREVERSIBLE 强平持续收敛目标激活
    uint64_t _last_force_flat_attempt_ms = 0;    // steadyNowMs 单调域上次补平时间
    uint64_t _last_ff_session_warn_ms = 0;       // 非交易时段待平告警限频 (steady 域)
    bool _warn_edge_active = false;              // WARN action 边沿/限频跟踪
    uint64_t _last_warn_action_ms = 0;           // WARN action 上次日志 steady ms
    uint64_t _warn_action_count = 0;             // WARN case 触发处理次数 (边沿/限频后实际处理)
    std::function<uint64_t()> _clock_fn;         // 测试单调时钟注入 (受 _clock_mtx 保护)
    std::function<uint64_t()> _replay_clock_fn;  // 回测回放时钟源注入 (受 _clock_mtx 保护; 实盘恒空)
    mutable std::mutex _clock_mtx;

    /// 单元测试受控观测通道 (仅测试二进制定义, 生产零调用)
    friend struct FutuBtClockTestAccess;
};
} // namespace futu
