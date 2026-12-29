/*!
 * \file CloseoutExecutor.cpp
 * \brief CloseoutExecutor implementation — CORE-02 per-contract pure flatten + explicit hedge-delta mode
 */
#include "closeout/CloseoutExecutor.h"
#include "order/UnifiedOrderTracker.h"
#include "core/FutuPortfolio.h"
#include "order/OrderIdUtils.h"
#include "infra/FutuTime.h"
#include "closeout/SessionPhaseManager.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../Includes/WTSDataDef.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/TimeUtils.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace futu
{

CloseoutExecutor::CloseoutExecutor() = default;

uint64_t CloseoutExecutor::monotonicNowMs() const
{
    std::function<uint64_t()> fn;
    std::function<uint64_t()> rfn;
    {
        std::lock_guard<std::mutex> lk(_clock_mtx);
        fn = _clock_fn;
        rfn = _replay_clock_fn;
    }
    if (fn)
        return fn(); // 单测显式注入恒最高优先
    if (rfn) {
        // 报告遗留一-4: 回测装配回放时钟 — 内部 drain/settle/timeout/backoff 均经 monotonicNowMs 读取, 域内自洽;
        // 下限钳制 >=1ms 避免与 _settle_quiet_since/_prev_round_ts/_drain_force_deadline 的 0 哨兵混淆
        const uint64_t v = rfn();
        return v > 0 ? v : 1;
    }
    return steadyNowMs();
}

void CloseoutExecutor::setReplayClockSource(std::function<uint64_t()> clock_fn)
{
    std::lock_guard<std::mutex> lk(_clock_mtx);
    _replay_clock_fn = std::move(clock_fn);
}

void CloseoutExecutor::setMonotonicClockForTest(std::function<uint64_t()> clock_fn)
{
    std::lock_guard<std::mutex> lk(_clock_mtx);
    _clock_fn = std::move(clock_fn);
}

void CloseoutExecutor::start(wtp::IUftStraCtx* ctx, const char* code, uint64_t close_time_ms, double hedge_ratio)
{
    RecursiveSpinGuard _io(_io_lock);
    _phase = CloseoutSub::DRAINING;
    std::strncpy(_code, code ? code : "", sizeof(_code) - 1);
    _code[sizeof(_code) - 1] = '\0';
    _close_time_ms = close_time_ms;
    _hedge_ratio = hedge_ratio;
    _remaining = 0;
    _total_to_hedge = 0;
    _initial_total_to_flat = 0;
    _total_filled = 0;
    _inflight_qty = 0;
    _sweep_done = false;
    _prev_round_pos = 0;
    _prev_round_ts = 0;
    _prev_round_qty = 0;
    _rounds.clear();
    _consecutive_zero_fills = 0;
    _settle_quiet_since = 0;
    _drain_cancel_sent = false;
    _drain_force_deadline = 0;
    _next_attempt_steady_ms = 0;

    _tasks.clear();
    _tracked_orders.clear();
    _released_ids.clear();
    _self_cancelled_ids.clear();
    _cancel_grace_deadline.clear();
    _per_contract_last_abs_sum = -1.0;

    // CORE-11c: 所有内部计时用单调时钟 steadyNowMs, 不读 snap.timestamp_ms 或外部 epoch
    const uint64_t now_steady = monotonicNowMs();
    _drain_start_ts = now_steady;
    _start_ts = now_steady;

    // 把配置收盘时刻 (ms-of-day) 一次性换算为 steady 截止时刻, 后续 time_left 只做同域差值
    uint32_t h = 0, m = 0;
    uint64_t cur_ms_day = 0;
    bool have_day_time = false;
    if (ctx) {
        uint32_t t = ctx->stra_get_time();
        uint32_t sec = ctx->stra_get_secs() / 1000;
        if (sec > 59) sec = 0;
        if (SessionPhaseManager::parseHhmm(t, h, m)) {
            cur_ms_day = static_cast<uint64_t>(h) * 3600000ULL + static_cast<uint64_t>(m) * 60000ULL +
                         static_cast<uint64_t>(sec) * 1000ULL;
            have_day_time = true;
        }
    }
    if (!have_day_time) {
        uint32_t d = 0, at = 0;
        // TimeUtils::getDateTime 输出 HHMMSSmmm (ms 部分含在 at%1000)
        TimeUtils::getDateTime(d, at);
        cur_ms_day = linearMsOfDay(at);
        h = at / 10000000U;
        m = (at / 100000U) % 100U;
    }
    int64_t delta_ms = static_cast<int64_t>(close_time_ms) - static_cast<int64_t>(cur_ms_day);
    // 凌晨收盘 (如 01:00) 而当前在 21:55 → 跨日加 24h; 已过的当日收盘不加 24h (time_left=0 立即 SWEEP)
    if (delta_ms < 0 && close_time_ms < 12ULL * 3600000ULL && cur_ms_day >= 18ULL * 3600000ULL)
        delta_ms += 86400000LL;
    if (delta_ms < 0)
        delta_ms = 0;
    _close_time_steady_deadline = now_steady + static_cast<uint64_t>(delta_ms);

    ensurePerContractTasks();

    WTSLogger::info("CloseoutExecutor[{}] START: mode={}, anchor={}, close_time_ms_of_day={}, hedge_ratio={}, "
                    "time_left_ms={}",
                    (void*)this, _cfg.hedge_delta_only ? "hedge_delta_only" : "per_contract_flatten",
                    _code, close_time_ms, hedge_ratio, computeTimeLeftMs(now_steady));
}

void CloseoutExecutor::reset()
{
    RecursiveSpinGuard _io(_io_lock);
    _reject_cursor_flipped_ids.clear();
    _phase = CloseoutSub::IDLE;
    _remaining = 0;
    _total_to_hedge = 0;
    _initial_total_to_flat = 0;
    _total_filled = 0;
    _inflight_qty = 0;
    _settle_quiet_since = 0;
    _drain_cancel_sent = false;
    _drain_force_deadline = 0;
    _next_attempt_steady_ms = 0;
    _sweep_done = false;
    _prev_round_pos = 0;
    _prev_round_ts = 0;
    _prev_round_qty = 0;
    _code[0] = '\0';
    _rounds.clear();
    _consecutive_zero_fills = 0;
    _tasks.clear();
    _tracked_orders.clear();
    _released_ids.clear();
    _self_cancelled_ids.clear();
    _cancel_grace_deadline.clear();
    _close_time_steady_deadline = 0;
    _per_contract_last_abs_sum = -1.0;
}

void CloseoutExecutor::run(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap)
{
    RecursiveSpinGuard _io(_io_lock);
    if (_phase == CloseoutSub::IDLE || _phase == CloseoutSub::COMPLETED || _phase == CloseoutSub::FAILED)
        return;

    switch (_phase) {
    case CloseoutSub::DRAINING:
        handleDraining(ctx, snap);
        if (_phase == CloseoutSub::ASSESSING) {
            handleAssessing(ctx, snap);
            if (_phase == CloseoutSub::EXECUTING)
                handleExecuting(ctx, snap);
        }
        break;

    case CloseoutSub::ASSESSING:
        handleAssessing(ctx, snap);
        if (_phase == CloseoutSub::EXECUTING)
            handleExecuting(ctx, snap);
        break;

    case CloseoutSub::EXECUTING:
        handleExecuting(ctx, snap);
        break;

    default:
        break;
    }
}

//==========================================================================
// Phase 1: DRAIN (所有时间比较 steady 域)
//==========================================================================
bool CloseoutExecutor::handleDraining(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap)
{
    (void)snap;
    const uint64_t now_ms = monotonicNowMs();
    if (_drain_start_ts == 0) {
        _drain_start_ts = now_ms;
        _start_ts = now_ms;
    }
    const uint64_t elapsed = (now_ms >= _drain_start_ts) ? (now_ms - _drain_start_ts) : 0;

    bool drain_ok = false;
    if (_tracker) {
        drain_ok = (_tracker->getOrderCount() == 0);
        if (drain_ok && _router) {
            // now_ms 传 0 时由 Router 内部 clockNowMsLocked() 同域时钟自动启用宽限期计数 (防撤单 ack 前代际重叠)
            drain_ok = (_router->getActiveCountBySource(Source::ARBITRAGE, 0) == 0 &&
                        _router->getActiveCountBySource(Source::HEDGING, 0) == 0 &&
                        _router->getActiveCountBySource(Source::CLOSEOUT, 0) == 0);
        }
    } else {
        drain_ok = true;
    }

    if (drain_ok) {
        WTSLogger::info("CloseoutExecutor[{}] DRAIN complete after {}ms", (void*)this, elapsed);
        _phase = CloseoutSub::ASSESSING;
        if (_risk_monitor)
            _risk_monitor->transitionCloseoutSub(CloseoutSub::ASSESSING, 0);
        return true;
    }

    if (elapsed >= _cfg.drain_timeout_ms) {
        if (!_drain_cancel_sent) {
            WTSLogger::warn("CloseoutExecutor[{}] DRAIN timeout after {}ms — issuing cancel sweep", (void*)this, elapsed);
            if (_router && ctx) {
                _router->cancelAllBySource(ctx, Source::ARBITRAGE);
                _router->cancelAllBySource(ctx, Source::HEDGING);
                _router->cancelAllBySource(ctx, Source::CLOSEOUT);
            }
            _drain_cancel_sent = true;
            _drain_force_deadline = _drain_start_ts + 2ULL * _cfg.drain_timeout_ms;
            return false;
        }
        if (_drain_force_deadline == 0 || now_ms < _drain_force_deadline)
            return false;

        WTSLogger::error("CloseoutExecutor[{}] DRAIN force-proceed at 2x timeout ({}ms)", (void*)this, elapsed);
        _phase = CloseoutSub::ASSESSING;
        if (_risk_monitor)
            _risk_monitor->transitionCloseoutSub(CloseoutSub::ASSESSING, 0);
        return true;
    }

    return false;
}

//==========================================================================
// Phase 2: ASSESS
//==========================================================================
void CloseoutExecutor::handleAssessing(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap)
{
    if (!_portfolio) {
        failExecutor("portfolio null at ASSESS");
        return;
    }

    if (!_cfg.hedge_delta_only) {
        handlePerContractAssess(ctx);
        return;
    }

    // 显式 opt-in 旧 anchor-delta 对冲路径: 只中和组合 delta 会保留双腿, 不作为 flattenPosition 默认
    double net_delta = _portfolio->getNetDelta();
    if (std::abs(_hedge_ratio) < 1e-9) {
        WTSLogger::error("CloseoutExecutor[{}] ASSESS(hedge_delta_only): invalid hedge_ratio={}",
                         (void*)this, _hedge_ratio);
        failExecutor("invalid hedge_ratio in hedge_delta_only mode");
        return;
    }

    _remaining = -net_delta / _hedge_ratio;
    applyCloseOnlyCap(ctx, _remaining);
    _total_to_hedge = std::abs(_remaining);
    _initial_total_to_flat = _total_to_hedge;

    if (std::abs(_remaining) < 0.5) {
        complete();
        return;
    }

    _phase = CloseoutSub::EXECUTING;
    if (_risk_monitor)
        _risk_monitor->transitionCloseoutSub(CloseoutSub::EXECUTING, 0);
    _prev_round_pos = _remaining;
    _prev_round_ts = monotonicNowMs();
    (void)snap;
}

void CloseoutExecutor::handlePerContractAssess(wtp::IUftStraCtx* ctx)
{
    (void)ctx;
    ensurePerContractTasks();
    double total_abs_diff = 0.0;
    bool all_target = true;
    for (const auto& c : _portfolio->getAllContractsSnapshot()) {
        const double diff = c.position - c.target_position;
        total_abs_diff += std::abs(diff);
        if (std::abs(diff) >= 0.5)
            all_target = false;
    }
    _remaining = total_abs_diff;
    _total_to_hedge = total_abs_diff;
    _initial_total_to_flat = total_abs_diff;
    _per_contract_last_abs_sum = total_abs_diff;

    std::unordered_map<std::string, double> bmap, smap;
    computeInflightByContract(bmap, smap);
    bool any_inflight = false;
    for (const auto& kv : bmap) if (kv.second > 0.5) { any_inflight = true; break; }
    if (!any_inflight) for (const auto& kv : smap) if (kv.second > 0.5) { any_inflight = true; break; }

    if (all_target && !any_inflight) {
        complete();
        return;
    }

    _phase = CloseoutSub::EXECUTING;
    if (_risk_monitor)
        _risk_monitor->transitionCloseoutSub(CloseoutSub::EXECUTING, 0);
    _prev_round_ts = monotonicNowMs();
    WTSLogger::warn("CloseoutExecutor[{}] ASSESS per-contract flatten: total_abs_diff={:.1f} lots across non-target legs, "
                    "entering EXECUTING (target=target_position)", (void*)this, total_abs_diff);
}

void CloseoutExecutor::ensurePerContractTasks()
{
    if (!_portfolio)
        return;
    for (const auto& c : _portfolio->getAllContractsSnapshot()) {
        auto it = _tasks.find(c.code);
        if (it == _tasks.end()) {
            ContractFlattenTask t;
            t.code = c.code;
            t.target_position = c.target_position;
            t.remaining_qty = c.target_position - c.position;
            _tasks.emplace(c.code, std::move(t));
        } else {
            it->second.target_position = c.target_position;
            it->second.remaining_qty = c.target_position - c.position;
        }
    }
}

//==========================================================================
// Inflight reconcile / terminal release / timeout (CORE-07 / CORE-08)
//==========================================================================
void CloseoutExecutor::reconcileInflight(wtp::IUftStraCtx* ctx, uint64_t now_steady)
{
    // 过期撤单宽限期满 → 不再把 router 残留项计入未跟踪在途 (防 ack 丢失永久占额)
    for (auto it = _cancel_grace_deadline.begin(); it != _cancel_grace_deadline.end();) {
        if (now_steady >= it->second) {
            _released_ids.insert(it->first);
            it = _cancel_grace_deadline.erase(it);
        } else {
            ++it;
        }
    }

    std::unordered_map<uint32_t, bool> router_has;
    if (_router) {
        for (const auto& o : _router->getAllOrdersBySourceIncludingPending(Source::CLOSEOUT)) {
            if (futu::isValidLocalId(o.localid))
                router_has[o.localid] = true;
        }
    }

    std::vector<uint32_t> finished_ids;
    std::vector<uint32_t> timeout_ids;
    std::vector<std::string> settled_codes;

    for (auto& kv : _tracked_orders) {
        TrackedCloseOrder& ord = kv.second;
        const bool in_router = (router_has.find(kv.first) != router_has.end());
        if (in_router) {
            ord.seen_in_router = true;
        } else if (ord.seen_in_router) {
            // 曾进入 router 活跃表后被移除 = OrderRouter::onOrderDone 已触发终态 (成交/撤成)
            finished_ids.push_back(kv.first);
            settled_codes.push_back(ord.code);
            continue;
        }

        const uint64_t since = (ord.last_progress_steady_ms > 0) ? ord.last_progress_steady_ms : ord.submit_steady_ms;
        const uint64_t age = (now_steady >= since) ? (now_steady - since) : 0;
        if (age >= _cfg.inflight_timeout_ms) {
            timeout_ids.push_back(kv.first);
            settled_codes.push_back(ord.code);
        }
    }

    for (uint32_t id : finished_ids) {
        _tracked_orders.erase(id);
        _released_ids.insert(id);
    }

    if (!timeout_ids.empty()) {
        WTSLogger::warn("CloseoutExecutor[{}] {} closeout inflight orders timed out (>= {}ms) — cancel CLOSEOUT source & reset inflight",
                        (void*)this, timeout_ids.size(), _cfg.inflight_timeout_ms);
        if (_router && ctx)
            _router->cancelAllBySource(ctx, Source::CLOSEOUT);
        for (uint32_t id : timeout_ids) {
            auto it = _tracked_orders.find(id);
            std::string code;
            if (it != _tracked_orders.end()) {
                code = it->second.code;
                _tracked_orders.erase(it);
            }
            _self_cancelled_ids.insert(id);
            _cancel_grace_deadline[id] = now_steady + OrderRouter::PENDING_CANCEL_GRACE_MS;
            auto tit = _tasks.find(code);
            if (tit != _tasks.end()) {
                tit->second.retry_count++;
                tit->second.next_attempt_steady_ms = now_steady + std::max<uint32_t>(50U, _cfg.retry_backoff_ms);
                if (tit->second.cover_today_comm)
                    tit->second.cover_today_prefer = !tit->second.cover_today_prefer;
            }
        }
        _consecutive_zero_fills++;
    }

    for (const auto& code : settled_codes) {
        auto tit = _tasks.find(code);
        if (tit != _tasks.end())
            markTaskSettleWindow(code, now_steady);
    }

    syncLegacyInflightFromTracked();
    refreshTaskInflightFields(now_steady);
}

void CloseoutExecutor::computeInflightByContract(std::unordered_map<std::string, double>& buy_qty,
                                                 std::unordered_map<std::string, double>& sell_qty) const
{
    buy_qty.clear();
    sell_qty.clear();
    std::unordered_set<uint32_t> counted;

    // 1) 本地有效跟踪单 (不重复计 router 中同 id)
    for (const auto& kv : _tracked_orders) {
        const TrackedCloseOrder& ord = kv.second;
        counted.insert(ord.localid);
        const double q = ord.left_qty > 0.0 ? ord.left_qty : 0.0;
        if (q <= 0.0)
            continue;
        if (ord.is_buy)
            buy_qty[ord.code] += q;
        else
            sell_qty[ord.code] += q;
    }

    // 2) router 中未被本地跟踪覆盖的有效 CLOSEOUT 单 (保守防重)
    if (_router) {
        for (const auto& o : _router->getAllOrdersBySourceIncludingPending(Source::CLOSEOUT)) {
            if (!futu::isValidLocalId(o.localid))
                continue;
            if (counted.find(o.localid) != counted.end())
                continue;
            if (_released_ids.find(o.localid) != _released_ids.end())
                continue;
            // 本方超时撤单宽限内的 pending_cancel 仍计入; 其它外部 pending_cancel 不计为非终态阻塞
            const bool in_grace = (_cancel_grace_deadline.find(o.localid) != _cancel_grace_deadline.end());
            if (o.pending_cancel && !in_grace)
                continue;
            if (o.qty <= 0)
                continue;
            if (o.is_buy)
                buy_qty[o.code] += o.qty;
            else
                sell_qty[o.code] += o.qty;
        }
    }
}

bool CloseoutExecutor::allContractsAtTarget() const
{
    if (!_portfolio)
        return false;
    for (const auto& c : _portfolio->getAllContractsSnapshot()) {
        if (std::abs(c.position - c.target_position) >= 0.5)
            return false;
    }
    return true;
}

void CloseoutExecutor::refreshTaskInflightFields(uint64_t now_steady)
{
    std::unordered_map<std::string, double> bmap, smap;
    computeInflightByContract(bmap, smap);
    for (auto& kv : _tasks) {
        ContractFlattenTask& t = kv.second;
        const double q = bmap[t.code] + smap[t.code];
        if (q > 0.5 && t.inflight_qty <= 0.5)
            t.inflight_since_steady_ms = now_steady;
        t.inflight_qty = q;
        t.remaining_qty = t.target_position - (_portfolio ? (_portfolio->getPosition(t.code)) : 0.0);
    }
}

void CloseoutExecutor::markTaskSettleWindow(const std::string& code, uint64_t now_steady)
{
    auto it = _tasks.find(code);
    if (it != _tasks.end())
        it->second.settle_ready_steady_ms = now_steady + _cfg.settle_quiesce_ms;
}

double CloseoutExecutor::sumTrackedLeftQty() const
{
    double s = 0.0;
    for (const auto& kv : _tracked_orders)
        s += (kv.second.left_qty > 0.0 ? kv.second.left_qty : 0.0);
    return s;
}

void CloseoutExecutor::syncLegacyInflightFromTracked()
{
    _inflight_qty = sumTrackedLeftQty();
}

void CloseoutExecutor::notifyOrderTerminal(uint32_t localid, double leftQtyHint, bool isCancelOrReject, bool isReject)
{
    if (!futu::isValidLocalId(localid))
        return;
    RecursiveSpinGuard _io(_io_lock);
    const uint64_t now_s = monotonicNowMs();
    auto it = _tracked_orders.find(localid);

    if (isCancelOrReject) {
        std::string doneCode;
        if (it != _tracked_orders.end()) {
            doneCode = it->second.code;
            _tracked_orders.erase(it);
            markTaskSettleWindow(doneCode, now_s);
        }
        // 拍板修复 (强平逃生链): 明确拒单 (on_entrust false) 立即切换平今/平昨游标并允许下轮立即重试;
        // 纯事件驱动 (不解析错误码/文本), 且用 localid 去重防 on_entrust(false) 与伴生伪撤 on_order 双翻抵消。
        // 普通 FAK 自动撤/本方主动撤 isReject=false 不翻转游标, 避免未成交撤单误切今昨桶。
        if (isReject && !doneCode.empty() && _reject_cursor_flipped_ids.insert(localid).second) {
            if (_reject_cursor_flipped_ids.size() > 8192) {
                _reject_cursor_flipped_ids.clear();
                _reject_cursor_flipped_ids.insert(localid);
            }
            auto tit = _tasks.find(doneCode);
            if (tit != _tasks.end() && tit->second.cover_today_comm) {
                tit->second.cover_today_prefer = !tit->second.cover_today_prefer;
                tit->second.settle_ready_steady_ms = 0;
                tit->second.next_attempt_steady_ms = now_s;
                tit->second.retry_count++;
            }
        }
        _released_ids.insert(localid);
        _cancel_grace_deadline.erase(localid);
        syncLegacyInflightFromTracked();
        refreshTaskInflightFields(now_s);
        return;
    }

    // 非终态进度更新: leftQtyHint 为剩余未成交手数
    if (it != _tracked_orders.end()) {
        if (leftQtyHint <= 0.0) {
            const std::string code = it->second.code;
            _tracked_orders.erase(it);
            _released_ids.insert(localid);
            markTaskSettleWindow(code, now_s);
            syncLegacyInflightFromTracked();
        } else {
            const double capped = std::min(it->second.qty, leftQtyHint);
            it->second.left_qty = capped;
            it->second.last_progress_steady_ms = now_s;
        }
        refreshTaskInflightFields(now_s);
    }
}

void CloseoutExecutor::notifyCloseoutOrderEvent(uint32_t localid, bool isDone)
{
    if (!futu::isValidLocalId(localid))
        return;
    if (isDone) {
        notifyOrderTerminal(localid, 0.0, true);
        return;
    }
    RecursiveSpinGuard _io(_io_lock);
    auto it = _tracked_orders.find(localid);
    if (it != _tracked_orders.end())
        it->second.last_progress_steady_ms = monotonicNowMs();
}

bool CloseoutExecutor::isTrackedOrder(uint32_t localid) const
{
    if (!futu::isValidLocalId(localid))
        return false;
    RecursiveSpinGuard _io(_io_lock);
    return _tracked_orders.find(localid) != _tracked_orders.end();
}

bool CloseoutExecutor::wasSelfCancelledOrder(uint32_t localid) const
{
    RecursiveSpinGuard _io(_io_lock);
    return _self_cancelled_ids.find(localid) != _self_cancelled_ids.end();
}

double CloseoutExecutor::getTrackedInflightQty(const std::string& code) const
{
    RecursiveSpinGuard _io(_io_lock);
    double s = 0.0;
    for (const auto& kv : _tracked_orders) {
        if (code.empty() || kv.second.code == code)
            s += (kv.second.left_qty > 0.0 ? kv.second.left_qty : 0.0);
    }
    return s;
}

size_t CloseoutExecutor::getTrackedInflightCount() const
{
    RecursiveSpinGuard _io(_io_lock);
    return _tracked_orders.size();
}

CloseoutExecutor::ContractFlattenTask CloseoutExecutor::getFlattenTask(const std::string& code) const
{
    RecursiveSpinGuard _io(_io_lock);
    auto it = _tasks.find(code);
    return (it != _tasks.end()) ? it->second : ContractFlattenTask{};
}

void CloseoutExecutor::failExecutor(const char* reason)
{
    _phase = CloseoutSub::FAILED;
    WTSLogger::error("CloseoutExecutor[{}] FAILED: {}", (void*)this, reason ? reason : "");
    if (_risk_monitor) {
        const CloseoutSub st = _risk_monitor->getCloseoutSub();
        if (st != CloseoutSub::FAILED && st != CloseoutSub::COMPLETED)
            _risk_monitor->markCloseoutFailed(0);
    }
}

//==========================================================================
// Phase 3: EXECUTE
//==========================================================================
void CloseoutExecutor::handleExecuting(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap)
{
    if (!_cfg.hedge_delta_only) {
        handlePerContractExecuting(ctx, snap);
        return;
    }

    // === 显式 hedge_delta_only 旧对冲路径 (只中和组合 delta, 保留双腿) ===
    if (!_portfolio) {
        failExecutor("portfolio null in hedge_delta_only EXECUTING");
        return;
    }
    const uint64_t now_s = monotonicNowMs();
    reconcileInflight(ctx, now_s);

    std::unordered_map<std::string, double> bmap, smap;
    computeInflightByContract(bmap, smap);
    double total_active = 0.0;
    for (const auto& kv : bmap) total_active += kv.second;
    for (const auto& kv : smap) total_active += kv.second;

    if (total_active > 0.0 || sumTrackedLeftQty() > 0.0) {
        _settle_quiet_since = 0;
        _inflight_qty = total_active;
        return;
    }

    // 有上一批发出记录且刚归零 → 静止窗门禁 (steady 域)
    if (_inflight_qty > 0.0 || _prev_round_qty > 0.0) {
        if (_settle_quiet_since == 0)
            _settle_quiet_since = now_s;
        if (now_s < _settle_quiet_since || now_s - _settle_quiet_since < _cfg.settle_quiesce_ms)
            return;
        _inflight_qty = 0;
        _settle_quiet_since = 0;
        updateRoundFill(now_s);
        _prev_round_qty = 0; // 本轮静止窗已完成记账, 防重复记账
    }

    double net_delta = _portfolio->getNetDelta();
    _remaining = -net_delta / _hedge_ratio;
    applyCloseOnlyCap(ctx, _remaining);

    if (std::abs(_remaining) < 0.5) {
        _total_filled = _initial_total_to_flat;
        complete();
        return;
    }

    // 交易时段门: 非交易时段不发平仓/对冲委托
    if (!snap.is_trading_session)
        return;
    if (_next_attempt_steady_ms != 0 && now_s < _next_attempt_steady_ms)
        return;

    const uint32_t time_left_ms = computeTimeLeftMs(now_s);
    const double urgency = computeUrgency(now_s);
    PriceTier tier = selectTier(urgency, time_left_ms);
    if (_consecutive_zero_fills >= 2 && tier < PriceTier::SWEEP)
        tier = PriceTier::SWEEP;

    double batch_qty = calcBatchQty(_remaining, tier, snap.bid1_qty, snap.ask1_qty);
    if (batch_qty < 1.0 && tier < PriceTier::SWEEP) {
        tier = static_cast<PriceTier>(static_cast<int>(tier) + 1);
        batch_qty = calcBatchQty(_remaining, tier, snap.bid1_qty, snap.ask1_qty);
    }
    if (batch_qty < 1.0)
        return;

    batch_qty = std::floor(batch_qty);
    batch_qty = std::min(batch_qty, std::abs(_remaining));
    const double cap = _cfg.max_batch_size > 0 ? static_cast<double>(_cfg.max_batch_size) : 20.0;
    batch_qty = std::min(batch_qty, cap);
    if (batch_qty < 1.0)
        return;

    const bool is_buy = (_remaining > 0);
    double price = computePrice(tier, is_buy, snap.bid1, snap.ask1, snap.price_tick);
    if (snap.upper_limit > 0 && price > snap.upper_limit) price = snap.upper_limit;
    if (snap.lower_limit > 0 && price < snap.lower_limit) price = snap.lower_limit;
    if (price <= 0) {
        failExecutor("invalid legacy hedge price");
        return;
    }
    if (_cfg.use_fak) {
        if (is_buy && snap.ask1 > 0 && price < snap.ask1)
            price = snap.ask1;
        else if (!is_buy && snap.bid1 > 0 && price > snap.bid1)
            price = snap.bid1;
    }
    // 旧对冲路径同样加滑点地板/天花板保护, 防 3131 脏盘口深砸
    {
        const double tick = (snap.price_tick > 0 && std::isfinite(snap.price_tick)) ? snap.price_tick : 1.0;
        const double mid = (snap.bid1 > 0 && snap.ask1 > 0 && snap.bid1 <= snap.ask1)
                               ? (snap.bid1 + snap.ask1) * 0.5 : 0.0;
        const double ref = mid > 0 ? mid : (snap.last_price > 0 ? snap.last_price : ((snap.bid1 + snap.ask1) * 0.5));
        if (ref > 0) {
            const double slip = std::max(0.0, _cfg.max_slip_ticks) * tick;
            price = is_buy ? std::min(price, ref + slip) : std::max(price, ref - slip);
        }
    }
    if (snap.upper_limit > 0 && price > snap.upper_limit) price = snap.upper_limit;
    if (snap.lower_limit > 0 && price < snap.lower_limit) price = snap.lower_limit;

    const double sent_qty = submitHedgeOrder(ctx, is_buy, price, batch_qty);
    if (sent_qty > 0.0) {
        _inflight_qty = sent_qty;
        _prev_round_pos = _remaining;
        _prev_round_ts = now_s;
        _prev_round_tier = tier;
        _prev_round_qty = sent_qty;
        _next_attempt_steady_ms = now_s + _cfg.settle_quiesce_ms;
        if (tier == PriceTier::SWEEP)
            _sweep_done = true;
    } else {
        _inflight_qty = 0.0;
        _prev_round_qty = 0.0;
        _next_attempt_steady_ms = now_s + std::max<uint32_t>(50U, _cfg.retry_backoff_ms);
    }
}

double CloseoutExecutor::computeProtectedExitPrice(bool is_buy_close,
                                                  double bid1,
                                                  double ask1,
                                                  double last_price,
                                                  double tick_size,
                                                  double extra_chase_ticks,
                                                  double upper_limit,
                                                  double lower_limit) const
{
    const double tick = (tick_size > 0.0 && std::isfinite(tick_size)) ? tick_size : 1.0;
    const double slip = std::max(0.0, _cfg.max_slip_ticks) * tick;
    const bool last_ok = (last_price > 0.0 && std::isfinite(last_price));
    auto near_last = [&](double p) {
        return !last_ok || std::abs(p - last_price) / last_price <= 0.05;
    };
    // 若盘口某侧相对 last_price 偏离 >5% (如 3131 幽灵买一), 不让它污染 mid 把 ref 拉偏; 回退 last_price 作 ref
    const double mid = (bid1 > 0.0 && ask1 > 0.0 && std::isfinite(bid1) && std::isfinite(ask1) && bid1 <= ask1 &&
                        near_last(bid1) && near_last(ask1))
                           ? (bid1 + ask1) * 0.5 : 0.0;
    double ref = mid;
    if (ref <= 0.0 && last_ok)
        ref = last_price;
    if (ref <= 0.0)
        ref = (is_buy_close ? (ask1 > 0 ? ask1 : bid1) : (bid1 > 0 ? bid1 : ask1));

    const double chase = std::max(0.0, extra_chase_ticks) * tick;
    double price = 0.0;
    if (is_buy_close) {
        // 买平 (平空): 对手 ask1 + chase, 至少触 ask1; 上限天花板 ref + max_slip*tick
        const double opp = (ask1 > 0.0 && std::isfinite(ask1)) ? ask1
                           : ((last_price > 0.0 && std::isfinite(last_price)) ? last_price : bid1);
        if (!(opp > 0.0) || !std::isfinite(opp))
            return 0.0;
        price = opp + chase;
        if (ask1 > 0.0 && price < ask1)
            price = ask1;
        if (ref > 0.0)
            price = std::min(price, ref + slip); // 天花板: 买价不得高于 ref + max_slip
        price = std::floor(price / tick + 1e-9) * tick;
    } else {
        // 卖平 (平多): 对手 bid1 - chase, 至少触 bid1 (不高于 bid1 以免 FAK 零成交); 下限地板 ref - max_slip*tick
        const double opp = (bid1 > 0.0 && std::isfinite(bid1)) ? bid1
                           : ((last_price > 0.0 && std::isfinite(last_price)) ? last_price : ask1);
        if (!(opp > 0.0) || !std::isfinite(opp))
            return 0.0;
        price = opp - chase;
        if (bid1 > 0.0 && price > bid1)
            price = bid1;
        if (ref > 0.0)
            price = std::max(price, ref - slip); // 下限地板: 卖价不得低于 ref - max_slip (3131 幽灵价被抬住)
        price = std::ceil(price / tick - 1e-9) * tick;
    }

    // 交易所涨跌停区间收敛 (不制造 <=0 价格)
    if (upper_limit > 0.0 && std::isfinite(upper_limit) && price > upper_limit)
        price = upper_limit;
    if (lower_limit > 0.0 && std::isfinite(lower_limit) && price < lower_limit)
        price = lower_limit;
    return price;
}

void CloseoutExecutor::handlePerContractExecuting(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap)
{
    if (!_portfolio) {
        failExecutor("portfolio null in per-contract EXECUTING");
        return;
    }
    const uint64_t now_s = monotonicNowMs();

    // 非交易时段也保持在途跟踪与超时释放, 只是不发新单
    reconcileInflight(ctx, now_s);
    ensurePerContractTasks();

    double abs_sum = 0.0;
    for (const auto& c : _portfolio->getAllContractsSnapshot())
        abs_sum += std::abs(c.position - c.target_position);
    if (_per_contract_last_abs_sum >= 0.0 && abs_sum < _per_contract_last_abs_sum - 0.1)
        _consecutive_zero_fills = 0;
    _per_contract_last_abs_sum = abs_sum;

    // 权威完成判定: 所有合约达到 target (容差 <0.5) 且没有有效未终态平仓单
    std::unordered_map<std::string, double> bmap, smap;
    computeInflightByContract(bmap, smap);
    bool any_inflight = false;
    for (const auto& kv : bmap) if (kv.second > 0.5) { any_inflight = true; break; }
    if (!any_inflight) for (const auto& kv : smap) if (kv.second > 0.5) { any_inflight = true; break; }

    if (allContractsAtTarget() && !any_inflight && _tracked_orders.empty()) {
        _total_filled = _initial_total_to_flat;
        complete();
        return;
    }

    // §6.5 交易时段硬门: 非交易时段不发平仓单 (在途保持跟踪/超时)
    if (!snap.is_trading_session)
        return;
    if (!_router || !ctx)
        return;

    const double batch_cap = _cfg.max_batch_size > 0 ? static_cast<double>(_cfg.max_batch_size) : 20.0;

    // 逐合约独立平仓: 方向完全由该合约自身 position-target 决定, 绝不用组合 net_delta 只打一个合约
    const auto contracts = _portfolio->getAllContractsSnapshot();
    for (const auto& c : contracts) {
        auto tit = _tasks.find(c.code);
        if (tit == _tasks.end())
            continue;
        ContractFlattenTask& task = tit->second;
        task.target_position = c.target_position;
        const double pos_diff = c.position - c.target_position; // >0 多仓超出 → 卖平; <0 空仓超出 → 买平
        task.remaining_qty = -pos_diff;                          // 正=需买平空, 负=需卖平多
        task.inflight_qty = bmap[c.code] + smap[c.code];

        if (std::abs(pos_diff) < 0.5)
            continue; // 该合约已到目标

        // 有本合约在途单则先等其终态 (超时由 reconcileInflight 释放, 绝不挂死)
        if (task.inflight_qty >= 1.0)
            continue;
        if (task.next_attempt_steady_ms != 0 && now_s < task.next_attempt_steady_ms)
            continue;
        if (task.settle_ready_steady_ms != 0 && now_s < task.settle_ready_steady_ms)
            continue; // 静止窗未结束 (settle_quiesce_ms)

        const bool is_buy_close = (pos_diff < 0.0); // position<target → 空仓 → 买平; position>target → 多仓 → 卖平
        double need_lots = std::floor(std::abs(pos_diff));
        const double same_dir_inflight = is_buy_close ? bmap[c.code] : smap[c.code];
        // 权威差额重估法: need(实时持仓差额) - 当前在途剩余, 再截 max_batch_size, 永不超过原待平量
        double batch = std::floor(std::max(0.0, need_lots - same_dir_inflight) + 1e-9);
        batch = std::min(batch, batch_cap);
        if (batch < 1.0)
            continue;

        // commInfo coverMode: CoverToday 品种优先按游标尝试, mock/无 commInfo 回退 isToday=false 并记录
        if (!task.comm_info_checked) {
            task.comm_info_checked = true;
            wtp::WTSCommodityInfo* ci = ctx->stra_get_comminfo(c.code.c_str());
            task.comm_info_valid = (ci != nullptr);
            task.cover_today_comm = (ci != nullptr && ci->getCoverMode() == wtp::CM_CoverToday);
            if (!ci) {
                WTSLogger::warn("CloseoutExecutor[{}] {} commInfo unavailable (mock/null) -> isToday=false (WOT_CLOSE)",
                                (void*)this, c.code);
            }
        }
        const bool is_today = task.cover_today_comm ? task.cover_today_prefer : false;

        double tick_size = (c.tick_size > 0.0 && std::isfinite(c.tick_size)) ? c.tick_size : 0.0;
        double upper_limit = 0.0, lower_limit = 0.0;
        if (wtp::WTSTickData* last_tick = ctx->stra_get_last_tick(c.code.c_str())) {
            if (tick_size <= 0.0 && last_tick->price() > 0)
                tick_size = 1.0; // tick_size 缺失兜底
            upper_limit = last_tick->upperlimit();
            lower_limit = last_tick->lowerlimit();
        }
        if (tick_size <= 0.0)
            tick_size = 1.0; // 整数 tick 安全兜底, 保证 computeProtectedExitPrice 可用

        const double chase_ticks = std::min<uint32_t>(_consecutive_zero_fills, _cfg.sweep_ticks);
        const double price = computeProtectedExitPrice(is_buy_close, c.bid1, c.ask1, c.last_price,
                                                       tick_size, chase_ticks, upper_limit, lower_limit);
        if (!(price > 0.0) || !std::isfinite(price)) {
            task.next_attempt_steady_ms = now_s + std::max<uint32_t>(50U, _cfg.retry_backoff_ms);
            if (task.last_warn_steady_ms == 0 || now_s < task.last_warn_steady_ms ||
                now_s - task.last_warn_steady_ms >= 2000ULL) {
                task.last_warn_steady_ms = now_s;
                WTSLogger::warn("CloseoutExecutor[{}] {} no valid price (bid={} ask={} last={}), retry next round",
                                (void*)this, c.code, c.bid1, c.ask1, c.last_price);
            }
            continue;
        }

        const int flag = _cfg.use_fak ? 1 : 0;
        OrderSubmitResult res = is_buy_close
            ? _router->submitExitShort(ctx, c.code.c_str(), price, batch, is_today, Source::CLOSEOUT, flag)
            : _router->submitExitLong(ctx, c.code.c_str(), price, batch, is_today, Source::CLOSEOUT, flag);

        uint32_t valid_lid = 0;
        if (!res.rate_limited && !res.self_trade_blocked && !res.rejected) {
            for (uint32_t id : res.localids) {
                if (futu::isValidLocalId(id)) {
                    valid_lid = id;
                    break;
                }
            }
        }

        // 核实结论: submitExitLong/Short 内部调 TraderAdapter::closeLong/closeShort 返回单个 uint32 localid,
        // Router 也只 push 1 个 localid —— 一次 submitExit 只对应一笔 batch 委托; 含有效 id 记 batch, 否则记 0。
        if (valid_lid != 0) {
            auto exist = _tracked_orders.find(valid_lid);
            if (exist != _tracked_orders.end()) {
                exist->second.qty += batch;
                exist->second.left_qty += batch;
                exist->second.last_progress_steady_ms = now_s;
            } else {
                TrackedCloseOrder ord;
                ord.localid = valid_lid;
                ord.code = c.code;
                ord.qty = batch;
                ord.left_qty = batch;
                ord.is_buy = is_buy_close;
                ord.is_today = is_today;
                ord.hedge_mode = false;
                ord.submit_steady_ms = now_s;
                ord.last_progress_steady_ms = now_s;
                // submitExit* 同步在 Router 内 recordActiveOrder 成功后才返回有效 localid, 故立即视为已在 router
                ord.seen_in_router = true;
                _tracked_orders[valid_lid] = std::move(ord);
            }
            task.sent_total_qty += batch;
            task.settle_ready_steady_ms = now_s + _cfg.settle_quiesce_ms;
            _inflight_qty = sumTrackedLeftQty();

            if (_risk_monitor)
                _risk_monitor->recordCloseoutOrder();

            WTSLogger::warn("CloseoutExecutor[{}] FLATTEN {} {} x{:.0f} @ {:.2f} (isToday={} flag={}, pos={:.0f} target={:.0f}, "
                            "sent_total={:.0f})",
                            (void*)this, is_buy_close ? "EXIT_SHORT(BUY_CLOSE)" : "EXIT_LONG(SELL_CLOSE)",
                            c.code, batch, price, is_today, flag,
                            c.position, c.target_position, task.sent_total_qty);
        } else {
            // 无效 localid (0/UINT_MAX) / 空返回 / rate / STP / reject: 绝不置 inflight, 走退避轮次不死等
            task.retry_count++;
            task.next_attempt_steady_ms = now_s + std::max<uint32_t>(50U, _cfg.retry_backoff_ms);
            if (task.cover_today_comm)
                task.cover_today_prefer = !task.cover_today_prefer;
            if (task.last_warn_steady_ms == 0 || now_s < task.last_warn_steady_ms ||
                now_s - task.last_warn_steady_ms >= 1000ULL) {
                task.last_warn_steady_ms = now_s;
                WTSLogger::warn("CloseoutExecutor[{}] {} close submit produced no valid order: rate={} stp={} rej={} "
                                "raw_ids={} — backoff {}ms (no inflight set)",
                                (void*)this, c.code, res.rate_limited, res.self_trade_blocked, res.rejected,
                                res.localids.size(), std::max<uint32_t>(50U, _cfg.retry_backoff_ms));
            }
        }
    }

    // 发单后再查一次完成 (portfolio 可能被同步成交更新) 留给下一 run 权威检查 (含在途门禁)
}

void CloseoutExecutor::applyCloseOnlyCap(wtp::IUftStraCtx* ctx, double& remaining)
{
    if (!_cfg.close_only || !ctx || _hedge_ratio == 0)
        return;
    double anchor_pos = ctx->stra_get_local_position(_code);
    double anchor_remaining = -anchor_pos / _hedge_ratio;
    if (remaining * anchor_remaining <= 0) {
        remaining = 0;
        return;
    }
    double capped = (remaining > 0) ? std::min(remaining, anchor_remaining)
                                    : std::max(remaining, anchor_remaining);
    remaining = capped;
}

uint32_t CloseoutExecutor::computeTimeLeftMs(uint64_t now_steady_ms) const
{
    if (_close_time_steady_deadline <= now_steady_ms)
        return 0;
    const uint64_t diff = _close_time_steady_deadline - now_steady_ms;
    return static_cast<uint32_t>(std::min<uint64_t>(diff, std::numeric_limits<uint32_t>::max()));
}

double CloseoutExecutor::computeUrgency(uint64_t now_ms) const
{
    uint32_t time_left_ms = computeTimeLeftMs(now_ms);
    if (time_left_ms == 0)
        return 999.0;

    double fill_rate = estimateFillRate(now_ms);
    double fill_rate_floor = 1.0 / 2500.0;
    if (fill_rate < fill_rate_floor)
        fill_rate = fill_rate_floor;

    double urgency = std::abs(_remaining) / (time_left_ms * fill_rate + 1e-6);
    return std::min(urgency, 10.0);
}

PriceTier CloseoutExecutor::selectTier(double urgency, uint32_t time_left_ms) const
{
    if (time_left_ms <= _cfg.sweep_threshold_ms)
        return PriceTier::SWEEP;
    if (urgency < 0.5)
        return PriceTier::PASSIVE;
    else if (urgency < 1.0)
        return PriceTier::MID_PASSIVE;
    else if (urgency < 1.5)
        return PriceTier::AGGRESSIVE;
    else if (urgency < 2.0)
        return PriceTier::VERY_AGGRESSIVE;
    else
        return PriceTier::SWEEP;
}

double CloseoutExecutor::calcBatchQty(double remaining, PriceTier tier, double bid1_qty, double ask1_qty) const
{
    double abs_remaining = std::abs(remaining);
    double depth = _cfg.depthRatio(tier);
    if (tier == PriceTier::SWEEP)
        return abs_remaining;

    bool need_buy = (remaining > 0);
    double face_depth = need_buy ? ask1_qty : bid1_qty;
    double depth_limit = face_depth * depth;
    return std::min(abs_remaining, depth_limit);
}

double CloseoutExecutor::computePrice(PriceTier tier, bool is_buy, double bid, double ask, double tick) const
{
    if (bid <= 0 || ask <= 0 || tick <= 0)
        return 0;
    double mid = (bid + ask) / 2.0;
    switch (tier) {
    case PriceTier::PASSIVE: return is_buy ? bid + tick : ask - tick;
    case PriceTier::MID_PASSIVE: return std::floor(mid / tick + 0.5) * tick;
    case PriceTier::AGGRESSIVE: return is_buy ? ask : bid;
    case PriceTier::VERY_AGGRESSIVE: return is_buy ? ask + tick : bid - tick;
    case PriceTier::SWEEP: return is_buy ? ask + tick * _cfg.sweep_ticks : bid - tick * _cfg.sweep_ticks;
    }
    return is_buy ? ask : bid;
}

double CloseoutExecutor::estimateFillRate(uint64_t now_ms) const
{
    if (_rounds.empty()) {
        uint64_t planned_ms = (_close_time_steady_deadline > now_ms) ? (_close_time_steady_deadline - now_ms) : 1;
        if (planned_ms == 0) planned_ms = 1;
        return _total_to_hedge / (static_cast<double>(planned_ms) * 0.7 + 1e-6);
    }
    double total_filled = 0;
    uint64_t total_time = 0;
    int n = std::min(3, static_cast<int>(_rounds.size()));
    for (int i = static_cast<int>(_rounds.size()) - n; i < static_cast<int>(_rounds.size()); i++) {
        total_filled += _rounds[i].filled_qty;
        total_time += _rounds[i].elapsed_ms;
    }
    if (total_time == 0)
        return _total_to_hedge;
    return total_filled / (static_cast<double>(total_time) + 1e-6);
}

double CloseoutExecutor::submitHedgeOrder(wtp::IUftStraCtx* ctx, bool is_buy, double price, double qty)
{
    if (!_router || !ctx || qty <= 0.0 || price <= 0.0)
        return 0.0;
    const int flag = _cfg.use_fak ? 1 : 0;
    const Source src = Source::CLOSEOUT;

    // 仅在显式 hedge_delta_only=true 时走到这里 (net-position API 是旧 anchor-delta 对冲设计的一部分;
    // 默认 flattenPosition 路径绝不调用本函数, 只走 submitExitLong/Short 纯平仓)。
    OrderSubmitResult res = is_buy
        ? _router->submitBuy(ctx, _code, price, qty, src, flag)
        : _router->submitSell(ctx, _code, price, qty, src, flag);

    if (res.rate_limited || res.self_trade_blocked || res.rejected)
        return 0.0;

    uint32_t valid_lid = 0;
    for (uint32_t id : res.localids) {
        if (futu::isValidLocalId(id)) {
            valid_lid = id;
            break;
        }
    }
    if (valid_lid == 0)
        return 0.0;

    const uint64_t now_s = monotonicNowMs();
    TrackedCloseOrder ord;
    ord.localid = valid_lid;
    ord.code = _code;
    ord.qty = qty;
    ord.left_qty = qty;
    ord.is_buy = is_buy;
    ord.is_today = false;
    ord.hedge_mode = true;
    ord.submit_steady_ms = now_s;
    ord.last_progress_steady_ms = now_s;
    ord.seen_in_router = true;
    _tracked_orders[valid_lid] = std::move(ord);

    if (_risk_monitor)
        _risk_monitor->recordCloseoutOrder();

    if (_rounds.size() < 4096) {
        ExecutionRound r;
        r.submit_ts = now_s;
        r.submitted_qty = qty;
        r.tier = _prev_round_tier;
        _rounds.push_back(r);
    }
    return qty;
}

void CloseoutExecutor::updateRoundFill(uint64_t now_steady_ms)
{
    if (_prev_round_qty <= 0 || _prev_round_ts == 0 || !_portfolio || _hedge_ratio == 0)
        return;

    double current_net_delta = _portfolio->getNetDelta();
    double current_remaining = -current_net_delta / _hedge_ratio;
    double prev_abs = std::abs(_prev_round_pos);
    double curr_abs = std::abs(current_remaining);
    double filled = prev_abs - curr_abs;
    if (filled < 0)
        filled = 0;

    if (filled < 0.01)
        _consecutive_zero_fills++;
    else
        _consecutive_zero_fills = 0;

    _total_filled += filled;
    uint64_t elapsed = (now_steady_ms > _prev_round_ts) ? (now_steady_ms - _prev_round_ts) : 0;

    if (!_rounds.empty() && _rounds.back().submitted_qty == _prev_round_qty && _rounds.back().fill_ts == 0) {
        _rounds.back().filled_qty = filled;
        _rounds.back().fill_ts = now_steady_ms;
        _rounds.back().elapsed_ms = elapsed;
        _rounds.back().tier = _prev_round_tier;
    } else {
        ExecutionRound round;
        round.submit_ts = _prev_round_ts;
        round.submitted_qty = _prev_round_qty;
        round.filled_qty = filled;
        round.fill_ts = now_steady_ms;
        round.elapsed_ms = elapsed;
        round.tier = _prev_round_tier;
        _rounds.push_back(round);
    }
}

void CloseoutExecutor::complete()
{
    _phase = CloseoutSub::COMPLETED;
    _inflight_qty = 0;
    const uint64_t now_s = monotonicNowMs();
    uint64_t total_elapsed = (now_s >= _start_ts) ? (now_s - _start_ts) : 0;

    WTSLogger::info("CloseoutExecutor[{}] COMPLETED (mode={}): total_to_flat={:.1f} filled~{:.1f} over {}ms (steady)",
                    (void*)this, _cfg.hedge_delta_only ? "hedge_delta_only" : "per_contract_flatten",
                    _total_to_hedge, _total_filled, total_elapsed);

    if (_risk_monitor) {
        const CloseoutSub st = _risk_monitor->getCloseoutSub();
        if (st != CloseoutSub::IDLE && st != CloseoutSub::COMPLETED)
            _risk_monitor->markCloseoutCompleted(0);
    }
}

} // namespace futu
