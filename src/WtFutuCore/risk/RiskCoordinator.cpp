/*!
 * \file RiskCoordinator.cpp
 * \brief 风控协调器实现 (从 StrategyCoordinator 拆分, P1.3 Step 2a)
 *
 * CORE-12 / CORE-02 / B4-06/07 / §4.3 整改 (2026-12-23):
 *   - taker 减仓与 forceFlat 全部纯平仓 (submitExitLong/Short), 有效发出才计手数与正常冷却;
 *   - STP/rate 拦截使用 result.cooldown_ms 或 200ms 短冷却, 不再 30s 长锁死;
 *   - IRREVERSIBLE 强平持续收敛 (_pending_force_flat, ≥500ms 补平直到持仓归零);
 *   - closeout defer/豁免仅用 isCloseoutActivelyFlattening();
 *   - halt 恢复路径 A 与 tick 恢复统一走 RiskResume::apply;
 *   - BLOCK_SIDE 补 RM 方向锁与边沿幂等存量撤单; WARN case 补限频日志处理。
 */
#include "risk/RiskCoordinator.h"
#include "core/StrategyCoordinator.h"   // CoordinatorConfig / TickContext
#include "risk/RiskResumeHelper.h"      // RiskResume
#include "core/FutuPortfolio.h"
#include "order/OrderRouter.h"
#include "order/OrderIdUtils.h"
#include "quoting/QuotePolicyChain.h"
#include "toxicity/SelfTradeCalibrator.h"
#include "infra/FutuTime.h"
#include <cmath>
#include "../../Share/TimeUtils.hpp"
#include "../../Share/fmtlib.h"
#include "../../WTSTools/WTSLogger.h"

namespace futu {

uint64_t RiskCoordinator::monotonicNowMs() const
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
        // 报告遗留一-4: 回测强平节流按回放时钟推进 (下限 >=1ms 避开 _last_force_flat_attempt_ms 0 哨兵)
        const uint64_t v = rfn();
        return v > 0 ? v : 1;
    }
    return steadyNowMs();
}

void RiskCoordinator::setMonotonicClockForTest(std::function<uint64_t()> clock_fn)
{
    std::lock_guard<std::mutex> lk(_clock_mtx);
    _clock_fn = std::move(clock_fn);
}

void RiskCoordinator::setReplayClockSource(std::function<uint64_t()> clock_fn)
{
    std::lock_guard<std::mutex> lk(_clock_mtx);
    _replay_clock_fn = std::move(clock_fn);
}

namespace
{
inline bool hasCriticalDailyLoss(const std::vector<RiskViolation>& vs)
{
    for (const auto& v : vs) {
        if (v.type == RiskLimitType::DAILY_LOSS && v.severity == RiskSeverity::CRITICAL)
            return true;
    }
    return false;
}
} // namespace

bool RiskCoordinator::checkTakerReduce(wtp::IUftStraCtx* ctx, uint64_t exchange_time_ms)
{
    if (!ctx || !_deps.portfolio || !_deps.order_router || !_deps.cfg)
        return false;
    if (_deps.cfg->taker_reduce_threshold <= 0.0)
        return false;

    // v7.1: 限频计时统一用 replay 时钟 (回测可复现); 未注入时回退墙钟
    uint64_t now_ms = exchange_time_ms > 0 ? exchange_time_ms : TimeUtils::getLocalTimeNow();
    bool triggered = false;

    _taker_candidates.clear();
    _deps.portfolio->forEachContractState([&](const ContractState& c) {
        if (c.max_position <= 0 || std::abs(c.position) < 1.0)
            return;
        double util = std::abs(c.position) / c.max_position;
        if (util < _deps.cfg->taker_reduce_threshold)
            return;
        // 每合约冷却 (支持每次独立的短冷却时长)
        auto it = _last_taker_reduce.find(c.code);
        if (it != _last_taker_reduce.end()) {
            const uint64_t ts0 = it->second.ts_ms;
            if (now_ms >= ts0 && now_ms - ts0 < it->second.cooldown_ms)
                return;
        }
        double target = c.max_position * _deps.cfg->taker_reduce_target_util;
        double qty = std::floor(std::abs(c.position) - target);
        qty = std::floor(clampReduceQty(qty, c.position)); // P0-2: 截到实际持仓, 不开反向仓
        if (qty < 1.0)
            return;
        bool is_long = c.position > 0;
        const double bid = (std::isfinite(c.bid1) && c.bid1 > 0) ? c.bid1 : 0.0;
        const double ask = (std::isfinite(c.ask1) && c.ask1 > 0) ? c.ask1 : 0.0;
        const double last = (std::isfinite(c.last_price) && c.last_price > 0) ? c.last_price : 0.0;
        double price = is_long ? (bid > 0 ? bid : (last > 0 ? last : ask))
                               : (ask > 0 ? ask : (last > 0 ? last : bid));
        if (!(price > 0) || !std::isfinite(price))
            return;
        _taker_candidates.push_back({c.code, c.position, c.max_position, target, qty, price, is_long, util});
    });

    // Phase 2 - 锁外提交纯平仓单
    for (const auto& cand : _taker_candidates) {
        const bool cover_today = riskIsCoverTodayCommodity(ctx, cand.code.c_str());
        bool is_today = true;
        if (cover_today) {
            // 今仓优先 (日内做市持仓以今仓为主), 仅本次未成功发出有效单时切换游标
            auto pit = _taker_cover_today_prefer.find(cand.code);
            is_today = (pit == _taker_cover_today_prefer.end()) ? true : pit->second;
        }

        OrderSubmitResult rr = cand.is_long
            ? _deps.order_router->submitExitLong(ctx, cand.code.c_str(), cand.price, cand.qty,
                                                 is_today, Source::RISK_REDUCE, 1)
            : _deps.order_router->submitExitShort(ctx, cand.code.c_str(), cand.price, cand.qty,
                                                  is_today, Source::RISK_REDUCE, 1);

        const bool short_cool = rr.rate_limited || rr.self_trade_blocked || rr.rejected ||
                                futu::countValidDistinctLocalIds(rr.localids) == 0;
        if (short_cool) {
            if (cover_today)
                _taker_cover_today_prefer[cand.code] = !is_today; // 失败时切换今/昨游标
            // STP / 限流按 result.cooldown_ms (如 200ms) 写短冷却, 无 cooldown_ms 默认 200ms 而非 30s 锁死;
            // 未真正发出有效单不写完整正常冷却。
            const uint64_t short_cd = (rr.cooldown_ms > 0) ? rr.cooldown_ms : 200ULL;
            _last_taker_reduce[cand.code] = CooldownStamp{now_ms, short_cd};
            WTSLogger::warn("[TAKER_REDUCE] {} close not sent (rate={} stp={} rej={} cooldown={}ms), retry after {}ms",
                            cand.code, rr.rate_limited, rr.self_trade_blocked, rr.rejected,
                            rr.cooldown_ms, short_cd);
            continue;
        }

        if (cover_today)
            _taker_cover_today_prefer[cand.code] = true; // 成功发出后复位今仓优先
        const auto valid_n = futu::countValidDistinctLocalIds(rr.localids);
        _last_taker_reduce[cand.code] = CooldownStamp{now_ms, _deps.cfg->taker_reduce_cooldown_ms};
        if (_deps.risk_monitor)
            _deps.risk_monitor->recordOrders(static_cast<uint32_t>(valid_n));
        triggered = true;
        WTSLogger::warn("[TAKER_REDUCE] {} {} {:.0f}@{} sent (pos={:.0f} max={:.0f}, ids={})",
                        cand.code, cand.is_long ? "EXIT_LONG" : "EXIT_SHORT",
                        cand.qty, cand.price, cand.position, cand.max_position, valid_n);
    }

    return triggered;
}

void RiskCoordinator::_drivePersistentForceFlat(wtp::IUftStraCtx* ctx, const TickContext& tc, bool force_immediate)
{
    if (!_deps.portfolio || !_deps.order_router || !ctx || !_deps.risk_monitor)
        return;

    bool any_pos = false;
    for (const auto& c : _deps.portfolio->getAllContractsSnapshot()) {
        if (std::abs(c.position) >= 0.5) {
            any_pos = true;
            break;
        }
    }
    if (!any_pos) {
        if (_pending_force_flat) {
            WTSLogger::info("[RISK] IRREVERSIBLE force-flat converged: all portfolio positions flat");
        }
        _pending_force_flat = false;
        _last_force_flat_attempt_ms = 0;
        return;
    }

    // 强平目标激活 (IRREVERSIBLE halt 或人工/升级 pending)
    if (_deps.risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE)
        _pending_force_flat = true;
    if (!_pending_force_flat)
        return;

    // closeout 正在活跃平仓: 安全让位不双平, 且 closeout 一停立即接管 (清上次节流起点)
    if (_deps.risk_monitor->isCloseoutActivelyFlattening()) {
        _last_force_flat_attempt_ms = 0;
        return;
    }

    const uint64_t now_s = monotonicNowMs();
    if (!force_immediate && _last_force_flat_attempt_ms != 0 &&
        now_s >= _last_force_flat_attempt_ms && now_s - _last_force_flat_attempt_ms < 500ULL)
        return;

    // 交易时段门: 非交易时段不强发, 保留 _pending_force_flat 并限频告警
    if (!tc.is_trading_session) {
        if (_last_ff_session_warn_ms == 0 || now_s < _last_ff_session_warn_ms ||
            now_s - _last_ff_session_warn_ms >= 10000ULL) {
            _last_ff_session_warn_ms = now_s;
            WTSLogger::warn("[RISK] IRREVERSIBLE force-flat pending outside trading session "
                            "(residual positions tracked, no order sent until trading session)");
        }
        return;
    }

    _last_force_flat_attempt_ms = now_s;
    _forceFlatPass(ctx, "HALT IRREVERSIBLE PERSISTENT FORCE FLAT");
}

double RiskCoordinator::_forceFlatPass(wtp::IUftStraCtx* ctx, const char* reason)
{
    if (!_deps.portfolio || !_deps.order_router || !ctx)
        return 0.0;

    // 先局部汇总 RISK_REDUCE 未终态单 (getActiveOrders 已排除 pending_cancel)
    std::unordered_map<std::string, double> close_sell_inflight;
    std::unordered_map<std::string, double> close_buy_inflight;
    for (const auto& o : _deps.order_router->getActiveOrders(Source::RISK_REDUCE)) {
        if (!futu::isValidLocalId(o.localid) || o.qty <= 0)
            continue;
        if (o.is_buy)
            close_buy_inflight[o.code] += o.qty;
        else
            close_sell_inflight[o.code] += o.qty;
    }

    double total_sent = 0.0;
    for (const auto& c : _deps.portfolio->getAllContractsSnapshot()) {
        if (std::abs(c.position) < 1.0)
            continue;
        const double reserved = (c.position > 0) ? close_sell_inflight[c.code] : close_buy_inflight[c.code];
        const double need = std::max(0.0, std::abs(c.position) - reserved);
        if (need >= 1.0)
            total_sent += _liquidator.reduceContract(ctx, c.code, need, 1, reason);
    }
    return total_sent;
}

void RiskCoordinator::monitorHardGatesAnyState(wtp::IUftStraCtx* ctx, const TickContext& tc)
{
    if (!_deps.risk_monitor || !_deps.portfolio)
        return;

    // ① 持续强平收敛 (与 checkRisk 入口同一原语: 500ms steady 节流 + 在途量扣除 + 活跃 closeout 让位, 幂等)
    if (_deps.risk_monitor->isTradingHalted() &&
        _deps.risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE) {
        _pending_force_flat = true;
    }
    if (_pending_force_flat)
        _drivePersistentForceFlat(ctx, tc, false);

    // ② REVERSIBLE halt 硬闸升级监控: 绝不被 isCloseoutActiveForMmPause() 拦截 (closeout 非 IDLE 只拦恢复报价)
    // ③ 非 halt 且非 _pending_force_flat: 上面已直接走到这里, 无任何重活
    if (_deps.risk_monitor->isTradingHalted() &&
        _deps.risk_monitor->getHaltCategory() != RiskCategory::IRREVERSIBLE) {
        _monitorHardGatesWhileHalted(ctx, tc);
    }
}

bool RiskCoordinator::checkRisk(wtp::IUftStraCtx* ctx, const TickContext& tc, bool in_cooloff)
{
    if (!_deps.risk_monitor || !_deps.portfolio)
        return true;

    // CORE-12: 持续强平驱动放在 halt 分支早退 / closeout 让位 / _monitorHardGates IRREVERSIBLE 早退之前
    if (_deps.risk_monitor->isTradingHalted() &&
        _deps.risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE) {
        _pending_force_flat = true;
    }
    if (_pending_force_flat)
        _drivePersistentForceFlat(ctx, tc, false);

    // R8-a ORDER_RATE 自恢复 (与拒单退避解耦, 2026-12-24):
    // 仅当当前 ERROR 来源为 ORDER_RATE 且滑窗速率已回落 (checkRateLimits()==true ⟺ orders<max, 与无 ORDER_RATE
    // violation 同口径, 且 cancels/trades 也不超限) 时经 tryResumeFrom(ERROR) 回 NORMAL;
    // 绝不改写 _order_error_count (不污染拒单计数/不置 threshold-1), 也不把 ORDER_REJECT 来源的 ERROR 抢走自恢复。
    // 放在 closeout/halt 早退之前: tryResumeFrom(ERROR) 只清 qphase, processQuoting 另有 isCloseoutActiveForMmPause
    // 门拦截, closeout 期恢复 qphase 不会导致提前报价。
    if (_deps.trading_state &&
        _deps.trading_state->qphase.load(std::memory_order_acquire) == QuotingPhase::ERROR &&
        _deps.trading_state->errorOrigin() == TradingState::ERR_ORIGIN_ORDER_RATE) {
        if (_deps.risk_monitor->checkRateLimits()) {
            if (_deps.trading_state->tryResumeFrom(QuotingPhase::ERROR)) {
                _rate_breach_since_ms = 0;
                WTSLogger::info("[RISK] ORDER_RATE window recovered -> resume from ERROR to NORMAL "
                                "(origin=ORDER_RATE, order_error_count untouched)");
            }
        }
    }

    // Check if previously halted (hard limit)
    if (_deps.risk_monitor->isTradingHalted()) {
        // halt 期硬闸监控: closeout 非 IDLE (isCloseoutActiveForMmPause) 只拦截恢复报价, 绝不拦截硬闸升级监控。
        // 本方法每次 checkRisk 只在此处调用一次 _monitorHardGatesWhileHalted (升级一旦完成即 IRREVERSIBLE, 重复调幂等)。
        // 注意: 此处绝不再重设 _pending_force_flat=true —— 入口 _drivePersistentForceFlat 若已因持仓归零清除该标记,
        // 重设会使强平收敛标记卡死; 若本行监控新升级 IRREVERSIBLE, _monitorHardGatesWhileHalted 内部已自置该标记并驱动强平。
        _monitorHardGatesWhileHalted(ctx, tc);

        // closeout 活跃/停报保持窗口内禁止自动恢复; 注意 COMPLETED 不再用 isCloseoutTriggered 锁死强平,
        // MM 恢复仍由 isCloseoutActiveForMmPause 控制至跨 section reset。
        if (_deps.risk_monitor->isCloseoutActiveForMmPause()) {
            return false;
        }
        // IRREVERSIBLE 显式不可经自动恢复 (checkAndRecover 内部同样拒绝)
        if (_deps.risk_monitor->getHaltCategory() != RiskCategory::IRREVERSIBLE &&
            _deps.risk_monitor->checkAndRecover(_deps.portfolio) &&
            !_deps.risk_monitor->isTradingHalted()) {
            // 路径 A 恢复统一走 RiskResume::apply (含 riskWiden().reset() 与 RM.resumeQuoting/unblock 四件套)
            if (_deps.trading_state) {
                if (_deps.quote_chain) {
                    RiskResume::apply(*_deps.trading_state,
                                      *_deps.risk_monitor,
                                      _deps.quote_chain->riskWiden(),
                                      _deps.arb_executor,
                                      "halt-checkAndRecover",
                                      _deps.arb_manager);
                } else {
                    RiskWidenPolicy fallback_widen;
                    RiskResume::apply(*_deps.trading_state,
                                      *_deps.risk_monitor,
                                      fallback_widen,
                                      _deps.arb_executor,
                                      "halt-checkAndRecover-nochain",
                                      _deps.arb_manager);
                }
            }
            WTSLogger::info("StrategyCoordinator[{}]: Recovered from REVERSIBLE halt, resuming operations", tc.code);
            // fall through: 恢复成功后继续走正常风控检查
        } else {
            if (_deps.trading_state) {
                _deps.trading_state->setQuotingPhase(QuotingPhase::RISK_HALTED);
            }
            {
                uint64_t now_ms = monotonicNowMs();
                if (_last_halt_log_ms == 0 || now_ms < _last_halt_log_ms || now_ms - _last_halt_log_ms > 5000) {
                    WTSLogger::error("[RISK] Trading still halted (isTradingHalted=true), skipping risk check");
                    _last_halt_log_ms = now_ms;
                }
            }
            return false;
        }
    }

    if (_deps.risk_monitor->checkDeltaRate()) {
        if (_deps.trading_state) {
            _deps.trading_state->setQuotingPhase(QuotingPhase::RISK_HALTED);
        }
        if (_deps.cancel_all_quotes) _deps.cancel_all_quotes(ctx);
    }

    // R2.4: 策略性软响应 (delta util 0.8/0.9 → WIDEN_SPREAD)
    if (_deps.quote_chain) {
        double cur_util = _deps.portfolio ? _deps.portfolio->getRawPortfolioDeltaUtilization() : 0;
        double l1 = _deps.risk_monitor->getRateLimits().position_warning_l1;
        double l2 = _deps.risk_monitor->getRateLimits().position_warning_l2;
        bool halted = _deps.trading_state && _deps.trading_state->qphase == QuotingPhase::RISK_HALTED;
        _deps.quote_chain->riskWiden().tickSoft(cur_util, l1, l2, halted);
    }

    // P0-1.1: Active risk check every tick (复用缓冲, 零堆分配)
    _deps.risk_monitor->checkRiskLimits(_deps.portfolio, _violations_buf);
    auto& violations = _violations_buf;

    // 2026-12-22: 日亏锚缺失告警, 每日一次
    if (_deps.portfolio->hasMissingCloseBasisWithPrice()) {
        uint32_t tdate = ctx ? ctx->stra_get_date() : 0;
        if (tdate > 0 && _close_basis_alert_date != tdate) {
            _close_basis_alert_date = tdate;
            std::string msg = fmt::format(
                "close-basis anchor missing (preclose=0 with valid last price): mirror daily_pnl is diagnostic only; "
                "numeric DAILY_LOSS halt suppressed (no pre_settle fallback).");
            _deps.risk_monitor->broadcastRiskAlert("CLOSE_BASIS_MISSING", msg);
        }
    }

    // V10-R8-a: ORDER_RATE 持续违规 → 单轨 ERROR 暂停 (B4-06: preCheck 不再截胡 checkRisk)
    {
        uint64_t now_ms = tc.timestamp > 0 ? tc.timestamp : TimeUtils::getLocalTimeNow();
        bool rate_breach = false;
        for (const auto& v : violations) {
            if (v.type == RiskLimitType::ORDER_RATE) {
                rate_breach = true;
                break;
            }
        }
        if (rate_breach) {
            if (_rate_breach_since_ms == 0 || now_ms < _rate_breach_since_ms) {
                _rate_breach_since_ms = now_ms;
            } else if (
                _deps.risk_monitor->getRateLimits().order_rate_pause_ms > 0 && // 0=禁用 R8-a 护栏 (RiskLimitsConfig 注释契约)
                now_ms - _rate_breach_since_ms >= _deps.risk_monitor->getRateLimits().order_rate_pause_ms) {
                if (_deps.trading_state && _deps.trading_state->qphase != QuotingPhase::ERROR) {
                    // R8-a 用独立 ERR_ORIGIN_ORDER_RATE 标记, 不污染拒单 _order_error_count (与拒单退避解耦)
                    if (_deps.trading_state->setQuotingPhaseWithErrorOrigin(
                            QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_RATE)) {
                        if (_deps.cancel_all_quotes)
                            _deps.cancel_all_quotes(ctx);
                        if (_deps.quoting_paused_since)
                            _deps.quoting_paused_since->store(now_ms, std::memory_order_relaxed);
                        WTSLogger::error(
                            "[RISK] ORDER_RATE sustained breach {}ms -> ERROR pause (cancel-reject storm guard)",
                            now_ms - _rate_breach_since_ms);
                    }
                }
            }
        } else {
            _rate_breach_since_ms = 0;
        }
    }

    if (!violations.empty()) {
        RiskCategory category;
        RiskAction action = _deps.risk_monitor->determineActionWithCategory(
            violations, category,
            _deps.portfolio ? _deps.portfolio->hasStaleCostBasis() : false,
            _deps.portfolio ? _deps.portfolio->hasInvalidCloseBasis() : false);
        if (action != RiskAction::WARN)
            _warn_edge_active = false;

        switch (action) {
        case RiskAction::HALT_TRADING: {
            if (_deps.trading_state) {
                _deps.trading_state->setQuotingPhase(QuotingPhase::RISK_HALTED);
            }
            _deps.risk_monitor->haltTrading(category, _deps.portfolio->getTotalPnL(), hasCriticalDailyLoss(violations));

            if (_deps.cancel_all_quotes) _deps.cancel_all_quotes(ctx);
            const bool closeout_active = _deps.risk_monitor->isCloseoutActivelyFlattening();
            if (_deps.order_router) {
                if (!closeout_active)
                    _deps.order_router->cancelAllBySource(ctx, Source::CLOSEOUT);
                _deps.order_router->cancelAllBySource(ctx, Source::HEDGING);
                _deps.order_router->cancelAllBySource(ctx, Source::ARBITRAGE);
                _deps.order_router->cancelAllBySource(ctx, Source::RISK_REDUCE);
            }

            // IRREVERSIBLE → 持续强平收敛 (_pending_force_flat), closeout 活跃时让位, 停止后立即接管
            if (category == RiskCategory::IRREVERSIBLE && _deps.portfolio && _deps.order_router) {
                _pending_force_flat = true;
                if (closeout_active) {
                    _last_force_flat_attempt_ms = 0;
                    WTSLogger::warn("[RISK] HALT IRREVERSIBLE during active closeout: forceFlat deferred to active closeout "
                                    "(will take over immediately once closeout stops)");
                } else {
                    _drivePersistentForceFlat(ctx, tc, true);
                }
            }

            if (_deps.arb_executor) {
                AsyncArbConfig arbCfg = _deps.arb_executor->getConfig();
                arbCfg.enabled.store(false);
                _deps.arb_executor->setConfig(arbCfg);
                WTSLogger::error("StrategyCoordinator[{}]: Arbitrage executor disabled due to HALT_TRADING", tc.code);
            }
            break;
        }

        case RiskAction::PAUSE_QUOTING:
            break;

        case RiskAction::BLOCK_SIDE_LONG: {
            const bool already_risk_halted =
                _deps.trading_state && _deps.trading_state->qphase == QuotingPhase::RISK_HALTED;
            // 方向锁单源: rm->blockLong 写单源原子位并触发 false->true 边沿告警; ts->blockLong 幂等兜底
            if (_deps.risk_monitor) {
                _deps.risk_monitor->blockLong();
                _deps.risk_monitor->pauseQuoting();
            }
            if (_deps.trading_state) {
                _deps.trading_state->blockLong();
                _deps.trading_state->setQuotingPhase(QuotingPhase::RISK_HALTED);
            }
            // 幂等存量撤单: 回调只支持全撤 (无分侧参数), 在进入 RISK_HALTED 边沿全撤一次,
            // 避免停报期间旧报价留在场内挨逆向; 恢复路径会完整 unblock/reset。
            if (!already_risk_halted && _deps.cancel_all_quotes)
                _deps.cancel_all_quotes(ctx);
            if (_deps.arb_executor) {
                AsyncArbConfig arbCfg = _deps.arb_executor->getConfig();
                arbCfg.enabled.store(false);
                _deps.arb_executor->setConfig(arbCfg);
                WTSLogger::warn("StrategyCoordinator[{}]: Arbitrage executor disabled due to BLOCK_SIDE_LONG", tc.code);
            }
            WTSLogger::warn("[RISK] BLOCK_SIDE_LONG: halted until recovery");
            break;
        }

        case RiskAction::BLOCK_SIDE_SHORT: {
            const bool already_risk_halted =
                _deps.trading_state && _deps.trading_state->qphase == QuotingPhase::RISK_HALTED;
            if (_deps.risk_monitor) {
                _deps.risk_monitor->blockShort();
                _deps.risk_monitor->pauseQuoting();
            }
            if (_deps.trading_state) {
                _deps.trading_state->blockShort();
                _deps.trading_state->setQuotingPhase(QuotingPhase::RISK_HALTED);
            }
            if (!already_risk_halted && _deps.cancel_all_quotes)
                _deps.cancel_all_quotes(ctx);
            if (_deps.arb_executor) {
                AsyncArbConfig arbCfg = _deps.arb_executor->getConfig();
                arbCfg.enabled.store(false);
                _deps.arb_executor->setConfig(arbCfg);
                WTSLogger::warn("StrategyCoordinator[{}]: Arbitrage executor disabled due to BLOCK_SIDE_SHORT", tc.code);
            }
            WTSLogger::warn("[RISK] BLOCK_SIDE_SHORT: halted until recovery");
            break;
        }

        case RiskAction::WIDEN_SPREAD:
            if (_deps.quote_chain) {
                double cur_util = _deps.portfolio ? _deps.portfolio->getRawPortfolioDeltaUtilization() : 0;
                double l2 = _deps.risk_monitor->getRateLimits().position_warning_l2;
                _deps.quote_chain->riskWiden().onHardWiden(cur_util, l2);
            }
            break;

        case RiskAction::FLATTEN_POSITION:
            break;

        case RiskAction::WARN: {
            // B4-06: WARN 不再静默落 default —— 边沿首次 + 持续每 5s 限频记录日志并计数
            const uint64_t now_s = monotonicNowMs();
            if (!_warn_edge_active || now_s < _last_warn_action_ms || now_s - _last_warn_action_ms >= 5000ULL) {
                _warn_edge_active = true;
                _last_warn_action_ms = now_s;
                ++_warn_action_count;
                WTSLogger::warn("[RISK] RiskAction::WARN active: {} warning violation(s), first={} ({})",
                                violations.size(), static_cast<int>(violations.front().type),
                                violations.front().message);
            }
            break;
        }

        default:
            break;
        }
    } else {
        _warn_edge_active = false;
        if (_deps.trading_state && _deps.trading_state->qphase == QuotingPhase::RISK_HALTED) {
            bool hard_violation = _deps.risk_monitor->isTradingHalted() || _deps.risk_monitor->isQuotingPaused();
            bool delta_cleared = !_deps.risk_monitor->checkDeltaRate();
            if (delta_cleared && (!hard_violation || _deps.risk_monitor->canRecover(_deps.portfolio))) {
                if (_deps.quote_chain) {
                    RiskResume::apply(*_deps.trading_state,
                                      *_deps.risk_monitor,
                                      _deps.quote_chain->riskWiden(),
                                      _deps.arb_executor,
                                      "tick",
                                      _deps.arb_manager);
                } else {
                    RiskWidenPolicy fallback_widen;
                    RiskResume::apply(*_deps.trading_state,
                                      *_deps.risk_monitor,
                                      fallback_widen,
                                      _deps.arb_executor,
                                      "tick-nochain",
                                      _deps.arb_manager);
                }
                if (!hard_violation)
                    WTSLogger::info("StrategyCoordinator[{}]: (delta-rate halt recovery)", tc.code);
            }
        }
    }

    if (in_cooloff && _deps.self_trade_calibrator && tc.code.size() > 0) {
        _deps.self_trade_calibrator->decayCalibration(tc.code, tc.timestamp, _deps.cfg ? _deps.cfg->modules.toxicity_cooloff_ms : 5000);
    }

    return !_deps.trading_state || _deps.trading_state->qphase != QuotingPhase::RISK_HALTED;
}

void RiskCoordinator::_monitorHardGatesWhileHalted(wtp::IUftStraCtx* ctx, const TickContext& tc)
{
    if (!_deps.risk_monitor || !_deps.portfolio)
        return;
    // 已 IRREVERSIBLE: 持续强平已由 checkRisk 入口 _drivePersistentForceFlat 驱动, 此处不重复升级
    if (_deps.risk_monitor->getHaltCategory() == RiskCategory::IRREVERSIBLE)
        return;

    _deps.risk_monitor->checkRiskLimits(_deps.portfolio, _violations_buf);
    if (_violations_buf.empty())
        return;

    RiskCategory category = RiskCategory::REVERSIBLE;
    RiskAction action = _deps.risk_monitor->determineActionWithCategory(
        _violations_buf, category,
        _deps.portfolio->hasStaleCostBasis(),
        _deps.portfolio->hasInvalidCloseBasis());
    if (action != RiskAction::HALT_TRADING || category != RiskCategory::IRREVERSIBLE)
        return;

    WTSLogger::error("[RISK] halt-period monitor: risk worsened to IRREVERSIBLE while halted "
                     "(code={}, pnl={:.2f}) — escalating",
                     tc.code,
                     _deps.portfolio->getTotalPnL());
    _deps.risk_monitor->haltTrading(RiskCategory::IRREVERSIBLE, _deps.portfolio->getTotalPnL(), hasCriticalDailyLoss(_violations_buf));
    if (_deps.cancel_all_quotes)
        _deps.cancel_all_quotes(ctx);
    const bool closeout_active = _deps.risk_monitor->isCloseoutActivelyFlattening();
    if (_deps.order_router) {
        if (!closeout_active)
            _deps.order_router->cancelAllBySource(ctx, Source::CLOSEOUT);
        _deps.order_router->cancelAllBySource(ctx, Source::HEDGING);
        _deps.order_router->cancelAllBySource(ctx, Source::ARBITRAGE);
        _deps.order_router->cancelAllBySource(ctx, Source::RISK_REDUCE);
    }
    _pending_force_flat = true;
    if (closeout_active) {
        _last_force_flat_attempt_ms = 0;
        WTSLogger::warn("[RISK] halt-period IRREVERSIBLE during active closeout: forceFlatAll deferred to closeout");
    } else {
        _drivePersistentForceFlat(ctx, tc, true);
    }
    if (_deps.arb_executor) {
        AsyncArbConfig arbCfg = _deps.arb_executor->getConfig();
        arbCfg.enabled.store(false);
        _deps.arb_executor->setConfig(arbCfg);
    }
}

} // namespace futu
