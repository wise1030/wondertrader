/*!
 * \file CloseoutOrchestrator.h
 * \brief 收盘平仓编排器 (触发决策 + 执行驱动)
 *
 * CORE-02 / CORE-11c / §6.5:
 *   - closeout 状态 (RM CloseoutSub) 与 MM phase 解耦: 白盘 COMPLETED 不再每 tick enterCloseout
 *     永久锁死, 保留独立 _day_closeout_done 防同日白盘重复触发, 到下一有效交易 section
 *     (夜盘有效交易时段 20:00+ 或次日白盘有效交易时段且非 closeout 窗口, 去 15min 窄窗限制)
 *     自动 resetCloseout 并给出 consumeSessionResumeReady(); 次日白盘复位同步清 _day_closeout_done
 *     保证次日 14:55 白盘 closeout 仍可触发;
 *   - 夜盘 closeout COMPLETED 后保持不报价至次日白盘有效交易 section (不在 23:00/23:30 提前恢复);
 *   - FAILED 跨 section 善后: 每个新有效交易 section 最多一次 (开盘 grace 后), 残余已平则经专用
 *     resetCloseoutForNewSection 回 IDLE 并给出 resume_ready, 残余未平则给一次有界重试预算重置。
 *   - 所有发单由 Executor 内交易时段门与纯平仓约束保护。
 */
#pragma once

#include "core/ApplicationDeps.h"
#include "closeout/CloseoutExecutor.h"
#include <atomic>
#include <string>
#include <unordered_set>
#include <memory>
#include <cstdint>
#include "../../Includes/FasterDefs.h"
#include "infra/SpinLockGuard.h"
#include "../../WTSTools/WTSLogger.h"

namespace wtp
{
class IUftStraCtx;
class WTSTickData;
} // namespace wtp

namespace futu
{

class CloseoutExecutor;
class FutuRiskMonitor;
class OrderRouter;
struct TickContext;
struct CloseoutSubInfo;

class CloseoutOrchestrator
{
public:
    void setDeps(const ApplicationDeps& deps)
    {
        _deps = deps;
        _deps.validate("CloseoutOrchestrator");
        if (!_deps.cfg)
            WTSLogger::error("[DEPS] CloseoutOrchestrator: required dep 'cfg' is null");
        // 幂等补齐 executor 依赖接线 (assembler 已接线时同名指针重复 set 无副作用; 不改其 exec config)
        if (_deps.executor) {
            if (_deps.portfolio) _deps.executor->setPortfolio(_deps.portfolio);
            if (_deps.order_router) _deps.executor->setOrderRouter(_deps.order_router);
            if (_deps.risk_monitor) _deps.executor->setRiskMonitor(_deps.risk_monitor);
        }
    }

    bool processTrigger(wtp::IUftStraCtx* ctx, TickContext& tc);

    void onTick(wtp::IUftStraCtx* ctx, wtp::WTSTickData* tick, uint64_t now_ms);
    void onTimer(wtp::IUftStraCtx* ctx, uint64_t now_ms, bool is_trading_session);
    void executeHedge(wtp::IUftStraCtx* ctx);

    void onOrderEvent(
        wtp::IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isCanceled, double leftQty, uint64_t now_ms);

    void finalizeAtSessionEnd(uint64_t now_ms);
    void resetSession();

    //==========================================================================
    // Wave 2 C / S 接线接口 (非虚)
    //==========================================================================

    /// CORE-02: closeout 跨 section 复位完成且当前允许恢复报价 → 返回 true (单次消费自动清 false)。
    /// 供 StrategyCoordinator::processTick 在报价前检查并调 _trading_state->exitToQuoting()。
    bool consumeSessionResumeReady()
    {
        return _session_resume_ready.exchange(false, std::memory_order_acq_rel);
    }

    /// timer 路径主动触发检查 (IDLE 且处于 closeout 窗口时即使无 tick 也可触发); 返回当前是否处于 closeout 窗口。
    bool checkTimerTrigger(wtp::IUftStraCtx* ctx, bool is_trading_session);

    /// 回测统一回放时钟模式 (报告遗留一-4, 非虚): 开启后跨节 grace 计时与 timer 入口时刻使用回放业务时间 (tc.timestamp/_now_ms),
    /// 不读真实 steadyNowMs()/wallNowMs()/wallHhmmNow()。实盘默认 false 保持原逻辑。
    void setReplayClockMode(bool enable) { _replay_clock_mode = enable; }

    /// CORE-12c/§6.5: S 在 onEntrust(localid, false) 且属于 CLOSEOUT 源时调用, 记录真实柜台/引擎拒单 (非本方主动撤)。
    void notifyEntrustFailed(uint32_t localid) { notifyOrderTerminal(localid, true, 0.0); }

    /// S 统一终态通知入口: isReject=true 表示明确拒单 (onEntrust false / 明确拒单); false 为非拒单终态或进度。
    /// leftQty = 剩余未成交手数。内部同步释放 Executor 本地在途计数。
    void notifyOrderTerminal(uint32_t localid, bool isReject, double leftQty = 0.0);

    uint64_t getCloseoutEntrustRejectCount() const { return _closeout_entrust_reject_count.load(std::memory_order_relaxed); }
    bool isDayCloseoutDone() const { return _day_closeout_done; }

private:
    bool processTriggerImpl(wtp::IUftStraCtx* ctx, TickContext& tc);
    bool handleCompletedState(wtp::IUftStraCtx* ctx, TickContext& tc);
    void runExecutorBlock(wtp::IUftStraCtx* ctx, const wtp::WTSTickData* tick, uint64_t now_ms);
    bool hasUnresolvedTargetPosition() const;
    void checkNonTradingFailedFinalForState(bool is_trading_session);
    uint32_t resolveTimerHms(wtp::IUftStraCtx* ctx, uint64_t now_ms) const;
    void resetExecutionTrackingLocked();

    // FAILED 跨 section 善后辅助 (均在 _lock 内调用)
    static std::string computeTradingSectionKey(uint32_t tdate, uint32_t time_hms, uint32_t& out_min_of_day);
    /// 返回 true 表示已完成「残余已平 → FAILED 复位 IDLE」善后, 调用方应 return false; false 则继续正常重试路径
    bool handleFailedCrossSectionCleanup(const TickContext& tc, const std::string& cur_section_key,
                                         uint32_t cur_min_of_day);

    static constexpr uint32_t CLOSEOUT_HEDGE_WAIT_TICKS = 2;

    ApplicationDeps _deps;

    mutable RecursiveSpinLock _lock;

    bool _closeout_hedge_executed = false;
    bool _trigger_active = false;
    bool _closeout_hedge_pending = false;
    uint32_t _closeout_hedge_wait_ticks = 0;
    std::unordered_set<uint32_t> _closeout_pending_ids;
    uint64_t _now_ms = 0; ///< 实盘仅透传/日志 (回测 _replay_clock_mode 下兼作回放时钟基准)
    bool _replay_clock_mode = false; ///< 回测统一回放时钟模式 (仅装配层初始化期设置, 生产实盘恒 false)

    /// 单元测试受控观测通道 (仅测试二进制定义, 生产零调用)
    friend struct FutuBtClockTestAccess;
    double _last_bid1_qty = 0;
    double _last_ask1_qty = 0;

    // CORE-02: 跨 section 复位与独立白盘完成标记
    bool _day_closeout_done = false;
    uint32_t _day_closeout_done_tdate = 0;
    std::atomic<bool> _session_resume_ready{false};
    bool _completed_cancel_sent = false; // COMPLETED 后撤残留报价只执行一次 (非每 tick)

    // FAILED 跨 section 善后去重状态 (受 _lock 保护):
    // 按「交易日 tdate + D/N」区分白盘/夜盘 section; 同一 section 键在 FAILED 期间最多做一次预算重置/复位。
    std::string _observed_section_key;
    uint32_t _observed_section_entry_min = 0;         // 本 section 首次观察到的 minute-of-day (算开盘 grace)
    uint64_t _observed_section_entry_steady_ms = 0;   // 本 section 首次观察 steady ms (60s grace 备选时钟)
    bool _failed_episode_active = false;              // 当前 FAILED  episode 已建立 (非 FAILED 时清 false)
    std::string _failed_origin_section_key;           // 本 FAILED episode 起源 section 键 (新 section != 此键才算跨节)
    std::string _failed_cleanup_done_key;             // 已做过跨节善后的 section 键 (每节最多一次)

    // §6.5: 交易时段门缓存 (processTrigger tc.is_trading_session / onTimer is_trading_session)
    bool _last_is_trading_session = true;
    bool _session_flag_valid = false;

    // §6.5: onEntrust(false) 明确拒单集合与计数 (区分本方主动撤 pending_cancel / DRAIN 撤单)
    std::unordered_set<uint32_t> _closeout_rejected_ids;
    std::atomic<uint64_t> _closeout_entrust_reject_count{0};
};

} // namespace futu
