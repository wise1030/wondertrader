/*!
 * \file FutuRiskMonitor.cpp
 * \brief Simplified Risk Monitoring Implementation
 *
 * Uses atomic counters for lock-free rate tracking.
 * Integrates with EventNotifier for risk alert broadcasting.
 */
#include "FutuRiskMonitor.h"
#include "FutuPortfolio.h"
#include "UnifiedOrderTracker.h"
#include "SessionPhaseManager.h"
#include "../WTSTools/WTSLogger.h"
#include "../Share/TimeUtils.hpp"
#include "FutuEnginePort.h"
#include "FutuTime.h"
#include <algorithm>
#include <cstdio>

namespace futu
{

namespace
{
/// B4-06 / B-10: 全环遍历剔除所有 < cutoff 项 (不因非单调头元素 break 漏清尾部过期项)。
/// 调用方须已持 _rate_lock (LockFreeRingBuffer 仅 FIFO pop, 故 drain 后按原序回写保留项)。
/// 用 thread_local 复用 vector (clear 只改 size 不做 16KB 清零, 容量一次分配后零堆分配),
/// 保持与原实现完全等价的「剔除过期项 + 未过期项 FIFO 相对顺序与计数不变」语义。
template <size_t N>
void pruneRingAllItems(wtp::LockFreeRingBuffer<uint64_t, N>& ring, uint64_t cutoff)
{
    thread_local std::vector<uint64_t> keep;
    keep.clear();
    while (auto item = ring.try_pop()) {
        if (*item >= cutoff && keep.size() < N)
            keep.push_back(*item);
    }
    for (size_t i = 0; i < keep.size(); ++i)
        ring.try_push(keep[i]);
}
} // namespace

FutuRiskMonitor::FutuRiskMonitor() : _event_notifier(nullptr), _delta_snapshot_count(0), _delta_snapshot_head(0) {}

uint64_t FutuRiskMonitor::monotonicNowMs() const
{
    std::function<uint64_t()> fn;
    {
        std::lock_guard<std::mutex> lk(_clock_fn_mtx);
        fn = _clock_fn;
    }
    if (fn)
        return fn(); // 单测显式注入恒最高优先
    if (_closeout_replay_clock.load(std::memory_order_acquire))
        return _current_time.load(std::memory_order_relaxed); // 回测 closeout 计时用 _current_time 回放时钟 (与 rateWindowNowMs 同源)
    return steadyNowMs();
}

uint64_t FutuRiskMonitor::rateWindowNowMs() const
{
    std::function<uint64_t()> fn;
    {
        std::lock_guard<std::mutex> lk(_clock_fn_mtx);
        fn = _clock_fn;
    }
    if (fn)
        return fn(); // 显式测试注入恒最高优先
    if (_rate_replay_clock.load(std::memory_order_acquire))
        return _current_time.load(std::memory_order_relaxed); // 回测 replay: 业务回放时钟 (ms epoch)
    return steadyNowMs(); // 实盘: 单调时钟, tick 断流不冻结滑窗
}

void FutuRiskMonitor::setMonotonicClockForTest(std::function<uint64_t()> clock_fn)
{
    std::lock_guard<std::mutex> lk(_clock_fn_mtx);
    _clock_fn = std::move(clock_fn);
}

void FutuRiskMonitor::pruneRateWindowsLocked(uint64_t now)
{
    uint64_t cutoff = (now > 1000) ? (now - 1000) : 0;
    pruneRingAllItems(_order_times, cutoff);
    pruneRingAllItems(_cancel_times, cutoff);
    pruneRingAllItems(_trade_times, cutoff);
}

void FutuRiskMonitor::recordOrder()
{
    // B-10: 实盘频控滑窗用单调 steady 时钟 (tick 静默不冻结), 回测 replay 用 _current_time (P0-BT), 测试 _clock_fn 优先
    const uint64_t now = rateWindowNowMs();
    SpinLockGuard _g(_rate_lock);
    pruneRingAllItems(_order_times, now > 1000 ? now - 1000 : 0);
    _order_times.try_push(now);
}

void FutuRiskMonitor::recordOrders(uint32_t n)
{
    if (n == 0)
        return;
    const uint64_t now = rateWindowNowMs();
    SpinLockGuard _g(_rate_lock);
    pruneRingAllItems(_order_times, now > 1000 ? now - 1000 : 0);
    for (uint32_t i = 0; i < n; i++)
        _order_times.try_push(now);
}

void FutuRiskMonitor::recordCancel()
{
    const uint64_t now = rateWindowNowMs();
    SpinLockGuard _g(_rate_lock);
    pruneRingAllItems(_cancel_times, now > 1000 ? now - 1000 : 0);
    _cancel_times.try_push(now);
}

void FutuRiskMonitor::recordTrade()
{
    const uint64_t now = rateWindowNowMs();
    SpinLockGuard _g(_rate_lock);
    pruneRingAllItems(_trade_times, now > 1000 ? now - 1000 : 0);
    _trade_times.try_push(now);
}

void FutuRiskMonitor::pruneRateWindows(uint64_t now)
{
    SpinLockGuard _g(_rate_lock);
    pruneRateWindowsLocked(now);
}

void FutuRiskMonitor::broadcastCostBasisStale(const std::string& code)
{
    uint64_t now = _current_time.load(std::memory_order_relaxed);
    uint64_t last = _last_cost_stale_alert_ms.load(std::memory_order_relaxed);
    if (now < last || now - last < 5000)
        return;
    _last_cost_stale_alert_ms.store(now, std::memory_order_relaxed);
    broadcastAlert("COST_BASIS_STALE",
                   fmt::format("Contract {} cost basis is stale; daily-loss irreversible halt is downgraded", code));
}

void FutuRiskMonitor::setAlertBridgeSink(std::function<void(const std::string& alertType, const std::string& detail)> sink)
{
    std::lock_guard<std::mutex> lk(_alert_sink_mtx);
    _alert_sink = std::move(sink);
}

void FutuRiskMonitor::setRecoveryExtraGate(std::function<bool(const FutuPortfolio*)> gate)
{
    RecursiveSpinGuard _g(_halt_domain_lock);
    _recovery_extra_gate = std::move(gate);
}

void FutuRiskMonitor::emitAlertSink(const std::string& alertType, const std::string& message)
{
    // 高优关键一次性事件 / 调用方已自带节流类型完全跳过 1s sink 节流 (绝不漏不同合约/不同内容的重要告警)
    const bool high_priority_bypass =
        alertType == "CLOSEOUT_FAILED_FINAL" || alertType == "LOSS_CRITICAL" ||
        alertType == "EXPOSURE_BREACH" || alertType == "ZOMBIE_PERSISTENT" ||
        alertType == "POSITION_BREACH" || alertType == "CLOSE_BASIS_MISSING";

    const uint64_t now = monotonicNowMs(); // 锁外取单调时钟 (不持 _alert_sink_mtx 再拿 _clock_fn_mtx)
    std::function<void(const std::string&, const std::string&)> sink;
    {
        std::lock_guard<std::mutex> lk(_alert_sink_mtx);
        if (!high_priority_bypass) {
            auto it = _alert_sink_last_ms.find(alertType);
            if (it != _alert_sink_last_ms.end() && now >= it->second && now - it->second < 1000ULL) {
                _alert_sink_suppressed[alertType]++; // 1s 内同类型重复告警只累计抑制数, 不重复调 sink
                return;
            }
            _alert_sink_last_ms[alertType] = now;
        }
        sink = _alert_sink;
    }
    // 锁外调外部 sink: 不持 _alert_sink_mtx, 调用方亦不得在持 _halt_domain_lock 时调用本函数
    if (sink) {
        try {
            sink(alertType, alertType + ": " + message);
        } catch (...) {
            WTSLogger::error("[RISK] alert bridge sink threw exception on {}", alertType);
        }
    }
}

void FutuRiskMonitor::broadcastAlert(const std::string& alertType, const std::string& message)
{
    WTSLogger::warn("[RISK] {}: {}", alertType, message);

    if (_event_notifier) {
        futu::notifyAlert(_event_notifier, alertType.c_str(), message.c_str());
    }
    emitAlertSink(alertType, message);
}

void FutuRiskMonitor::broadcastRiskAlert(const std::string& alertType, const std::string& message)
{
    // 2026-12-22: ERROR 级单日志出口 + EventNotifier 外送 (不经过 broadcastAlert 再写 WARN)
    WTSLogger::error("[RISK] {}: {}", alertType, message);
    if (_event_notifier)
        futu::notifyAlert(_event_notifier, alertType.c_str(), message.c_str());
    emitAlertSink(alertType, message);
}

bool FutuRiskMonitor::shouldEmitBreachAlert(std::atomic<bool>& active_flag,
                                           std::atomic<uint64_t>& last_ms,
                                           bool breached,
                                           uint64_t window_ms) const
{
    if (!breached) {
        active_flag.store(false, std::memory_order_relaxed);
        return false;
    }
    const uint64_t now = monotonicNowMs();
    const bool was_active = active_flag.exchange(true, std::memory_order_relaxed);
    uint64_t last = last_ms.load(std::memory_order_relaxed);
    if (!was_active || now < last || now - last >= window_ms) {
        last_ms.store(now, std::memory_order_relaxed);
        return true;
    }
    return false;
}

std::vector<RiskViolation> FutuRiskMonitor::checkRiskLimits(const FutuPortfolio* portfolio)
{
    std::vector<RiskViolation> violations;
    checkRiskLimits(portfolio, violations);
    return violations;
}

void FutuRiskMonitor::checkRiskLimits(const FutuPortfolio* portfolio, std::vector<RiskViolation>& violations)
{
    violations.clear();
    violations.reserve(6); // P-5: 预分配，避免6次push_back的重分配
    if (!portfolio)
        return;

    const PortfolioParams& params = portfolio->getParams();
    uint64_t ts = _current_time.load(std::memory_order_relaxed);

    // §20.7-S1: 单次取锁取全部聚合 (原 delta/gross/pnl 三次独立取锁);
    // 大锁基线下本调用期间无置脏源, 值与逐 getter 完全一致。
    const auto agg = portfolio->getAggregates();

    //==========================================================================
    // Delta 相关：软指标 + 硬限制
    // 软指标(<=delta_critical_mult)：用于 skew 偏移和对冲决策，仅日志
    // 硬限制(>delta_critical_mult)：产生 DELTA BREACH violation，触发风控动作
    // 利用率通过 SpreadOptimizer 的 computeDeltaAwareSkew 自动调整报价
    //==========================================================================
    double delta = agg.total_delta;
    double absDelta = std::abs(delta);

    recordDeltaSnapshot(delta, ts);
    checkAndHandleDeltaRateBreach();

    if (params.portfolio_max_delta > 0) {
        double delta_utilization = absDelta / params.portfolio_max_delta;

        // 热路径告警限频：持续超限时每 tick 刷屏（线上曾单日 100MB+），
        // 同一类 delta 告警按时间节流，最多每 1s 输出一次。
        uint64_t last_delta_warn = _last_delta_warn_ms.load(std::memory_order_relaxed);
        bool log_delta = (ts < last_delta_warn || ts - last_delta_warn >= WARN_THROTTLE_MS);
        if (log_delta)
            _last_delta_warn_ms.store(ts, std::memory_order_relaxed);

        // 高利用率警告（>= 80%）
        if (delta_utilization >= _rate_limits.delta_warning_mult && log_delta) {
            WTSLogger::warn("[STRATEGY] Delta utilization high: {:.1f}% ({:.2f} / {:.2f}) - skew will adjust quotes",
                            delta_utilization * 100,
                            absDelta,
                            params.portfolio_max_delta);
        }

        // 超限警告（>= 100%），但不作为违规
        if (delta_utilization >= 1.0 && log_delta) {
            WTSLogger::warn("[STRATEGY] Delta limit exceeded: {:.2f} > {:.2f} (soft limit, skew handling)",
                            absDelta,
                            params.portfolio_max_delta);
        }

        // 软指标：超过 delta_critical_mult 倍时输出严重警告
        // max_delta 是软风控，仅用于调节 skew 和对冲决策，不触发硬风控动作
        // 真正的硬限制由 Exposure 和 Daily Loss 承担
        if (absDelta > params.portfolio_max_delta * _rate_limits.delta_critical_mult && log_delta) {
            WTSLogger::warn(
                "[STRATEGY] Delta critically high: {:.2f} > {:.2f} (portfolio_max_delta * {:.1f}, skew/hedge handling)",
                absDelta,
                params.portfolio_max_delta * _rate_limits.delta_critical_mult,
                _rate_limits.delta_critical_mult);
        }
    }

    //==========================================================================
    // 硬指标：Exposure（不得突破，严格风控）
    // 使用getTotalGrossExposure替代getTotalExposure
    // 跨品种多空不能简单对冲，毛暴露更准确反映实际风险
    //==========================================================================
    double exposure = agg.gross_exposure; // §20.7-S1: 复用入口快照
    // max_exposure > 0 防护: 配 0 表示禁用, 否则 exposure>0 恒真 → 每 tick 误报
    bool exposure_breach_now = false;
    if (params.max_exposure > 0 && exposure > params.max_exposure) {
        RiskViolation v;
        v.type = RiskLimitType::EXPOSURE;
        // Store signed delta for direction detection (exposure itself is always positive)
        v.current_value = delta; // Use delta's sign to determine breach direction
        v.limit_value = params.max_exposure;
        v.utilization = exposure / params.max_exposure;
        v.severity = v.utilization > 1.0 ? RiskSeverity::BREACH : RiskSeverity::WARNING;
        v.timestamp = ts;
        v.message = fmt::format(
            "Exposure limit exceeded: {:.2f} > {:.2f} (delta={:.2f})", exposure, params.max_exposure, delta);
        violations.push_back(v);
        exposure_breach_now = (v.severity == RiskSeverity::BREACH);
    }

    // CORE-09: EXPOSURE_BREACH 边沿首次立即发 + 持续违规 60s 节流, 恢复后重置允许下次立即发
    if (shouldEmitBreachAlert(_exposure_breach_active, _last_exposure_alert_steady_ms, exposure_breach_now, 60000ULL)) {
        broadcastAlert("EXPOSURE_BREACH", fmt::format("Exposure limit exceeded: gross={:.2f} > {:.2f} (delta={:.2f})",
                                                     exposure, params.max_exposure, delta));
    }

    //==========================================================================
    // 硬指标：Daily Loss（不可逆，需人工干预）
    //==========================================================================
    double pnl = agg.total_pnl; // §20.7-S1: 复用入口快照
    // CORE-12d (用户裁定口径): close_basis 无效 (preclose=0 或 pos_bod 锚未就绪) 时,
    // 镜像 daily_pnl 严重失真 —— 绝不产生数值 DAILY_LOSS 熔断停报 (避免 Esunny 永久停报),
    // 仅打限频诊断日志; 绝不使用 pre_settle 顶替。锚有效时正常产生 CRITICAL violation。
    const bool close_basis_invalid = portfolio->hasInvalidCloseBasis();
    bool daily_loss_now = false;
    std::string daily_loss_msg;
    if (params.max_loss > 0 && pnl < -params.max_loss) {
        if (close_basis_invalid) {
            uint64_t last_diag = _last_mirror_loss_diag_ms.load(std::memory_order_relaxed);
            const uint64_t now_steady = monotonicNowMs();
            if (last_diag == 0 || now_steady < last_diag || now_steady - last_diag >= 60000ULL) {
                _last_mirror_loss_diag_ms.store(now_steady, std::memory_order_relaxed);
                WTSLogger::warn("[RISK] close-basis invalid: mirror daily_pnl {:.2f} < -{:.2f} treated as diagnostic only "
                                "(DAILY_LOSS halt suppressed; pre_settle fallback forbidden)",
                                pnl, params.max_loss);
            }
        } else {
            RiskViolation v;
            v.type = RiskLimitType::DAILY_LOSS;
            v.current_value = pnl;
            v.limit_value = -params.max_loss;
            v.utilization = std::abs(pnl) / params.max_loss;
            v.severity = RiskSeverity::CRITICAL;
            v.timestamp = ts;
            v.message = fmt::format("Daily loss limit breached: {:.2f} < -{:.2f}", pnl, params.max_loss);
            violations.push_back(v);
            daily_loss_now = true;
            daily_loss_msg = v.message;
        }
    }
    if (shouldEmitBreachAlert(_loss_breach_active, _last_loss_alert_steady_ms, daily_loss_now, 60000ULL)) {
        broadcastAlert("LOSS_CRITICAL", daily_loss_msg);
    }

    // Check rate limits (using atomic values)
    // P2-1: 直接用 ring buffer size() 替代 atomic 双轨计数
    // 读侧先剔除过期样本: 滑窗只在事件到达时推进会导致停止报单后误报持续;
    // 裁剪时钟与 record* 一致使用 rateWindowNowMs() (实盘 steady / 回测 _current_time / 测试 _clock_fn)
    pruneRateWindows(rateWindowNowMs());
    // V10-P2-13: size 快照在 _rate_lock 内读取 —— 与生产者 try_push / 日切 clear
    // 的结构竞态读收紧为锁内一致视图 (prune 内部自持同一把锁, 此处单独开区, 不嵌套)。
    uint32_t orders = 0;
    uint32_t cancels = 0;
    uint32_t trades = 0;
    {
        SpinLockGuard _g(_rate_lock);
        orders = static_cast<uint32_t>(_order_times.size());
        cancels = static_cast<uint32_t>(_cancel_times.size());
        trades = static_cast<uint32_t>(_trade_times.size());
    }

    // B4-06: 0 = 不限速 (不再 0 触发除零 inf 或全拒); 违规不等号统一 >= max
    if (_rate_limits.max_orders_per_sec > 0 && orders >= _rate_limits.max_orders_per_sec) {
        RiskViolation v;
        v.type = RiskLimitType::ORDER_RATE;
        v.current_value = orders;
        v.limit_value = _rate_limits.max_orders_per_sec;
        v.utilization = (double)orders / _rate_limits.max_orders_per_sec;
        v.severity = RiskSeverity::WARNING;
        v.timestamp = ts;
        v.message = fmt::format("Order rate limit reached: {} >= {} per sec", orders, _rate_limits.max_orders_per_sec);
        violations.push_back(v);
    }

    if (_rate_limits.max_cancels_per_sec > 0 && cancels >= _rate_limits.max_cancels_per_sec) {
        RiskViolation v;
        v.type = RiskLimitType::CANCEL_RATE;
        v.current_value = cancels;
        v.limit_value = _rate_limits.max_cancels_per_sec;
        v.utilization = (double)cancels / _rate_limits.max_cancels_per_sec;
        v.severity = RiskSeverity::WARNING;
        v.timestamp = ts;
        v.message =
            fmt::format("Cancel rate limit reached: {} >= {} per sec", cancels, _rate_limits.max_cancels_per_sec);
        violations.push_back(v);
    }

    if (_rate_limits.max_trades_per_sec > 0 && trades >= _rate_limits.max_trades_per_sec) {
        RiskViolation v;
        v.type = RiskLimitType::TRADE_RATE;
        v.current_value = trades;
        v.limit_value = _rate_limits.max_trades_per_sec;
        v.utilization = (double)trades / _rate_limits.max_trades_per_sec;
        v.severity = RiskSeverity::WARNING;
        v.timestamp = ts;
        v.message = fmt::format("Trade rate limit reached: {} >= {} per sec", trades, _rate_limits.max_trades_per_sec);
        violations.push_back(v);
    }

    // Check for single contract POSITION limit breaches (持仓手数限制)
    ContractState pos_breached_buf;
    const ContractState* pos_breached =
        portfolio->getPositionBreachedSnapshot(pos_breached_buf) ? &pos_breached_buf : nullptr;
    if (pos_breached) {
        RiskViolation v;
        v.type = RiskLimitType::POSITION_NET;
        v.code = pos_breached->code;
        v.current_value = pos_breached->position;
        v.limit_value = pos_breached->max_position;
        v.utilization =
            pos_breached->max_position > 0 ? std::abs(pos_breached->position) / pos_breached->max_position : 1.0;
        v.severity = RiskSeverity::BREACH;
        v.timestamp = ts;
        v.message = fmt::format("Contract {} POSITION limit breached: {} (max {})",
                                pos_breached->code,
                                pos_breached->position,
                                pos_breached->max_position);
        violations.push_back(v);

        // 热路径告警限频：POSITION_BREACH 在持仓持续超限时每 tick 广播/写盘，
        // 按时间节流至最多每 1s 一次。
        uint64_t last_pos_warn = _last_pos_breach_warn_ms.load(std::memory_order_relaxed);
        if (ts < last_pos_warn || ts - last_pos_warn >= POS_BREACH_WARN_THROTTLE_MS) {
            _last_pos_breach_warn_ms.store(ts, std::memory_order_relaxed);
            broadcastAlert("POSITION_BREACH", v.message);
        }
    }

    // 注意：单合约 Delta 是软指标，不产生 violation
    // Delta 超限时通过 skew 偏移和日志警告处理，不进行风控 block
}

bool FutuRiskMonitor::checkRateLimits()
{
    pruneRateWindows(rateWindowNowMs());
    // V10-P2-13: 与 checkRiskLimits 同口径 —— size 快照在 _rate_lock 内读取
    uint32_t orders = 0;
    uint32_t cancels = 0;
    uint32_t trades = 0;
    {
        SpinLockGuard _g(_rate_lock);
        orders = static_cast<uint32_t>(_order_times.size());
        cancels = static_cast<uint32_t>(_cancel_times.size());
        trades = static_cast<uint32_t>(_trade_times.size());
    }
    const bool ok_orders = (_rate_limits.max_orders_per_sec == 0) || (orders < _rate_limits.max_orders_per_sec);
    const bool ok_cancels = (_rate_limits.max_cancels_per_sec == 0) || (cancels < _rate_limits.max_cancels_per_sec);
    const bool ok_trades = (_rate_limits.max_trades_per_sec == 0) || (trades < _rate_limits.max_trades_per_sec);
    bool ok = ok_orders && ok_cancels && ok_trades;
    // V10-R9: 超限节流告警 —— 本方法此前零调用者 (死代码), 风暴中 ORDER_RATE 永不
    // 触发。现已接入 preCheck (逐 tick) 与 requoteAfterFill (逐补挂调用)。
    if (!ok)
    {
        uint64_t now = TimeUtils::getLocalTimeNow();
        uint64_t last = _last_rate_warn_ms.load(std::memory_order_relaxed);
        if (last == 0 || now - last >= RATE_WARN_THROTTLE_MS)
        {
            if (_last_rate_warn_ms.compare_exchange_strong(last, now, std::memory_order_relaxed))
            {
                WTSLogger::warn("[RISK] ORDER_RATE breach: orders={}/{} cancels={}/{} trades={}/{} -> submissions blocked",
                                orders, _rate_limits.max_orders_per_sec, cancels, _rate_limits.max_cancels_per_sec,
                                trades, _rate_limits.max_trades_per_sec);
            }
        }
    }
    return ok;
}

// R2.2 checkSoftLimits 已删 (2026-08-24② A1): 零调用死方法。
//   WIDEN_SPREAD 软响应唯一活路径 = RiskCoordinator::checkRisk 的
//   quote_chain->riskWiden().tickSoft(cur_util, l1, l2, halted) (每 tick 无状态重算,
//   阈值同源 RateLimits.position_warning_l1/l2)。

RiskAction FutuRiskMonitor::determineActionWithCategory(const std::vector<RiskViolation>& violations,
                                                        RiskCategory& outCategory,
                                                        bool cost_basis_stale,
                                                        bool close_basis_invalid) const
{
    outCategory = RiskCategory::REVERSIBLE; // Default: reversible
    _pending_loss_action.store(false, std::memory_order_relaxed);

    if (violations.empty())
        return RiskAction::NONE;

    bool has_daily_loss_critical = false;
    for (const auto& v : violations) {
        if (v.type == RiskLimitType::DAILY_LOSS && v.severity == RiskSeverity::CRITICAL)
            has_daily_loss_critical = true;
    }
    _pending_loss_action.store(has_daily_loss_critical, std::memory_order_relaxed);

    // 1. Check for irreversible risks (daily loss) - requires manual intervention
    for (const auto& v : violations) {
        if (v.type == RiskLimitType::DAILY_LOSS && v.severity == RiskSeverity::CRITICAL) {
            // H1c(2026-12-07): close_basis_invalid(昨收锚缺失)与 cost_basis_stale 同语义并入 ——
            // 退化镜像口径的 daily_pnl 与昨收口径系统性偏移(隔夜跳空归属不同),
            // 不可信读数不得驱动不可逆平仓决策。
            if (cost_basis_stale || close_basis_invalid) {
                // 成本基/昨收锚不可信时，日亏不得驱动不可逆决策。
                outCategory = RiskCategory::REVERSIBLE;
                WTSLogger::warn("[RISK] DAILY_LOSS critical but cost basis {} -> downgraded to REVERSIBLE HALT",
                                cost_basis_stale ? "stale" : "close-basis invalid");
                return RiskAction::HALT_TRADING;
            }
            outCategory = RiskCategory::IRREVERSIBLE;
            return RiskAction::HALT_TRADING;
        }
    }

    // 2. Check for critical reversible risks (max delta, max exposure)
    for (const auto& v : violations) {
        if (v.severity == RiskSeverity::CRITICAL) {
            // These are reversible - trading can resume after risk normalizes
            outCategory = RiskCategory::REVERSIBLE;
            return RiskAction::HALT_TRADING;
        }
    }

    // 3. Check for position direction blocks
    // Note: We need to distinguish long vs short breaches to block the correct direction
    // - positive position/long delta -> too much long -> block long (no more buying)
    // - negative position/short delta -> too much short -> block short (no more selling)
    bool long_breach = false;
    bool short_breach = false;

    for (const auto& v : violations) {
        if (v.severity < RiskSeverity::BREACH)
            continue;

        if (v.type == RiskLimitType::DELTA || v.type == RiskLimitType::EXPOSURE) {
            // Positive delta/exposure breach means too much long
            // Negative delta breach means too much short
            if (v.current_value > 0)
                long_breach = true;
            else
                short_breach = true;
        } else if (v.type == RiskLimitType::POSITION_NET) {
            // v7.1 连续控制重设计: 单合约仓位 breach 不再触发 BLOCK_SIDE/PAUSE 硬动作。
            // 仓位由连续控制层处理 (skew穿越权限 + obligation减仓 + taker紧急减仓),
            // 报价永在线(做市义务), 无状态=无恢复=无死锁。
            // alert 已在 checkRiskLimits 中上报 (POSITION_BREACH)。
            continue;
        }
    }

    // v7.3: PAUSE_QUOTING 与 FLATTEN_POSITION 分支已删除 (控制链断环清理)。
    //   原 PAUSE 要求 long_breach && short_breach, 但每笔 violation 的 delta 只有
    //   一个符号且 EXPOSURE 每 tick 最多一条 -> 数学上不可达;
    //   原 FLATTEN 要求 breachCount>=2, 但唯一能产 BREACH 的 EXPOSURE 每 tick
    //   最多一条 -> 恒 <=1 不可达。控制链实为"两头化":
    //   软连续控制(skew/force/takerReduce, 仓位永在线) + 硬 HALT(日亏/CRITICAL)。
    //   EXPOSURE breach 走下方单向 BLOCK_SIDE。

    // R2.3 遗留: breachCount 仅供下方 WIDEN 升级路径使用。
    int breachCount = 0;
    for (const auto& v : violations) {
        // POSITION_NET 不计入: 仓位 breach 由连续控制处理, 不参与升级
        if (v.severity == RiskSeverity::BREACH && v.type != RiskLimitType::POSITION_NET)
            breachCount++;
    }

    // Block specific direction
    if (long_breach) {
        outCategory = RiskCategory::REVERSIBLE;
        return RiskAction::BLOCK_SIDE_LONG;
    }
    if (short_breach) {
        outCategory = RiskCategory::REVERSIBLE;
        return RiskAction::BLOCK_SIDE_SHORT;
    }

    // 4. Count remaining breaches for tiered response (WARNING-only 升级路径)
    // 这一段处理 WARNING severity (BREACH 已在上面返回)
    if (breachCount >= _rate_limits.widen_threshold) {
        outCategory = RiskCategory::REVERSIBLE;
        return RiskAction::WIDEN_SPREAD;
    }

    // Only warnings
    outCategory = RiskCategory::REVERSIBLE;
    return RiskAction::WARN;
}

void FutuRiskMonitor::haltTrading(RiskCategory category, double pnl_snapshot, bool loss_triggered)
{
    _trading_halted.store(true, std::memory_order_relaxed);
    _hrRaise(HR_RISK_HALT); // §20.9 批 1: 实例位图镜像 (替代原进程级 static)
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        _halt_category.store(category, std::memory_order_release);
        _halt_timestamp = _current_time.load(std::memory_order_relaxed);
        _halt_pnl_snapshot = pnl_snapshot;
        // CORE-12d: loss 触发的 halt 即便降级为 REVERSIBLE 也保留 _was_loss_triggered,
        // canRecover 必须验证 PnL 回落后才允许恢复 (不再 30s 盲恢复烧 max_recovery_count)。
        const bool from_loss_rule = loss_triggered || _pending_loss_action.exchange(false, std::memory_order_relaxed);
        _was_loss_triggered = from_loss_rule || ((category == RiskCategory::IRREVERSIBLE) && (pnl_snapshot < 0));
        // 不在此处重置 _recovery_count — 计数由 resetDaily 重置.
    } // 释放 _halt_domain_lock 后再广播, 外部 sink 绝不在 RM 锁内执行

    const char* category_str = (category == RiskCategory::IRREVERSIBLE) ? "IRREVERSIBLE" : "REVERSIBLE";
    broadcastAlert("TRADING_HALTED", fmt::format("Trading halted ({}) due to risk limits", category_str));
}

bool FutuRiskMonitor::resumeTrading()
{
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        // Only allow resume for reversible risks
        if (_halt_category.load(std::memory_order_acquire) == RiskCategory::IRREVERSIBLE) {
            WTSLogger::warn("[RISK] Cannot resume trading: halt is IRREVERSIBLE (requires manual intervention)");
            return false;
        }
        if (!_trading_halted.load(std::memory_order_relaxed)) {
            _was_loss_triggered = false;
            return true; // 已非 halt 幂等成功, 不重复广播
        }
        _trading_halted.store(false, std::memory_order_relaxed);
        _hrClear(HR_RISK_HALT); // §20.9 批 1: 实例位图
        _halt_timestamp = 0;
        _was_loss_triggered = false;
    }
    broadcastAlert("TRADING_RESUMED", "Trading resumed after risk normalized");
    return true;
}

void FutuRiskMonitor::pauseQuoting()
{
    bool expected = false;
    if (!_quoting_paused.compare_exchange_strong(
            expected, true, std::memory_order_relaxed, std::memory_order_relaxed)) {
        return;
    }
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        _pause_timestamp = _current_time.load(std::memory_order_relaxed);
        _hrRaise(HR_QUOTING_PAUSED); // §20.9 批 1: 实例位图
    }
    broadcastAlert("QUOTING_PAUSED", "Quoting paused due to risk limits");
}

void FutuRiskMonitor::resumeQuoting()
{
    bool expected = true;
    if (!_quoting_paused.compare_exchange_strong(
            expected, false, std::memory_order_relaxed, std::memory_order_relaxed)) {
        return;
    }
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        _pause_timestamp = 0;
        _hrClear(HR_QUOTING_PAUSED); // §20.9 批 1: 实例位图
    }
    broadcastAlert("QUOTING_RESUMED", "Quoting resumed after risk normalized");
}

bool FutuRiskMonitor::canRecover(const FutuPortfolio* portfolio) const
{
    if (!portfolio) {
        rejectRecovery("no-portfolio", "portfolio is null");
        return false;
    }

    std::function<bool(const FutuPortfolio*)> extra_gate;
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A (const: lock 为 mutable)

        // Irreversible risks cannot auto-recover
        if (_halt_category.load(std::memory_order_acquire) == RiskCategory::IRREVERSIBLE)
            return false; // 终态: 不自动恢复, 不计数不日志(人工干预语义)

        // Check max recovery count
        if (_recovery_count >= _recovery_config.max_recovery_count) {
            rejectRecovery("max-recovery-count",
                           fmt::format("{}/{}", _recovery_count, _recovery_config.max_recovery_count),
                           true);
            return false;
        }

        uint64_t now = _current_time.load(std::memory_order_relaxed);

        // Check cooldown period (带回跳保护)
        if (_trading_halted.load(std::memory_order_relaxed)) {
            const uint64_t elapsed = (now >= _halt_timestamp) ? (now - _halt_timestamp) : 0;
            if (elapsed < _recovery_config.cooldown_ms) {
                rejectRecovery("halt-cooldown",
                               fmt::format("{}ms left", _recovery_config.cooldown_ms - elapsed));
                return false;
            }
        }

        if (_quoting_paused.load(std::memory_order_relaxed)) {
            const uint64_t elapsed = (now >= _pause_timestamp) ? (now - _pause_timestamp) : 0;
            if (elapsed < _recovery_config.cooldown_ms) {
                rejectRecovery("pause-cooldown",
                               fmt::format("{}ms left", _recovery_config.cooldown_ms - elapsed));
                return false;
            }
        }

        // Check if risk utilization is below recovery threshold
        const PortfolioParams& params = portfolio->getParams();

        // Check exposure utilization (use gross exposure)
        double exposure = portfolio->getTotalGrossExposure();
        if (params.max_exposure > 0) {
            double exposure_util = exposure / params.max_exposure;
            if (exposure_util > _recovery_config.recovery_threshold) {
                rejectRecovery("exposure-util",
                               fmt::format("{:.2f}>{:.2f} (gross={:.1f}/max={:.1f})",
                                           exposure_util,
                                           _recovery_config.recovery_threshold,
                                           exposure,
                                           params.max_exposure));
                return false;
            }
        }

        for (const auto& c : portfolio->getAllContractsSnapshot()) {
            if (c.max_position > 0 && std::abs(c.position) > c.max_position * _rate_limits.position_breach_pause_threshold) {
                rejectRecovery("position-breach",
                               fmt::format("{} pos={:.0f} > max={:.0f}*thr={:.2f}",
                                           c.code,
                                           c.position,
                                           c.max_position,
                                           _rate_limits.position_breach_pause_threshold));
                return false;
            }
        }

        // Enhanced: Check PnL recovery if halt was triggered by loss
        // (亏损类 halt 即便降级 REVERSIBLE, _was_loss_triggered 也保留)
        if (_was_loss_triggered) {
            double current_pnl = portfolio->getTotalPnL();
            double loss_at_halt = -_halt_pnl_snapshot;
            double current_loss = -current_pnl;

            // ① 至少恢复 pnl_recovery_ratio 的 halt 时亏损; ② 当前亏损已回落到 max_loss 恢复线内 (防刚恢复即再熔断)
            const double ratio_target = (loss_at_halt > 0.0)
                                            ? loss_at_halt * (1.0 - _recovery_config.pnl_recovery_ratio)
                                            : 0.0;
            const double max_loss_line = (params.max_loss > 0.0)
                                             ? params.max_loss * _recovery_config.recovery_threshold
                                             : ratio_target;
            const double allowed_loss = std::min(ratio_target, max_loss_line);
            if (current_loss > allowed_loss + 1e-9) {
                rejectRecovery("pnl-recovery",
                               fmt::format("loss_at_halt={:.2f}, current_loss={:.2f}, allowed_loss={:.2f} "
                                           "(ratio={:.2f}, recovery_thr={:.2f})",
                                           loss_at_halt,
                                           current_loss,
                                           allowed_loss,
                                           _recovery_config.pnl_recovery_ratio,
                                           _recovery_config.recovery_threshold));
                return false;
            }
        }

        // P1-3.3: Check max loss threshold for recovery
        if (_recovery_config.max_loss_for_recovery != 0) {
            double halted_loss = std::abs(_halt_pnl_snapshot);
            if (halted_loss > std::abs(_recovery_config.max_loss_for_recovery)) {
                rejectRecovery("max-loss-for-recovery",
                               fmt::format("halted_loss={:.2f} > max={:.2f}",
                                           halted_loss,
                                           std::abs(_recovery_config.max_loss_for_recovery)),
                               true);
                return false;
            }
        }
        extra_gate = _recovery_extra_gate;
    } // 释放 _halt_domain_lock 后调用外部 extra_gate, 防锁序环

    // CORE-12c/12d: 触发源消除门 (如 ARB EMERGENCY 降级 REVERSIBLE 后 drawdown 仍越限则拒绝恢复)
    if (extra_gate) {
        bool cleared = false;
        try {
            cleared = extra_gate(portfolio);
        } catch (...) {
            cleared = false;
        }
        if (!cleared) {
            rejectRecovery("extra-trigger-active", "risk trigger source not cleared (e.g. drawdown/loss still above threshold)");
            return false;
        }
    }

    return true;
}

void FutuRiskMonitor::rejectRecovery(const char* gate, const std::string& detail, bool as_warn) const
{
    RecursiveSpinGuard _g(_halt_domain_lock);
    _recover_reject_count++;
    snprintf(_last_recover_reject_reason,
             sizeof(_last_recover_reject_reason),
             "%s: %s",
             gate,
             detail.c_str());
    _last_recover_reject_reason[sizeof(_last_recover_reject_reason) - 1] = '\0';

    uint64_t now = TimeUtils::getLocalTimeNow();
    if (now - _last_recover_reject_log_ms < 30000)
        return; // 30s 节流: halt 期间每 5s 一次的检查不得刷屏
    _last_recover_reject_log_ms = now;

    if (as_warn)
        WTSLogger::warn("[RISK] auto-recovery blocked by {} ({}) [rejects={}]",
                        gate,
                        detail,
                        _recover_reject_count);
    else
        WTSLogger::info("[RISK] auto-recovery blocked by {} ({}) [rejects={}]",
                        gate,
                        detail,
                        _recover_reject_count);
}

bool FutuRiskMonitor::checkAndRecover(const FutuPortfolio* portfolio)
{
    uint64_t now = _current_time.load(std::memory_order_relaxed);
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        if (now >= _last_recovery_check && now - _last_recovery_check < _recovery_config.check_interval_ms)
            return false;
        _last_recovery_check = now;
    }

    // canRecover 内部自取锁, 外部 extra_gate 在锁外执行
    if (!canRecover(portfolio))
        return false;

    bool recovered = false;
    if (_trading_halted.load(std::memory_order_relaxed) &&
        _halt_category.load(std::memory_order_acquire) == RiskCategory::REVERSIBLE) {
        if (resumeTrading()) {
            RecursiveSpinGuard _g(_halt_domain_lock);
            _recovery_count++;
            WTSLogger::info("[RISK] Auto-recovery #{}/{}: Trading resumed",
                            _recovery_count, _recovery_config.max_recovery_count);
            recovered = true;
        }
    }

    if (_quoting_paused.load(std::memory_order_relaxed)) {
        resumeQuoting();
        recovered = true;
    }

    if (_long_blocked.load(std::memory_order_relaxed) || _short_blocked.load(std::memory_order_relaxed)) {
        ContractState breached_buf;
        const ContractState* breached =
            (portfolio && portfolio->getPositionBreachedSnapshot(breached_buf)) ? &breached_buf : nullptr;
        if (!breached) {
            unblockLong();
            unblockShort();
            recovered = true;
        }
    }

    return recovered;
}

void FutuRiskMonitor::resetDaily()
{
    bool auto_cleared_irreversible = false;
    bool still_irreversible = false;
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        RiskCategory saved_halt_category = _halt_category.load(std::memory_order_acquire);
        bool was_irreversible = (saved_halt_category == RiskCategory::IRREVERSIBLE);
        if (was_irreversible && _recovery_config.auto_clear_irreversible_on_reset) {
            WTSLogger::warn("[RISK] resetDaily: auto-clearing IRREVERSIBLE halt at day boundary "
                            "(autoClearIrreversibleOnReset=true, simulated overnight manual review)");
            was_irreversible = false;
            auto_cleared_irreversible = true;
            _halt_category.store(RiskCategory::REVERSIBLE, std::memory_order_release);
            _was_loss_triggered = false;
            _halt_pnl_snapshot = 0;
        }

        _trading_halted.store(was_irreversible, std::memory_order_relaxed); // Stay halted if IRREVERSIBLE
        _long_blocked.store(false, std::memory_order_relaxed);
        _short_blocked.store(false, std::memory_order_relaxed);
        _quoting_paused.store(was_irreversible, std::memory_order_relaxed); // Stay paused if IRREVERSIBLE
        if (was_irreversible) {
            _hrRaise(HR_RISK_HALT);
            _hrRaise(HR_QUOTING_PAUSED);
        } else {
            _hrClear(HR_RISK_HALT);
            _hrClear(HR_QUOTING_PAUSED);
            _was_loss_triggered = false; // 非 irreversible 的日切清理残余亏损标记
        }
        _hrClear(HR_LONG_BLOCKED);
        _hrClear(HR_SHORT_BLOCKED);
        _halt_timestamp = 0;
        _pause_timestamp = 0;
        _last_recovery_check = 0;
        still_irreversible = was_irreversible;

        // 锁序固定 halt_domain→rate
        {
            SpinLockGuard _rg(_rate_lock);
            _order_times.clear();
            _cancel_times.clear();
            _trade_times.clear();
        }

        _delta_snapshots.fill(DeltaSnapshot());
        _delta_snapshot_count = 0;
        _delta_snapshot_head = 0;
        _delta_rate_breached.store(false, std::memory_order_relaxed);
        _delta_rate_breach_time = 0;
        _recovery_count = 0;
    } // 释放 _halt_domain_lock 后再广播

    if (auto_cleared_irreversible)
        broadcastAlert("IRREVERSIBLE_CLEARED", "IRREVERSIBLE halt auto-cleared at day boundary (config-gated)");
    if (still_irreversible) {
        WTSLogger::warn("[RISK] resetDaily: IRREVERSIBLE halt preserved, trading remains halted until "
                        "clearIrreversible() is called");
    }
}

bool FutuRiskMonitor::clearIrreversible()
{
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        if (_halt_category.load(std::memory_order_acquire) != RiskCategory::IRREVERSIBLE) {
            WTSLogger::debug("[RISK] clearIrreversible: not in IRREVERSIBLE state, nothing to clear");
            return false;
        }

        WTSLogger::info("[RISK] clearIrreversible: manually clearing IRREVERSIBLE halt (human confirmation)");
        _halt_category.store(RiskCategory::REVERSIBLE, std::memory_order_release);
        _trading_halted.store(false, std::memory_order_relaxed);
        _quoting_paused.store(false, std::memory_order_relaxed);
        _hrClear(HR_RISK_HALT); // §20.9 批 1: 实例位图
        _hrClear(HR_QUOTING_PAUSED);
        _halt_timestamp = 0;
        _pause_timestamp = 0;
        _was_loss_triggered = false;
        _halt_pnl_snapshot = 0;
    }
    broadcastAlert("IRREVERSIBLE_CLEARED", "IRREVERSIBLE halt manually cleared, trading can resume");
    return true;
}

void FutuRiskMonitor::resetSession()
{
    resetDaily();
}

//==========================================================================
// Delta Rate Tracking Implementation
//==========================================================================

void FutuRiskMonitor::recordDeltaSnapshot(double currentDelta, uint64_t timestampMs)
{
    _delta_snapshots[_delta_snapshot_head] = DeltaSnapshot(currentDelta, timestampMs);
    _delta_snapshot_head = (_delta_snapshot_head + 1) % DELTA_SNAPSHOT_CAPACITY;
    if (_delta_snapshot_count < DELTA_SNAPSHOT_CAPACITY)
        _delta_snapshot_count++;
}

bool FutuRiskMonitor::checkDeltaRate() const
{
    return _delta_rate_breached.load(std::memory_order_relaxed);
}

double FutuRiskMonitor::getDeltaChangeRate() const
{
    // ========================================================================
    // 时间加权累积变化算法 (方案 A 修法, 2026-06-08)
    // 旧算法: |端点差|/(newestTime-oldestTime)
    //   ms 级 tick 间隔下分母 0.001-0.01s, 单笔 5 手成交算成 500-5000/s
    //   导致 _delta_rate_breached 标志被持续刷新, recovery 永久卡死
    // 新算法: window 内所有相邻 snapshot 的 |Δdelta| 累积 / 时间分母
    //   时间分母 = max(实际跨度, window配置的一半)
    //   反映"累积扰动强度", 单笔瞬时跳变被分摊, 不再卡死
    // ========================================================================
    if (_delta_snapshot_count < 2)
        return 0.0;

    uint64_t now = _current_time.load(std::memory_order_relaxed);
    uint32_t windowMs = _rate_limits.delta_rate_window_sec * 1000;
    if (windowMs == 0)
        return 0.0;
    uint64_t cutoff = (now > windowMs) ? (now - windowMs) : 0;

    // 收集 window 内 snapshot 按时间排序 (环形缓冲已按写入顺序排, 但物理 idx 不连续)
    struct TimedSnap
    {
        uint64_t t;
        double d;
    };
    TimedSnap window_snaps[DELTA_SNAPSHOT_CAPACITY];
    size_t n = 0;

    for (size_t i = 0; i < _delta_snapshot_count; ++i) {
        size_t idx;
        if (_delta_snapshot_count < DELTA_SNAPSHOT_CAPACITY)
            idx = i;
        else
            idx = (_delta_snapshot_head + i) % DELTA_SNAPSHOT_CAPACITY;

        const DeltaSnapshot& snap = _delta_snapshots[idx];
        if (snap.timestamp_ms < cutoff || snap.timestamp_ms == 0)
            continue;

        window_snaps[n++] = {snap.timestamp_ms, snap.delta};
    }

    if (n < 2)
        return 0.0;

    // 按时间升序排序 (n<=32, 插入排序足够)
    for (size_t i = 1; i < n; ++i) {
        TimedSnap key = window_snaps[i];
        size_t j = i;
        while (j > 0 && window_snaps[j - 1].t > key.t) {
            window_snaps[j] = window_snaps[j - 1];
            --j;
        }
        window_snaps[j] = key;
    }

    // 累积 |Δdelta|
    double cumulative_change = 0.0;
    for (size_t i = 1; i < n; ++i) {
        cumulative_change += std::abs(window_snaps[i].d - window_snaps[i - 1].d);
    }

    // 时间分母: 取实际跨度 vs window 配置一半的较大值, 避免短期采样集中导致分母过小
    uint64_t actualSpanMs = window_snaps[n - 1].t - window_snaps[0].t;
    uint64_t minDenomMs = windowMs / 2;
    uint64_t denomMs = (actualSpanMs > minDenomMs) ? actualSpanMs : minDenomMs;
    if (denomMs == 0)
        return 0.0;

    double denomSec = static_cast<double>(denomMs) / 1000.0;
    return cumulative_change / denomSec;
}

bool FutuRiskMonitor::checkAndHandleDeltaRateBreach()
{
    // B3 fix: detection-only — does NOT directly pause/resume quoting.
    // Coordinator::checkRisk manages TradingState transitions based on checkDeltaRate().
    // This avoids dual recovery paths (RiskMonitor _quoting_paused vs Coordinator RISK_HALTED).
    if (_rate_limits.max_delta_change_per_sec <= 0)
        return false;

    double rate = getDeltaChangeRate();
    bool breached = rate > _rate_limits.max_delta_change_per_sec;

    if (breached && !_delta_rate_breached.load(std::memory_order_relaxed)) {
        _delta_rate_breached.store(true, std::memory_order_relaxed);
        _delta_rate_breach_time = _current_time.load(std::memory_order_relaxed);
        broadcastAlert("DELTA_RATE_BREACH",
                       fmt::format("Delta change rate {:.2f}/s exceeds limit {:.2f}/s",
                                   rate,
                                   _rate_limits.max_delta_change_per_sec));
        WTSLogger::warn("[RISK] Delta rate breach: {:.2f}/s > {:.2f}/s", rate, _rate_limits.max_delta_change_per_sec);
        return true;
    }

    if (_delta_rate_breached.load(std::memory_order_relaxed)) {
        uint64_t now = _current_time.load(std::memory_order_relaxed);
        uint64_t cooldownMs = _rate_limits.delta_rate_cooldown_ms;
        if (!breached && (now - _delta_rate_breach_time) >= cooldownMs) {
            _delta_rate_breached.store(false, std::memory_order_relaxed);
            WTSLogger::info("[RISK] Delta rate recovered after cooldown");
        }
    }

    return false;
}

//==========================================================================
// Closeout Management (收盘前平仓) - State Machine Implementation
//==========================================================================

bool FutuRiskMonitor::transitionCloseoutSub(CloseoutSub next_state, uint64_t timestamp)
{
    (void)timestamp; // CORE-11c: 忽略外部混杂时钟域 (伪 epoch / Unix epoch / HHMM*100), 内部统一单调时钟
    RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
    if (_closeout_state.state == next_state) {
        return true; // idempotent no-op (不重复写时间/累加 retry_count)
    }
    if (!_closeout_state.canTransitionTo(next_state)) {
        WTSLogger::warn("[CLOSEOUT] Invalid state transition: {} -> {}",
                        static_cast<int>(_closeout_state.state),
                        static_cast<int>(next_state));
        return false;
    }

    const uint64_t now_steady = monotonicNowMs();
    _closeout_state.state = next_state;

    switch (next_state) {
    case CloseoutSub::TRIGGERED:
        _closeout_state.trigger_time = now_steady;
        break;
    case CloseoutSub::DRAINING:
        _closeout_state.flatten_start = now_steady;
        break;
    case CloseoutSub::COMPLETED:
        _closeout_state.complete_time = now_steady;
        break;
    case CloseoutSub::FAILED:
        _closeout_state.fail_time = now_steady;
        _closeout_state.retry_count++;
        break;
    case CloseoutSub::RETRYING:
        break;
    default:
        break;
    }

    return true;
}

void FutuRiskMonitor::markCloseoutTriggered(uint64_t timestamp)
{
    (void)timestamp;
    bool changed = false;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        const CloseoutSub prev = _closeout_state.state;
        if (transitionCloseoutSub(CloseoutSub::TRIGGERED, 0) && prev != CloseoutSub::TRIGGERED)
            changed = true;
    }
    if (changed) {
        pauseQuoting();
        broadcastAlert("CLOSEOUT_TRIGGERED", "Closeout state: TRIGGERED (steady clock)");
    }
}

void FutuRiskMonitor::markCloseoutDraining(uint64_t timestamp)
{
    (void)timestamp;
    bool changed = false;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        const CloseoutSub prev = _closeout_state.state;
        if (transitionCloseoutSub(CloseoutSub::DRAINING, 0) && prev != CloseoutSub::DRAINING)
            changed = true;
    }
    if (changed)
        broadcastAlert("CLOSEOUT_DRAINING", "Closeout state: DRAINING (steady clock)");
}

void FutuRiskMonitor::markCloseoutCompleted(uint64_t timestamp)
{
    (void)timestamp;
    bool changed = false;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        const CloseoutSub prev = _closeout_state.state;
        if (transitionCloseoutSub(CloseoutSub::COMPLETED, 0) && prev != CloseoutSub::COMPLETED) {
            changed = true;
            // 标记夜盘 closeout 已完成，防止同夜重触发; 是否 reset 由 Orchestrator 跨 section 控制
            if (_closeout_state.is_night_closeout)
                _closeout_state.night_closeout_done = true;
            _closeout_state.closeout_unresolved_final = false;
        }
    }
    if (changed)
        broadcastAlert("CLOSEOUT_COMPLETED", "Closeout state: COMPLETED (steady clock)");
}

void FutuRiskMonitor::markCloseoutFailed(uint64_t timestamp)
{
    (void)timestamp;
    bool changed = false;
    CloseoutSubInfo info;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        const CloseoutSub prev = _closeout_state.state;
        if (transitionCloseoutSub(CloseoutSub::FAILED, 0) && prev != CloseoutSub::FAILED) {
            changed = true;
            info = _closeout_state;
        }
    }
    if (changed) {
        if (info.retry_count >= info.max_retries) {
            broadcastAlert("CLOSEOUT_FAILED",
                           fmt::format("Closeout FAILED (retries exhausted: {}/{}), manual intervention required",
                                       info.retry_count, info.max_retries));
        } else {
            broadcastAlert("CLOSEOUT_FAILED",
                           fmt::format("Closeout FAILED (retry {}/{}), will retry in {}ms",
                                       info.retry_count, info.max_retries, info.retry_interval_ms));
        }
    }
}

void FutuRiskMonitor::markCloseoutUnresolvedFinal(const std::string& detail)
{
    bool emit = false;
    std::string msg;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        if (_closeout_state.state != CloseoutSub::FAILED)
            return;
        if (!_closeout_state.max_retry_reported) {
            _closeout_state.max_retry_reported = true;
            _closeout_state.closeout_unresolved_final = true;
            emit = true;
            msg = fmt::format("Closeout FAILED_FINAL unresolved at session close (retry {}/{}, detail={}), "
                              "manual intervention required (no further auto-retry until session reset)",
                              _closeout_state.retry_count, _closeout_state.max_retries,
                              detail.empty() ? std::string("session-ended") : detail);
        } else {
            _closeout_state.closeout_unresolved_final = true;
        }
    }
    if (emit) {
        WTSLogger::error("[CLOSEOUT] {}", msg);
        broadcastAlert("CLOSEOUT_FAILED_FINAL", msg);
    }
}

bool FutuRiskMonitor::checkCloseoutRetry(uint64_t current_time_ms)
{
    (void)current_time_ms; // CORE-11c: 外部时间戳仅兼容签名, 退避比较一律用内部单调时钟
    bool do_retry = false;
    bool exhausted_first = false;
    CloseoutSubInfo info;
    uint64_t elapsed = 0;
    {
        RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
        if (_closeout_state.state != CloseoutSub::FAILED)
            return false;

        if (_closeout_state.retry_count >= _closeout_state.max_retries) {
            if (!_closeout_state.max_retry_reported) {
                _closeout_state.max_retry_reported = true;
                exhausted_first = true;
                info = _closeout_state;
            }
            return false;
        }

        const uint64_t now_steady = monotonicNowMs();
        // 同域单调时钟且带回跳保护: now >= fail_time 才允许差值比较
        elapsed = (now_steady >= _closeout_state.fail_time) ? (now_steady - _closeout_state.fail_time) : 0;
        if (elapsed < _closeout_state.retry_interval_ms)
            return false;

        if (transitionCloseoutSub(CloseoutSub::RETRYING, 0)) {
            do_retry = true;
            info = _closeout_state;
        }
    }

    if (exhausted_first) {
        WTSLogger::error("[CLOSEOUT] Max retries ({}) exhausted, entering FAILED_FINAL — manual intervention required",
                         info.max_retries);
        broadcastAlert("CLOSEOUT_FAILED_FINAL",
                       fmt::format("Closeout retries exhausted ({}/{}) fail_time_steady_ms={}, "
                                   "manual intervention required (state latched FAILED_FINAL, "
                                   "no further auto-retry until session reset)",
                                   info.retry_count, info.max_retries, info.fail_time));
    }
    if (do_retry) {
        broadcastAlert("CLOSEOUT_RETRYING",
                       fmt::format("Closeout retry {}/{} (interval {}ms satisfied, elapsed={}ms)",
                                   info.retry_count, info.max_retries, info.retry_interval_ms, elapsed));
        return true;
    }
    return false;
}

bool FutuRiskMonitor::checkCloseout(uint32_t currentTime, uint32_t closeTime)
{
    // 先在锁内判定窗口与标志位, 再在锁外执行 mark/pause/broadcast
    bool did_night = false;
    bool did_day = false;
    uint32_t currentHour = 0, currentMin = 0, closeHour = 15, closeMin = 15, nightCloseHour = 0, nightCloseMin = 0;
    bool is_overnight = false;
    {
        RecursiveSpinGuard _g(_halt_domain_lock);
        if (_closeout_state.state == CloseoutSub::COMPLETED || _closeout_state.state == CloseoutSub::FAILED)
            return false;

        if (!SessionPhaseManager::parseHhmm(currentTime, currentHour, currentMin)) {
            WTSLogger::warn("[RISK] Invalid current time format: {}", currentTime);
            return false;
        }

        // --- 触发点1: 夜盘收盘 ---
        if (!_closeout_state.night_closeout_done &&
            SessionPhaseManager::inNightCloseoutWindow(
                currentTime, _closeout_config.night_close_time, _closeout_config.night_minutes_before) &&
            _closeout_state.state == CloseoutSub::IDLE) {
            nightCloseHour = _closeout_config.night_close_time / 100;
            nightCloseMin = _closeout_config.night_close_time % 100;
            is_overnight = (nightCloseHour < 6);
            _closeout_state.is_night_closeout = true;
            did_night = transitionCloseoutSub(CloseoutSub::TRIGGERED, 0);
        }

        // --- 触发点2: 全天收盘 (白盘) ---
        if (!did_night &&
            SessionPhaseManager::inDayCloseoutWindow(currentTime, closeTime, _closeout_config.minutes_before) &&
            _closeout_state.state == CloseoutSub::IDLE) {
            if (closeTime < 10000) {
                closeHour = closeTime / 100;
                closeMin = closeTime % 100;
            } else {
                closeHour = closeTime / 10000;
                closeMin = (closeTime / 100) % 100;
            }
            if (closeHour > 23 || closeMin > 59) {
                closeHour = 15;
                closeMin = 15;
            }
            _closeout_state.is_night_closeout = false;
            _closeout_state.night_closeout_done = false;
            did_day = transitionCloseoutSub(CloseoutSub::TRIGGERED, 0);
        }
    } // 释放 _halt_domain_lock

    if (did_night) {
        pauseQuoting();
        if (is_overnight) {
            broadcastAlert("CLOSEOUT_TRIGGERED",
                           fmt::format("Night closeout triggered at {}:{:02d}, night close {}:{:02d}+1d, {} minutes before",
                                       currentHour, currentMin, nightCloseHour, nightCloseMin,
                                       _closeout_config.night_minutes_before));
        } else {
            broadcastAlert("CLOSEOUT_TRIGGERED",
                           fmt::format("Night closeout triggered at {}:{:02d}, night close {}:{:02d}, {} minutes before",
                                       currentHour, currentMin, nightCloseHour, nightCloseMin,
                                       _closeout_config.night_minutes_before));
        }
        return true;
    }
    if (did_day) {
        pauseQuoting();
        broadcastAlert("CLOSEOUT_TRIGGERED",
                       fmt::format("Day closeout window entered at {}:{:02d}, close time {}:{:02d}, {} minutes before",
                                   currentHour, currentMin, closeHour, closeMin, _closeout_config.minutes_before));
        return true;
    }

    return getCloseoutSub() != CloseoutSub::IDLE;
}

void FutuRiskMonitor::resetCloseout(bool force)
{
    RecursiveSpinGuard _g(_halt_domain_lock); // V8-R6/WS-A
    if (force || _closeout_state.canTransitionTo(CloseoutSub::IDLE)) {
        _closeout_state.state = CloseoutSub::IDLE;
        _closeout_state.trigger_time = 0;
        _closeout_state.flatten_start = 0;
        _closeout_state.complete_time = 0;
        _closeout_state.fail_time = 0;
        _closeout_state.retry_count = 0;
        _closeout_state.is_night_closeout = false;
        _closeout_state.max_retry_reported = false;
        _closeout_state.closeout_unresolved_final = false;
        // 跨 section 复位语义: Orchestrator 只在新的交易 section 复位 (如次日 09:00 / 夜盘 21:00),
        // 此时清 night_closeout_done 不会导致当夜重触发 (COMPLETED 保持到 09:00 已由 Orchestrator 保证),
        // 且能避免只开夜盘 closeout (白盘 closeout 关闭) 时次夜被陈旧 night_closeout_done 永久屏蔽。
        _closeout_state.night_closeout_done = false;
        if (!_trading_halted.load(std::memory_order_relaxed)) {
            _quoting_paused.store(false, std::memory_order_relaxed);
            _pause_timestamp = 0;
            _hrClear(HR_QUOTING_PAUSED);
        }
    } else {
        WTSLogger::warn("FutuRiskMonitor: resetCloseout blocked by state machine, "
                        "current state={} — cannot transition to IDLE",
                        static_cast<int>(_closeout_state.state));
    }
}

bool FutuRiskMonitor::resetCloseoutForNewSection()
{
    RecursiveSpinGuard _g(_halt_domain_lock);
    if (_closeout_state.state != CloseoutSub::FAILED)
        return false;
    // 专用跨 section 复位通道: 不改动公共 canTransitionTo 转移白名单 (普通 FAILED→IDLE 仍非法)
    _closeout_state.state = CloseoutSub::IDLE;
    _closeout_state.trigger_time = 0;
    _closeout_state.flatten_start = 0;
    _closeout_state.complete_time = 0;
    _closeout_state.fail_time = 0;
    _closeout_state.retry_count = 0;
    _closeout_state.is_night_closeout = false;
    _closeout_state.max_retry_reported = false;
    _closeout_state.closeout_unresolved_final = false;
    _closeout_state.night_closeout_done = false;
    if (!_trading_halted.load(std::memory_order_relaxed)) {
        _quoting_paused.store(false, std::memory_order_relaxed);
        _pause_timestamp = 0;
        _hrClear(HR_QUOTING_PAUSED);
    }
    WTSLogger::warn("[CLOSEOUT] resetCloseoutForNewSection: FAILED -> IDLE (residual confirmed flat, "
                    "retry/final latches cleared)");
    return true;
}

bool FutuRiskMonitor::resetCloseoutRetryBudgetForSection()
{
    RecursiveSpinGuard _g(_halt_domain_lock);
    if (_closeout_state.state != CloseoutSub::FAILED)
        return false;
    _closeout_state.retry_count = 0;
    _closeout_state.max_retry_reported = false;
    _closeout_state.closeout_unresolved_final = false;
    _closeout_state.fail_time = monotonicNowMs();
    WTSLogger::warn("[CLOSEOUT] resetCloseoutRetryBudgetForSection: retry budget reset once for new section "
                    "(interval={}ms, max_retries={})",
                    _closeout_state.retry_interval_ms, _closeout_state.max_retries);
    return true;
}

PreTradeDecision FutuRiskMonitor::checkPreTradePosition(const std::string& code,
                                                                       const FutuPortfolio* portfolio,
                                                                       const UnifiedOrderTracker* tracker,
                                                                       uint64_t now_ms) const
{
    // v3 软风控：不再 BLOCK，返回 utilization 让 Quoter 做 qty 衰减
    // A3: 委托 checkPreTradePositionImpl, 仅负责 ContractState 快照获取
    if (!portfolio)
        return PreTradeDecision{};

    ContractState cs_buf;
    const ContractState* cs = portfolio->getContractSnapshot(code, cs_buf) ? &cs_buf : nullptr;
    // 2026-08-19 语义边界: 不在此按 max_position 早退 — 风控/策略各自在 impl 内
    // 按自身口径设防 (风控=maxPosition, 策略=contract_max_delta), 避免硬顶未配时
    // 误伤策略库存调控输入.
    if (!cs)
        return PreTradeDecision{};

    return checkPreTradePositionImpl(code, cs, tracker, now_ms);
}

PreTradeDecision FutuRiskMonitor::checkPreTradePosition(const ContractState& cs,
                                                                       const UnifiedOrderTracker* tracker,
                                                                       uint64_t now_ms) const
{
    // A3: 复用 TickContext.cs 快照 (processTick 入口 preCheck 已 getContractSnapshot),
    //     消除每 tick checkPreTradePosition 的重复递归锁+ContractState 拷贝
    return checkPreTradePositionImpl(cs.code, &cs, tracker, now_ms);
}

PreTradeDecision FutuRiskMonitor::checkPreTradePositionImpl(const std::string& code,
                                                                           const ContractState* cs,
                                                                           const UnifiedOrderTracker* tracker,
                                                                           uint64_t now_ms) const
{
    PreTradeDecision result;
    double pending_buy = tracker ? tracker->getPendingBuyQtyAllSources(code) : 0;
    double pending_sell = tracker ? tracker->getPendingSellQtyAllSources(code) : 0;
    // §3-8 (2026-12-24): 单拍只计算一次 log_soft 预算并同时传给风控/策略两段共享,
    // 修复原两段各自加锁重算导致第二段恒拿到 false、[STRATEGY] delta cap 告警永不打印的问题。
    const int log_soft_hint = computeSoftWarnLogOnce(code) ? 1 : 0;
    result.risk = checkHardPositionRisk(code, cs, pending_buy, pending_sell, now_ms, log_soft_hint);
    result.strategy = computeInventoryStrategyInputs(code, cs, pending_buy, pending_sell, log_soft_hint);
    return result;
}

bool FutuRiskMonitor::computeSoftWarnLogOnce(const std::string& code) const
{
    const uint64_t soft_now = _current_time.load(std::memory_order_relaxed);
    SpinLockGuard _g(_soft_warn_lock);
    uint64_t& last_soft = _last_soft_warn_ms[code];
    const bool log_soft = (soft_now < last_soft || soft_now - last_soft >= WARN_THROTTLE_MS);
    if (log_soft)
        last_soft = soft_now;
    return log_soft;
}

RiskVerdict FutuRiskMonitor::checkHardPositionRisk(const std::string& code,
                                                  const ContractState* cs,
                                                  double pending_buy,
                                                  double pending_sell,
                                                  uint64_t now_ms,
                                                  int log_soft_hint) const
{
    RiskVerdict risk;
    // === B+: zombie 撤单升级闩锁 - zombie 单悬而未决, 暂停该合约全部报单 ===
    // (独立于 maxPosition 闸门: 即使未配硬顶, zombie 风险也必须停牌)
    // B+ 修复(P1-1): 数据/交易线程并发读, 自旋锁保护
    {
        SpinLockGuard _g(_zombie_halt_lock);
        if (_zombie_halt.count(code) > 0) {
            risk.halt_quoting = true;
        }
    }

    if (!cs)
        return risk;

    // 同侧连续成交熔断（风控层硬闸门，按合约独立计数）:
    // §4.5-3 修正: 独立于 maxPosition 是否配置 (原代码 max_position<=0 早退会连带跳过 side_pause 与 pending_drain)。
    // 该合约该侧处于暂停期 -> 禁止报价（cancelAll + 不挂新单），到期自动恢复。
    // now_ms 为交易所时钟 (replay 基准, 与 onSideFill 写入一致), 0 = 不启用查询。
    if (now_ms > 0) {
        // V8-R1: 熔断器本身不分方向 (isPaused 无 side 参数), 同侧触发即暂停
        // 全合约报价, cancelAll 也是全撤 — 两字段镜像同一合约级状态属有意
        // 为之, 非每侧独立暂停。若未来需要分侧语义需先给 breaker 加方向维度。
        risk.side_pause_bid = _side_fill_breaker.isPaused(code, now_ms);
        risk.side_pause_ask = risk.side_pause_bid;
    }

    // B+ 修复(P1-1): 告警节流表双线程读改写, 自旋锁保护;
    // checkPreTradePositionImpl 同拍传入 log_soft_hint 时不重复消费节流预算 (hint<0 独立调用时自算一次)
    const bool log_soft = (log_soft_hint >= 0) ? (log_soft_hint != 0) : computeSoftWarnLogOnce(code);

    // === Pending OrderFilter: per-side pending qty drain (风险层) ===
    if (_max_pending_per_side > 0) {
        if (pending_buy > _max_pending_per_side) {
            risk.pending_drain_bid = true;
            if (log_soft) {
                _pending_drain_warn_count.fetch_add(1, std::memory_order_relaxed);
                WTSLogger::warn("[RISK] {} PENDING_DRAIN: pending_buy={:.0f} > {:.0f} -> drain bid",
                                code,
                                pending_buy,
                                _max_pending_per_side);
            }
        }
        if (pending_sell > _max_pending_per_side) {
            risk.pending_drain_ask = true;
            if (log_soft) {
                _pending_drain_warn_count.fetch_add(1, std::memory_order_relaxed);
                WTSLogger::warn("[RISK] {} PENDING_DRAIN: pending_sell={:.0f} > {:.0f} -> drain ask",
                                code,
                                pending_sell,
                                _max_pending_per_side);
            }
        }
    }

    // === halt_quoting: 风控措施 (净头寸硬停止) ===
    // 触发依据: 净头寸 (cs->position 为 strategy book net) 严格超过 maxPosition.
    // 动作: 暂停该合约全部报单 (Quoter 入口 cancelAll + 不再挂新单).
    // 恢复: 每 tick 重估, 净头寸回落到 maxPosition 以内自动恢复; 减仓依赖 closeout 或人工介入.
    if (cs->max_position > 0 && std::abs(cs->position) > cs->max_position) {
        risk.halt_quoting = true;
    }

    return risk;
}

StrategyInputs FutuRiskMonitor::computeInventoryStrategyInputs(const std::string& code,
                                                               const ContractState* cs,
                                                               double pending_buy,
                                                               double pending_sell,
                                                               int log_soft_hint) const
{
    StrategyInputs strategy;
    // 策略库存调控 = delta 口径 (2026-08-19 语义边界原则):
    //   分子 = 同向 delta + 同向 pending×hedge_ratio, 分母 = contract_max_delta (delta 软限).
    //   maxPosition 是风控硬顶, 只用于 RiskVerdict (checkHardPositionRisk), 不参与此函数.
    if (!cs || cs->contract_max_delta <= 0)
        return strategy;

    const double delta = cs->delta(); // position * hedge_ratio
    const double hr = cs->hedge_ratio;
    double projected_long = (delta > 0 ? delta : 0) + pending_buy * hr;
    double projected_short = (delta < 0 ? std::abs(delta) : 0) + pending_sell * hr;

    strategy.long_delta_util = projected_long / cs->contract_max_delta;
    strategy.short_delta_util = projected_short / cs->contract_max_delta;

    // 热路径告警限频：per-contract 软告警 (cap/block_add), 与风控 pending_drain 共享单拍 log_soft 预算
    const bool log_soft = (log_soft_hint >= 0) ? (log_soft_hint != 0) : computeSoftWarnLogOnce(code);

    // v3: delta util >= 1.0 时只设 obligation 标志，不阻断；Quoter 负责
    //     (A) 加仓侧 qty 指数衰减 (util接近1时qty→0)
    //     (B) 减仓侧强制义务报价 (≥10手/≤10ticks)
    if (strategy.long_delta_util >= 1.0) {
        strategy.force_ask_obligation = true;
        if (log_soft) {
            _strategy_cap_warn_count.fetch_add(1, std::memory_order_relaxed);
            WTSLogger::warn("[STRATEGY] {} LONG delta cap reached: delta={:.0f} pending_buy={:.0f} proj_long={:.0f}/{:.0f} "
                            "(util={:.2f}) → ASK obligation",
                            code,
                            delta,
                            pending_buy,
                            projected_long,
                            cs->contract_max_delta,
                            strategy.long_delta_util);
        }
    }
    if (strategy.short_delta_util >= 1.0) {
        strategy.force_bid_obligation = true;
        if (log_soft) {
            _strategy_cap_warn_count.fetch_add(1, std::memory_order_relaxed);
            WTSLogger::warn("[STRATEGY] {} SHORT delta cap reached: delta={:.0f} pending_sell={:.0f} proj_short={:.0f}/{:.0f} "
                            "(util={:.2f}) → BID obligation",
                            code,
                            delta,
                            pending_sell,
                            projected_short,
                            cs->contract_max_delta,
                            strategy.short_delta_util);
        }
    }

    // === block_add: 策略库存管理 (仅 flexible 加仓侧, 非风控措施) ===
    // obligation 加仓侧由被动价承担 (obligation_max_spread_ticks), 不在此阻断.
    // 阈值 = contract_max_delta × positionHardBlockRatio (delta 口径; 配置键名保留兼容).
    if (_rate_limits.position_hard_block_ratio > 0) {
        double abs_delta = std::abs(delta);
        double hard_threshold = cs->contract_max_delta * _rate_limits.position_hard_block_ratio;
        if (abs_delta >= hard_threshold) {
            if (delta > 0) {
                strategy.block_add_long = true;
            } else {
                strategy.block_add_short = true;
            }
            if (log_soft) {
                _strategy_cap_warn_count.fetch_add(1, std::memory_order_relaxed);
                WTSLogger::warn("[STRATEGY] {} BLOCK_ADD: delta={:.0f} >= {:.0f}*{:.2f} -> flexible stop adding {} (inventory management)",
                                code,
                                delta,
                                cs->contract_max_delta,
                                _rate_limits.position_hard_block_ratio,
                                delta > 0 ? "long(bid)" : "short(ask)");
            }
        }
    }

    return strategy;
}

} // namespace futu
