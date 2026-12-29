/*!
 * \file CloseoutOrchestrator.cpp
 * \brief 收盘平仓编排器实现 (CORE-02 / CORE-11c / §6.5 整改)
 */
#include "closeout/CloseoutOrchestrator.h"
#include "core/StrategyCoordinator.h"
#include "closeout/CloseoutExecutor.h"
#include "risk/FutuRiskMonitor.h"
#include "core/FutuPortfolio.h"
#include "core/TradingState.h"
#include "quoting/FutuQuoter.h"
#include "order/OrderRouter.h"
#include "order/OrderIdUtils.h"
#include "closeout/SessionPhaseManager.h"
#include "infra/FutuTime.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../Includes/WTSDataDef.hpp"
#include "../../Share/TimeUtils.hpp"
#include "../../Share/fmtlib.h"
#include "../../WTSTools/WTSLogger.h"
#include <cmath>

namespace futu
{

bool CloseoutOrchestrator::processTrigger(wtp::IUftStraCtx* ctx, TickContext& tc)
{
    bool active;
    {
        RecursiveSpinGuard _g(_lock);
        active = processTriggerImpl(ctx, tc);
    }
    _trigger_active = active;
    return active;
}

bool CloseoutOrchestrator::processTriggerImpl(wtp::IUftStraCtx* ctx, TickContext& tc)
{
    if (!_deps.risk_monitor)
        return false;

    _last_is_trading_session = tc.is_trading_session;
    _session_flag_valid = true;

    if (!_deps.cfg)
        return false;

    CloseoutSub state = _deps.risk_monitor->getCloseoutSub();
    uint32_t closeTime = _deps.cfg->close_time;
    uint32_t tdate = (ctx ? ctx->stra_get_date() : 0);
    if (tdate == 0)
        tdate = tc.date;

    // 跨交易日清理白盘完成标记 (tdate 由引擎交易日给出)
    if (_day_closeout_done && tdate > 0 && _day_closeout_done_tdate > 0 && tdate != _day_closeout_done_tdate &&
        SessionPhaseManager::isDaySessionStartWindow(tc.time_hms)) {
        _day_closeout_done = false;
        _day_closeout_done_tdate = 0;
    }

    // 连续跟踪有效交易 section 键 (白盘 tdate@D: 06:00-17:59, 夜盘 tdate@N: 20:00-05:59), 供 FAILED 跨节识别
    uint32_t cur_min_of_day = 0;
    const std::string cur_section_key = computeTradingSectionKey(tdate, tc.time_hms, cur_min_of_day);
    if (!cur_section_key.empty()) {
        if (cur_section_key != _observed_section_key) {
            _observed_section_key = cur_section_key;
            _observed_section_entry_min = cur_min_of_day;
            // 回测回放时钟模式下 section 进入基准时刻用 tc.timestamp/_now_ms 回放 epoch ms (与下方 now_steady 同域)
            _observed_section_entry_steady_ms =
                _replay_clock_mode ? (tc.timestamp > 0 ? tc.timestamp : _now_ms) : steadyNowMs();
        }
        if (state != CloseoutSub::FAILED) {
            _failed_episode_active = false;
            _failed_origin_section_key.clear();
            _failed_cleanup_done_key.clear();
        }
    }

    switch (state) {
    case CloseoutSub::IDLE: {
        if (_deps.cfg->closeout_minutes_before <= 0 &&
            (_deps.cfg->night_close_time == 0 || _deps.cfg->night_minutes_before <= 0))
            return false;

        // _day_closeout_done 独立防同一白盘窗口重触发 (与 RM 状态复位解耦)
        const bool suppress_day_retrigger = _day_closeout_done &&
            SessionPhaseManager::inDayCloseoutWindow(tc.time_hms, closeTime, _deps.cfg->closeout_minutes_before);
        bool triggered = false;
        if (!suppress_day_retrigger)
            triggered = _deps.risk_monitor->checkCloseout(tc.time_hms, closeTime);

        if (triggered) {
            if (_deps.cancel_all_quotes) _deps.cancel_all_quotes(ctx);
            if (_deps.flush_bilateral_stats && ctx) {
                uint32_t cur_hhmm = (tc.time_hms >= 10000) ? tc.time_hms / 100 : tc.time_hms;
                uint32_t secs = ctx->stra_get_secs() / 1000;
                _deps.flush_bilateral_stats(ctx, cur_hhmm, secs);
            }

            _closeout_hedge_executed = false;
            _closeout_hedge_pending = false;
            _closeout_hedge_wait_ticks = 0;
            _completed_cancel_sent = false;
            if (_deps.executor)
                _deps.executor->reset();

            if (_deps.cfg->closeout_flatten_position && _deps.portfolio) {
                _deps.risk_monitor->markCloseoutDraining(0);
            } else {
                _deps.risk_monitor->markCloseoutCompleted(0);
            }
            return true;
        }
        return false;
    }

    case CloseoutSub::FAILED: {
        if (!tc.is_trading_session) {
            // 若首次观察到 FAILED 已处于非交易时段, 标记归属键为非交易边界 → 之后进入的任何有效交易节均属跨节
            if (!_failed_episode_active) {
                _failed_episode_active = true;
                _failed_origin_section_key = "__NON_TRADING_BOUNDARY__";
                _failed_cleanup_done_key.clear();
            }
            // 非交易时段不 retry (不空耗预算); 残仓未平或预算已尽时发一次带 sid 的 FAILED_FINAL
            checkNonTradingFailedFinalForState(false);
            return true;
        }
        // 跨 section 善后 (每节最多一次, 开盘 grace 后): 残余已平 → IDLE 本拍恢复流程; 残余未平 → 一次有界重试预算
        if (!cur_section_key.empty() &&
            handleFailedCrossSectionCleanup(tc, cur_section_key, cur_min_of_day)) {
            return false;
        }
        if (_deps.risk_monitor->checkCloseoutRetry(tc.timestamp)) {
            if (_deps.cancel_all_quotes) _deps.cancel_all_quotes(ctx);
            if (_deps.executor)
                _deps.executor->reset();
            _closeout_hedge_executed = false;
            _closeout_hedge_pending = false;
            _closeout_hedge_wait_ticks = 0;
            if (_deps.portfolio)
                _deps.risk_monitor->markCloseoutDraining(0); // RETRYING→DRAINING 合法
        }
        // 交易时段内未到期不 retry; 预算耗尽由 checkCloseoutRetry 内置 max_retry_reported + 单次 FAILED_FINAL
        return true;
    }

    case CloseoutSub::TRIGGERED:
    case CloseoutSub::DRAINING:
    case CloseoutSub::ASSESSING:
    case CloseoutSub::EXECUTING:
    case CloseoutSub::RETRYING:
        return true;

    case CloseoutSub::COMPLETED:
        return handleCompletedState(ctx, tc);

    default:
        return false;
    }
}

std::string CloseoutOrchestrator::computeTradingSectionKey(uint32_t tdate, uint32_t time_hms,
                                                           uint32_t& out_min_of_day)
{
    uint32_t hour = 0, min = 0;
    if (!SessionPhaseManager::parseHhmm(time_hms, hour, min)) {
        out_min_of_day = 0;
        return "";
    }
    out_min_of_day = hour * 60 + min;
    const uint32_t hm = hour * 100 + min;
    if (hour >= 6 && hm < 1800)
        return std::to_string(tdate) + "@D"; // 白盘 (06:00-17:59, 由 is_trading_session 门控制实际交易)
    if (hour >= 20 || hour < 6)
        return std::to_string(tdate) + "@N"; // 夜盘 (20:00-05:59, tdate 在同一交易夜内跨零点不变)
    return ""; // 傍晚 18:00-19:59 非节时段不改写当前 section 归属
}

bool CloseoutOrchestrator::handleFailedCrossSectionCleanup(const TickContext& tc,
                                                           const std::string& cur_section_key,
                                                           uint32_t cur_min_of_day)
{
    if (!_deps.risk_monitor || !_deps.portfolio || cur_section_key.empty())
        return false;

    if (!_failed_episode_active) {
        // 首次观察到本 FAILED episode: 起源节 = 当前节, 只有跨入不同 section 键才触发跨节善后
        _failed_episode_active = true;
        _failed_origin_section_key = cur_section_key;
        _failed_cleanup_done_key.clear();
    }

    if (_failed_origin_section_key == cur_section_key || _failed_cleanup_done_key == cur_section_key)
        return false; // 仍在失败发生所在节, 或本新节已做过一次善后 → 绝不重复重置预算 (杜绝无限重试)

    // 开盘 grace: 新节首次观察需至少跨过 1 分钟 (或 steady 已走满 60s), 避开刚开盘撮合未稳首拍
    const uint32_t mins_in_section = (cur_min_of_day + 1440U - _observed_section_entry_min) % 1440U;
    const uint64_t now_steady =
        _replay_clock_mode ? (tc.timestamp > 0 ? tc.timestamp : _now_ms) : steadyNowMs();
    const bool steady_grace_ok =
        (now_steady >= _observed_section_entry_steady_ms &&
         now_steady - _observed_section_entry_steady_ms >= 60000ULL);
    if (!((mins_in_section >= 1 && mins_in_section < 720) || steady_grace_ok))
        return false;

    // 先登记本节已善后 (严格每节最多一次), 再执行具体分支
    _failed_cleanup_done_key = cur_section_key;

    double residual_abs = 0.0;
    for (const auto& c : _deps.portfolio->getAllContractsSnapshot())
        residual_abs += std::abs(c.position - c.target_position);

    if (residual_abs < 1.0) {
        if (_deps.risk_monitor->resetCloseoutForNewSection()) {
            resetExecutionTrackingLocked();
            if (_deps.executor)
                _deps.executor->reset();
            _completed_cancel_sent = false;
            const bool can_resume = !_deps.risk_monitor->isTradingHalted();
            if (can_resume)
                _session_resume_ready.store(true, std::memory_order_release); // 交 coordinator 消费 exitToQuoting
            WTSLogger::warn("[CLOSEOUT] sid={} FAILED cross-section cleanup: residual={:.2f} flat -> reset IDLE "
                            "at new section key={} (time_hms={}, resume_ready={})",
                            _deps.strategy_id ? _deps.strategy_id : "", residual_abs, cur_section_key,
                            tc.time_hms, can_resume ? 1 : 0);
            return true;
        }
        return false;
    }

    if (_deps.risk_monitor->resetCloseoutRetryBudgetForSection()) {
        WTSLogger::warn("[CLOSEOUT] sid={} FAILED cross-section cleanup: residual={:.1f}>=1 -> reset retry budget "
                        "once at new section key={} (time_hms={}); MM stays paused until closeout COMPLETED",
                        _deps.strategy_id ? _deps.strategy_id : "", residual_abs, cur_section_key, tc.time_hms);
    }
    return false;
}

bool CloseoutOrchestrator::handleCompletedState(wtp::IUftStraCtx* ctx, TickContext& tc)
{
    const auto info = _deps.risk_monitor->getCloseoutSubInfo();
    uint32_t tdate = (ctx ? ctx->stra_get_date() : 0);
    if (tdate == 0)
        tdate = tc.date;

    const bool halted = _deps.risk_monitor->isTradingHalted();
    const bool allow_resume_now = !halted;

    uint32_t hour = 0, min = 0;
    const bool time_ok = SessionPhaseManager::parseHhmm(tc.time_hms, hour, min);
    const uint32_t hm = time_ok ? (hour * 100 + min) : 0;
    const uint32_t closeTime = _deps.cfg->close_time;

    // 有效白盘 section: 白盘时段 (06:00-17:59, hour>=6 排除凌晨夜盘尾段) + 交易 section 内 + 不在白盘 closeout 窗口
    const bool in_valid_day_section =
        time_ok && hour >= 6 && hm < 1800 && tc.is_trading_session &&
        !SessionPhaseManager::inDayCloseoutWindow(tc.time_hms, closeTime, _deps.cfg->closeout_minutes_before);

    if (info.is_night_closeout) {
        // 夜盘 closeout COMPLETED: 保持不报价直到次日「有效白盘交易 section」
        // (绝不在当夜 22:58/23:00/23:30 提前恢复; 去 09:00-09:14 窄窗限制, halt 跨到 09:20 解除也能复位)。
        if (in_valid_day_section && allow_resume_now) {
            _deps.risk_monitor->resetCloseout(false); // COMPLETED→IDLE 合法
            resetExecutionTrackingLocked();
            if (_deps.executor)
                _deps.executor->reset();
            _day_closeout_done = false;
            _day_closeout_done_tdate = 0;
            _completed_cancel_sent = false;
            _session_resume_ready.store(true, std::memory_order_release);
            if (_deps.trading_state)
                _deps.trading_state->exitToQuoting();
            WTSLogger::info("[CLOSEOUT] sid={} night closeout reset at next valid day section ({}), resume ready",
                            _deps.strategy_id ? _deps.strategy_id : "", tc.time_hms);
            return false;
        }

        if (!_completed_cancel_sent) {
            if (_deps.cancel_all_quotes)
                _deps.cancel_all_quotes(ctx);
            _completed_cancel_sent = true;
        }
        return true; // 继续让上层跳报价 (不依赖每 tick enterCloseout 死锁 phase)
    }

    // 白盘 closeout COMPLETED: 只置独立 day_closeout_done 防当日白盘重触发, 不再每 tick enterCloseout
    _day_closeout_done = true;
    if (tdate > 0)
        _day_closeout_done_tdate = tdate;

    // 下一有效交易 section (去 21:00-21:14 / 09:00-09:14 窄窗限制, 并严格排除 closeout 窗口防止 14:55+ 自复位):
    // 夜盘: night_close_time>0 且 hm>=20:00 且在交易 section 内且不在夜盘 closeout 窗口;
    // 白盘: in_valid_day_section (覆盖无夜盘品种次日 09:20 才来 tick 或 halt 跨到 09:20 才解除的场景)。
    const bool in_valid_night_section =
        time_ok && _deps.cfg->night_close_time > 0 && hm >= 2000 && tc.is_trading_session &&
        !SessionPhaseManager::inNightCloseoutWindow(tc.time_hms, _deps.cfg->night_close_time,
                                                   _deps.cfg->night_minutes_before);

    if ((in_valid_night_section || in_valid_day_section) && allow_resume_now) {
        _deps.risk_monitor->resetCloseout(false); // 同步清 night_closeout_done=false 与 _quoting_paused
        resetExecutionTrackingLocked();
        if (_deps.executor)
            _deps.executor->reset();
        if (in_valid_day_section) {
            // 进入新的白盘交易日 section: 必须清 _day_closeout_done, 否则 suppress_day_retrigger 只看
            // inDayCloseoutWindow 会导致今天 14:55-15:00 白盘 closeout 被昨日标记永久拦截!
            const bool had_day_flag = _day_closeout_done;
            _day_closeout_done = false;
            _day_closeout_done_tdate = 0;
            WTSLogger::info("[CLOSEOUT] sid={} cleared day_closeout_done={} for new white-day section ({})",
                            _deps.strategy_id ? _deps.strategy_id : "", had_day_flag ? 1 : 0, tc.time_hms);
        }
        // 夜间复位则保留 _day_closeout_done=true (防同一日白盘窗口回跳重触发), 今晚 22:55 夜盘窗仍可触发。
        _completed_cancel_sent = false;
        _session_resume_ready.store(true, std::memory_order_release);
        if (_deps.trading_state)
            _deps.trading_state->exitToQuoting();
        WTSLogger::info("[CLOSEOUT] sid={} day closeout reset at next valid trading section ({}), resume ready "
                        "(day_closeout_done={})",
                        _deps.strategy_id ? _deps.strategy_id : "", tc.time_hms,
                        _day_closeout_done ? 1 : 0);
        return false;
    }

    if (!_completed_cancel_sent) {
        if (_deps.cancel_all_quotes)
            _deps.cancel_all_quotes(ctx);
        _completed_cancel_sent = true;
    }
    return true; // 收盘前剩余时间仍不报价, 但不锁死跨 section reset
}

void CloseoutOrchestrator::resetExecutionTrackingLocked()
{
    _closeout_hedge_executed = false;
    _closeout_hedge_pending = false;
    _closeout_hedge_wait_ticks = 0;
    _trigger_active = false;
    _closeout_pending_ids.clear();
    _closeout_rejected_ids.clear();
}

uint32_t CloseoutOrchestrator::resolveTimerHms(wtp::IUftStraCtx* ctx, uint64_t now_ms) const
{
    // 回测回放时钟模式: 优先回放 tick 时间, 兜底按回放 epoch ms 当日分钟数换算 HHMM (绝不读真实 wallHhmmNow)
    if (_replay_clock_mode) {
        if (ctx && ctx->stra_get_time() > 0)
            return ctx->stra_get_time();
        const uint64_t base_ms = (now_ms > 0 && now_ms <= 100000000000ULL) ? now_ms : _now_ms;
        if (base_ms > 0) {
            const uint64_t mins = (base_ms % 86400000ULL) / 60000ULL;
            return static_cast<uint32_t>((mins / 60ULL) * 100ULL + (mins % 60ULL));
        }
        return 0;
    }
    // now_ms 为 Unix epoch ms (~1.79e12) 表示实盘 timer 线程 → 用本地墙钟 HHMM, 防无 tick 时 ctx->stra_get_time 冻结在 14:58
    if (now_ms > 100000000000ULL)
        return wallHhmmNow();
    if (ctx && ctx->stra_get_time() > 0)
        return ctx->stra_get_time();
    return wallHhmmNow();
}

bool CloseoutOrchestrator::checkTimerTrigger(wtp::IUftStraCtx* ctx, bool is_trading_session)
{
    RecursiveSpinGuard _g(_lock);
    TickContext tc{};
    if (_deps.anchor_code)
        tc.code = *_deps.anchor_code;
    const uint64_t clk_ms = (_replay_clock_mode && _now_ms > 0) ? _now_ms : wallNowMs();
    tc.time_hms = resolveTimerHms(ctx, clk_ms);
    tc.timestamp = clk_ms;
    tc.date = ctx ? ctx->stra_get_date() : 0;
    tc.is_trading_session = is_trading_session;
    const bool active = processTriggerImpl(ctx, tc);
    _trigger_active = active;
    return active;
}

void CloseoutOrchestrator::onTick(wtp::IUftStraCtx* ctx, wtp::WTSTickData* tick, uint64_t now_ms)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.risk_monitor)
        return;

    const bool closeout_triggered = _trigger_active;
    _now_ms = now_ms;

    const bool flatten_cfg = (_deps.cfg && _deps.cfg->closeout_flatten_position) || _deps.flatten_position;
    if (closeout_triggered && flatten_cfg && _deps.risk_monitor->isCloseoutActivelyFlattening() &&
        !_closeout_hedge_executed) {
        if (_deps.trading_state && _deps.trading_state->phase != MmPhase::CLOSEOUT)
            _deps.trading_state->enterCloseout();
        if (_deps.quoters) {
            for (auto& [code, quoter] : *_deps.quoters) {
                if (quoter)
                    quoter->cancelAll(ctx);
            }
        }
        _closeout_hedge_pending = true;
        _closeout_hedge_wait_ticks = 0;
        _closeout_hedge_executed = true;
        WTSLogger::warn("UftFutuMmStrategy[{}] CLOSEOUT: halted + cancelAll, flatten deferred {} ticks (mode={})",
                        _deps.strategy_id, CLOSEOUT_HEDGE_WAIT_TICKS,
                        (_deps.executor && _deps.executor->getConfig().hedge_delta_only) ? "hedge_delta" : "per_contract");
    }

    if (_closeout_hedge_pending) {
        _closeout_hedge_wait_ticks++;
        if (_closeout_hedge_wait_ticks >= CLOSEOUT_HEDGE_WAIT_TICKS) {
            WTSLogger::warn("UftFutuMmStrategy[{}] CLOSEOUT: starting CloseoutExecutor after {} ticks",
                            _deps.strategy_id, _closeout_hedge_wait_ticks);
            executeHedge(ctx);
            _closeout_hedge_pending = false;
            _closeout_hedge_wait_ticks = 0;
        }
    }

    if (_deps.executor && _deps.executor->isActive()) {
        // closeout 活跃期 executor 是唯一平仓执行者, 不被 halt 打断;
        // Executor 内部交易时段门保证非交易时段不发新平仓单。
        runExecutorBlock(ctx, tick, now_ms);
    }

    auto cs = _deps.risk_monitor->getCloseoutSub();
    if (cs == CloseoutSub::IDLE || cs == CloseoutSub::FAILED || cs == CloseoutSub::RETRYING) {
        _closeout_hedge_executed = false;
        _closeout_hedge_pending = false;
        _closeout_hedge_wait_ticks = 0;
        if (_deps.executor && !_deps.executor->isCompleted())
            _deps.executor->reset();
    }

    // 非交易时段 FAILED 残仓终态告警兜底 (即使 tick 路径未经过 processTrigger FAILED 分支)
    if (cs == CloseoutSub::FAILED && _session_flag_valid && !_last_is_trading_session)
        checkNonTradingFailedFinalForState(false);
}

void CloseoutOrchestrator::runExecutorBlock(wtp::IUftStraCtx* ctx, const wtp::WTSTickData* tick, uint64_t now_ms)
{
    if (!_deps.executor || !_deps.portfolio || !_deps.risk_monitor)
        return;

    MarketSnapshot snap;
    ContractState anchor_buf;
    const ContractState* anchorState = nullptr;
    if (_deps.anchor_code)
        anchorState = _deps.portfolio->getContractSnapshot(*_deps.anchor_code, anchor_buf) ? &anchor_buf : nullptr;
    if (!anchorState) {
        // 默认逐合约真平不强依赖 anchor; anchor 缺失时用首个合约构造展示快照
        auto all = _deps.portfolio->getAllContractsSnapshot();
        if (!all.empty()) {
            anchor_buf = all.front();
            anchorState = &anchor_buf;
        }
    }
    if (anchorState) {
        snap.bid1 = anchorState->bid1;
        snap.ask1 = anchorState->ask1;
        snap.last_price = anchorState->last_price;
        snap.mid_price = (snap.bid1 > 0 && snap.ask1 > 0 && snap.bid1 <= snap.ask1) ? (snap.bid1 + snap.ask1) * 0.5 : 0.0;
        snap.price_tick = anchorState->tick_size;
    }

    const bool tick_is_anchor = (tick && _deps.anchor_code &&
                                 std::string(tick->code()) == *_deps.anchor_code);
    if (tick_is_anchor) {
        _last_bid1_qty = tick->bidqty(0);
        _last_ask1_qty = tick->askqty(0);
    }
    snap.bid1_qty = tick_is_anchor ? tick->bidqty(0) : _last_bid1_qty;
    snap.ask1_qty = tick_is_anchor ? tick->askqty(0) : _last_ask1_qty;
    if (tick_is_anchor) {
        snap.upper_limit = tick->upperlimit();
        snap.lower_limit = tick->lowerlimit();
    }

    // §6.5 交易时段门: 优先 processTrigger/onTimer 传入的同源 is_trading_session; 未注入时按 tick/ctx 时间兜底
    bool sess_ok = true;
    if (_session_flag_valid) {
        sess_ok = _last_is_trading_session;
    } else if (tick && tick->actiontime() > 0) {
        sess_ok = SessionPhaseManager::isInContinuousTradingWindow(tick->actiontime());
    } else if (ctx && ctx->stra_get_time() > 0) {
        sess_ok = SessionPhaseManager::isInContinuousTradingWindow(ctx->stra_get_time());
    }
    snap.is_trading_session = sess_ok;

    // CORE-11c: snap.timestamp_ms 在 tick 与 timer 分支统一为「当日线性 ms-of-day (0~86399999)」;
    // 仅为快照展示字段, Executor 内部 drain/settle/elapsed/inflight 超时一律使用 steadyNowMs() 单调时钟,
    // 绝不与 Unix epoch 或伪 epoch 相减。
    if (tick && tick->actiontime() > 0) {
        snap.timestamp_ms = linearMsOfDay(tick->actiontime());
    } else {
        uint32_t d = 0, at = 0;
        TimeUtils::getDateTime(d, at);
        snap.timestamp_ms = linearMsOfDay(at);
    }

    _deps.executor->run(ctx, snap);

    const CloseoutSub rm_state = _deps.risk_monitor->getCloseoutSub();
    if (_deps.executor->isCompleted()) {
        if (rm_state != CloseoutSub::COMPLETED && rm_state != CloseoutSub::IDLE)
            _deps.risk_monitor->markCloseoutCompleted(0);
    } else if (_deps.executor->isFailed()) {
        if (rm_state != CloseoutSub::FAILED)
            _deps.risk_monitor->markCloseoutFailed(0);
    }

    if (!sess_ok && _deps.risk_monitor->getCloseoutSub() == CloseoutSub::FAILED)
        checkNonTradingFailedFinalForState(false);
    (void)now_ms;
}

void CloseoutOrchestrator::onTimer(wtp::IUftStraCtx* ctx, uint64_t now_ms, bool is_trading_session)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.risk_monitor)
        return;

    _last_is_trading_session = is_trading_session;
    _session_flag_valid = true;

    // 回测回放时钟模式: timer 兜底入口使用最近回放业务时刻 _now_ms, 不混外部真实墙钟 epoch ms
    if (_replay_clock_mode && _now_ms > 0)
        now_ms = _now_ms;

    // timer 兜底: IDLE 也允许按窗口首触发 (解决 14:58 单 tick 后断供整天不触发); FAILED 非交易时段
    // 在 processTriggerImpl 内触发 FAILED_FINAL 一次; COMPLETED 跨 section 复位也可在无 tick 时发生。
    TickContext tc{};
    if (_deps.anchor_code)
        tc.code = *_deps.anchor_code;
    tc.time_hms = resolveTimerHms(ctx, now_ms);
    tc.timestamp = now_ms;
    tc.date = ctx ? ctx->stra_get_date() : 0;
    tc.is_trading_session = is_trading_session;
    _trigger_active = processTriggerImpl(ctx, tc);

    // 即使非交易时段也调 onTick: 在途跟踪/超时释放在内部继续, 发单由 snap.is_trading_session=false 严格拦截
    onTick(ctx, nullptr, now_ms);
}

void CloseoutOrchestrator::executeHedge(wtp::IUftStraCtx* ctx)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.executor) {
        WTSLogger::error("UftFutuMmStrategy[{}] CloseoutExecutor is null!", _deps.strategy_id);
        return;
    }
    if (!_deps.executor->isIdle() || !_deps.portfolio || !_deps.risk_monitor)
        return;

    // P1-2: closeout 决策前从策略引擎同步持仓 (保留既有同步步骤; ctx 为空时跳过)
    if (ctx) {
        for (const auto& c : _deps.portfolio->getAllContractsSnapshot()) {
            double actual = ctx->stra_get_local_position(c.code.c_str());
            if (std::abs(c.position - actual) > 0.01) {
                WTSLogger::info("UftFutuMmStrategy[{}] Portfolio sync before closeout: {} {:.0f}->{:.0f}",
                                _deps.strategy_id, c.code, c.position, actual);
                _deps.portfolio->onPositionUpdate(c.code.c_str(), actual);
            }
        }
    }

    const bool hedge_delta_only = _deps.executor->getConfig().hedge_delta_only;
    std::string start_code = _deps.anchor_code ? *_deps.anchor_code : std::string();
    double hedgeRatio = 1.0;
    ContractState anchor_buf;
    const ContractState* anchorState = nullptr;
    if (!start_code.empty())
        anchorState = _deps.portfolio->getContractSnapshot(start_code, anchor_buf) ? &anchor_buf : nullptr;
    if (!anchorState) {
        auto all = _deps.portfolio->getAllContractsSnapshot();
        if (!all.empty()) {
            anchor_buf = all.front();
            anchorState = &anchor_buf;
            if (start_code.empty())
                start_code = anchor_buf.code;
        }
    }
    if (anchorState && anchorState->hedge_ratio > 0)
        hedgeRatio = anchorState->hedge_ratio;

    if (!hedge_delta_only) {
        // 默认逐合约真平: 不能因组合 net_delta==0 (多空双腿互抵) 就误判已平!
        if (!hasUnresolvedTargetPosition()) {
            if (_deps.risk_monitor->getCloseoutSub() != CloseoutSub::COMPLETED &&
                _deps.risk_monitor->getCloseoutSub() != CloseoutSub::IDLE) {
                _deps.risk_monitor->markCloseoutCompleted(0);
            }
            return;
        }
        if (start_code.empty()) {
            WTSLogger::error("UftFutuMmStrategy[{}] Closeout failed: no contracts in portfolio", _deps.strategy_id);
            return;
        }
    } else {
        // 旧 hedge_delta_only 显式模式保留原 anchor/net_delta 校验
        double totalDelta = _deps.portfolio->getNetDelta();
        if (std::abs(totalDelta) < 0.01) {
            if (_deps.risk_monitor->getCloseoutSub() != CloseoutSub::COMPLETED &&
                _deps.risk_monitor->getCloseoutSub() != CloseoutSub::IDLE) {
                _deps.risk_monitor->markCloseoutCompleted(0);
            }
            return;
        }
        if (start_code.empty() || !anchorState) {
            WTSLogger::error("UftFutuMmStrategy[{}] Closeout failed: anchor contract not found", _deps.strategy_id);
            return;
        }
        if (hedgeRatio <= 0) {
            WTSLogger::error("UftFutuMmStrategy[{}] Closeout failed: invalid hedgeRatio={}", _deps.strategy_id, hedgeRatio);
            return;
        }
    }

    uint32_t close_hhmmss = _deps.close_time; // 默认日盘 HHMMSS, e.g. 150000
    if (_deps.risk_monitor->getCloseoutSubInfo().is_night_closeout &&
        _deps.risk_monitor->getNightCloseTime() > 0) {
        uint32_t nct = _deps.risk_monitor->getNightCloseTime();
        close_hhmmss = (nct / 100) * 10000 + (nct % 100) * 100;
    }
    uint32_t hh = close_hhmmss / 10000;
    uint32_t mm = (close_hhmmss / 100) % 100;
    uint32_t ss = close_hhmmss % 100;
    uint64_t close_time_ms = static_cast<uint64_t>(hh) * 3600000ULL + static_cast<uint64_t>(mm) * 60000ULL +
                             static_cast<uint64_t>(ss) * 1000ULL;

    WTSLogger::warn("UftFutuMmStrategy[{}] CLOSEOUT: starting CloseoutExecutor "
                    "(mode={}, code={}, hedge_ratio={:.2f}, close_ms_of_day={})",
                    _deps.strategy_id, hedge_delta_only ? "hedge_delta_only" : "per_contract_flatten",
                    start_code, hedgeRatio, close_time_ms);

    _deps.executor->start(ctx, start_code.c_str(), close_time_ms, hedgeRatio);
    if (_deps.risk_monitor->getCloseoutSub() != CloseoutSub::DRAINING)
        _deps.risk_monitor->markCloseoutDraining(0);
}

void CloseoutOrchestrator::notifyOrderTerminal(uint32_t localid, bool isReject, double leftQty)
{
    if (!futu::isValidLocalId(localid))
        return;
    RecursiveSpinGuard _g(_lock);
    if (isReject) {
        // 防误标非 closeout 源拒单 (S 若对全源 onEntrust(false) 广播调用本接口也安全):
        // 必须属于 CLOSEOUT 源或本 executor 在途/已登记 closeout 单才记入拒单集合。
        bool belongs_closeout = _closeout_pending_ids.find(localid) != _closeout_pending_ids.end() ||
                                (_deps.executor && _deps.executor->isTrackedOrder(localid)) ||
                                (_deps.order_router && _deps.order_router->isOrderFromSource(localid, Source::CLOSEOUT));
        if (!belongs_closeout && _deps.order_router) {
            for (const auto& o : _deps.order_router->getAllOrdersBySourceIncludingPending(Source::CLOSEOUT)) {
                if (o.localid == localid) {
                    belongs_closeout = true;
                    break;
                }
            }
        }
        if (!belongs_closeout)
            return;
        if (_closeout_rejected_ids.insert(localid).second) {
            _closeout_entrust_reject_count.fetch_add(1, std::memory_order_relaxed);
        }
        _closeout_pending_ids.insert(localid);
        // 拒单立即释放 executor 在途计数并触发游标切换 (Executor 内按 localid 去重防双翻)
        if (_deps.executor)
            _deps.executor->notifyOrderTerminal(localid, 0.0, true, /*isReject=*/true);
        return;
    }

    if (_deps.executor)
        _deps.executor->notifyOrderTerminal(localid, leftQty, leftQty <= 0.0);
    if (leftQty <= 0.0)
        _closeout_pending_ids.erase(localid);
}

void CloseoutOrchestrator::onOrderEvent(
    wtp::IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isCanceled, double leftQty, uint64_t now_ms)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.risk_monitor)
        return;

    // 含 pending_cancel 的完整 CLOSEOUT 委托表 —— 本方主动撤单也在这里, 不会因过滤 pending 而 total_qty=0
    bool found_in_router_list = false;
    double total_qty = 0.0;
    bool router_pending_cancel = false;
    if (_deps.order_router) {
        for (const auto& o : _deps.order_router->getAllOrdersBySourceIncludingPending(Source::CLOSEOUT)) {
            if (o.localid == localid && futu::isValidLocalId(o.localid)) {
                found_in_router_list = true;
                total_qty = o.qty;
                router_pending_cancel = o.pending_cancel;
                break;
            }
        }
    }

    const bool executor_tracks = (_deps.executor && _deps.executor->isTrackedOrder(localid));
    const bool self_cancelled_by_executor =
        (_deps.executor && _deps.executor->wasSelfCancelledOrder(localid));
    const bool rejected_marked = (_closeout_rejected_ids.find(localid) != _closeout_rejected_ids.end());

    bool is_closeout_order = (found_in_router_list) ||
                             (_closeout_pending_ids.find(localid) != _closeout_pending_ids.end()) ||
                             (_deps.order_router && _deps.order_router->isOrderFromSource(localid, Source::CLOSEOUT)) ||
                             executor_tracks || self_cancelled_by_executor || rejected_marked;
    if (!is_closeout_order)
        return;

    const bool rm_active = _deps.risk_monitor->isCloseoutActivelyFlattening();

    if (isCanceled) {
        // 本方主动撤 (DRAIN / 超时清扫 / HALT 撤单) 或 router 已标 pending_cancel → self_canceled, 不烧 retry
        const bool self_canceled = router_pending_cancel || self_cancelled_by_executor ||
                                   _deps.risk_monitor->isTradingHalted();
        // 真拒单只认明确来源: onEntrust(false) 经 notifyEntrustFailed/notifyOrderTerminal 标记的集合
        const bool explicit_reject = (_closeout_rejected_ids.erase(localid) > 0);

        if (_deps.executor)
            _deps.executor->notifyOrderTerminal(localid, leftQty, true, /*isReject=*/(explicit_reject && !self_canceled)); // 仅明确拒单翻游标, 普通撤成/FAK 撤不翻
        _closeout_pending_ids.erase(localid);

        if (explicit_reject && !self_canceled && rm_active) {
            WTSLogger::warn("[CLOSEOUT] sid={} TRUE order reject confirmed (onEntrust false): code={} localid={} "
                            "left={}/{} -> markCloseoutFailed for bounded retry",
                            _deps.strategy_id ? _deps.strategy_id : "", stdCode ? stdCode : "", localid,
                            leftQty, total_qty);
            _deps.risk_monitor->markCloseoutFailed(0);
        } else {
            WTSLogger::info("[CLOSEOUT] {} cancel terminal (self_canceled={}, explicit_reject={}) "
                            "code={} localid={} left={}/{} -> release inflight & continue executor rounds",
                            self_canceled ? "self-canceled" : "exchange/FAK remainder cancel",
                            self_canceled, explicit_reject,
                            stdCode ? stdCode : "", localid, leftQty, total_qty);
        }
        return;
    }

    // 非撤单回报: 把剩余未成交手数透传给 Executor 收缩本地在途 (leftQty<=0 全成终态自动移除)
    if (_deps.executor)
        _deps.executor->notifyOrderTerminal(localid, leftQty, false);

    if (leftQty <= 0.0) {
        _closeout_pending_ids.erase(localid);
        if (rm_active && _deps.portfolio) {
            bool flat_for_mode = false;
            const bool hedge_only = _deps.executor && _deps.executor->getConfig().hedge_delta_only;
            if (hedge_only) {
                flat_for_mode = std::abs(_deps.portfolio->getNetDelta()) < 0.01;
            } else {
                flat_for_mode = !hasUnresolvedTargetPosition();
            }
            const bool no_local_inflight = !_deps.executor || _deps.executor->getTrackedInflightCount() == 0;
            if (flat_for_mode && no_local_inflight) {
                WTSLogger::info("[CLOSEOUT] sid={} all target positions reached and closeout orders terminal, "
                                "marking COMPLETED", _deps.strategy_id ? _deps.strategy_id : "");
                _deps.risk_monitor->markCloseoutCompleted(0);
            }
        }
    }
    (void)now_ms;
}

bool CloseoutOrchestrator::hasUnresolvedTargetPosition() const
{
    if (!_deps.portfolio)
        return false;
    for (const auto& c : _deps.portfolio->getAllContractsSnapshot()) {
        if (std::abs(c.position - c.target_position) >= 0.5)
            return true;
    }
    return false;
}

void CloseoutOrchestrator::checkNonTradingFailedFinalForState(bool is_trading_session)
{
    if (is_trading_session || !_deps.risk_monitor || !_deps.portfolio)
        return;
    if (_deps.risk_monitor->getCloseoutSub() != CloseoutSub::FAILED)
        return;

    const auto info = _deps.risk_monitor->getCloseoutSubInfo();
    const bool residual = hasUnresolvedTargetPosition();
    const bool budget_exhausted = (info.retry_count >= info.max_retries) || info.max_retry_reported;
    if (!residual && !budget_exhausted)
        return;

    // 已置 max_retry_reported 时 markCloseoutUnresolvedFinal 只保持幂等不再重复告警
    std::string codes;
    for (const auto& c : _deps.portfolio->getAllContractsSnapshot()) {
        if (std::abs(c.position - c.target_position) >= 0.5) {
            if (!codes.empty()) codes += ",";
            codes += c.code + ":" + std::to_string(static_cast<long long>(std::llround(c.position - c.target_position)));
        }
    }
    const std::string detail = fmt::format(
        "sid={} non-trading session closeout unresolved: residual={} budget_exhausted={} retries={}/{} legs=[{}]",
        _deps.strategy_id ? _deps.strategy_id : "",
        residual, budget_exhausted, info.retry_count, info.max_retries, codes);

    _deps.risk_monitor->markCloseoutUnresolvedFinal(detail);
}

void CloseoutOrchestrator::finalizeAtSessionEnd(uint64_t now_ms)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.risk_monitor)
        return;
    auto cs_at_end = _deps.risk_monitor->getCloseoutSub();
    if (cs_at_end != CloseoutSub::IDLE && cs_at_end != CloseoutSub::COMPLETED) {
        WTSLogger::warn("UftFutuMmStrategy[{}] session end with non-terminal closeout state={}, force mark FAILED",
                        _deps.strategy_id, static_cast<int>(cs_at_end));
        _deps.risk_monitor->markCloseoutFailed(now_ms);
        if (hasUnresolvedTargetPosition()) {
            _deps.risk_monitor->markCloseoutUnresolvedFinal(
                fmt::format("sid={} session_end residual positions not flattened", _deps.strategy_id ? _deps.strategy_id : ""));
        }
    }
    resetExecutionTrackingLocked();
    if (_deps.executor)
        _deps.executor->reset();
}

void CloseoutOrchestrator::resetSession()
{
    RecursiveSpinGuard _g(_lock);
    resetExecutionTrackingLocked();
    _day_closeout_done = false;
    _day_closeout_done_tdate = 0;
    _completed_cancel_sent = false;
    _session_resume_ready.store(false, std::memory_order_release);
    _session_flag_valid = false;
    _last_is_trading_session = true;
    _observed_section_key.clear();
    _observed_section_entry_min = 0;
    _observed_section_entry_steady_ms = 0;
    _failed_episode_active = false;
    _failed_origin_section_key.clear();
    _failed_cleanup_done_key.clear();
    if (_deps.executor)
        _deps.executor->reset();
}

} // namespace futu
