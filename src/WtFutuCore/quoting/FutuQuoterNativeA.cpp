/*!
 * \file FutuQuoterNativeA.cpp
 * \brief 模式 A: 交易所原生 quote 报价对状态机 (stra_quote / stra_cancel_quote)
 *
 * 业务与安全规则 (AGENTS.md 终稿 + UFT 双 localid 配对支持):
 *   - 报价对为基本原子单位: 整对报入, 整对撤销 (stra_cancel_quote 传买腿 localid, 网关/上下文按配对撤整对);
 *   - 状态机 IDLE -> WORKING -> CANCEL_PENDING -> IDLE:
 *     * CANCEL_PENDING 未确认双腿终态前绝不发新对 (严禁撤单未确认叠单, 因网关 ReplaceId=NORMAL 不顶单替换);
 *     * 撤单请求在 CANCEL_PENDING 内按 quote_cancel_retry_ms 间隔节流重试 (兼容 Esunny OrderId 未回报时
 *       AwaitingOrderId 暂发不出撤单的现实, 下轮重试即可发出);
 *     * WORKING 中任一腿单独终态 (如买腿全成但卖腿仍在场) -> 立即撤剩余腿所在整对, 不留单边裸腿;
 *   - 双阈值滞回: WORKING 且双腿剩余量满足 min_valid_qty 深度且全宽在 (0, max_spread] 内 -> 保留不动;
 *     掉出考核带宽或深度不足才发起整对撤, 撤成后按 ObligationBand 窄目标 W_target 重新挂出;
 *   - 双腿手数统一 Q (>= base_qty 满手数且 >= min_valid_qty, 整数手), 满足跨所等量约束; 手数不因偏离/retreat 清 0;
 *   - 保守风控甲: allow 抑制/pending_drain 在原生报价上无法表达单腿 0 手, 统一按风控抑制停报处理 (撤整对、计豁免时长);
 *   - 腿 ID 登记于 _nq_tracked_lids 供 onOrder 状态机路由, 并同步登记 _recent_order_info 近期路由保留环
 *     (防先终态 on_order 后 on_trade 乱序漏接成交); 不进 UnifiedOrderTracker 普通 MM 池,
 *     避免通用 STALE/超时维护对 quote 腿误发普通 stra_cancel。scout 插件单走普通单槽与 tracker (level_index=200)。
 */
#include "quoting/FutuQuoter.h"
#include "order/OrderApiGuard.h"
#include "order/OrderIdUtils.h"
#include "order/UnifiedOrderTracker.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../WTSTools/WTSLogger.h"
#include <algorithm>
#include <cmath>

namespace futu
{

void FutuQuoter::sendNativeCancelUnlocked(wtp::IUftStraCtx* ctx, uint64_t now)
{
    if (!ctx)
        return;

    // 撤单在途节流: 未超重试间隔的重复触发直接合并, 不刷物理撤单请求
    if (_nq_state == NativePairState::CANCEL_PENDING && _nq_last_cancel_attempt_ms != 0) {
        const uint64_t retry_ms = _cfg.quote_cancel_retry_ms;
        if (retry_ms > 0 && now >= _nq_last_cancel_attempt_ms && (now - _nq_last_cancel_attempt_ms) < retry_ms)
            return;
    }

    const bool any_live_leg = (_nq_bid_lid != 0 && !_nq_bid_terminal) || (_nq_ask_lid != 0 && !_nq_ask_terminal);
    if (!any_live_leg) {
        _nq_state = NativePairState::IDLE;
        return;
    }

    // 接口契约 stra_cancel_quote 参数为报价对买单本地单号 (整对撤); 若买腿终态映射已不在仍可取, 优先传买腿 ID
    const uint32_t cancel_lid = (_nq_bid_lid != 0) ? _nq_bid_lid : _nq_ask_lid;
    const bool ok = orderApiCall([&] { return ctx->stra_cancel_quote(cancel_lid); });
    _nq_last_cancel_attempt_ms = now;
    if (_cancel_req_hook)
        _cancel_req_hook(); // B4-07: 撤单请求尝试计数 (含同步未发出)

    if (ok) {
        if (_nq_bid_lid != 0)
            noteSelfCancelledLocked(_nq_bid_lid);
        if (_nq_ask_lid != 0)
            noteSelfCancelledLocked(_nq_ask_lid);
        if (_perf)
            _perf->recordCancelSent();
    }
    // 无论本次物理请求是否立即发出, 进入 CANCEL_PENDING 由状态机持续跟踪终态与节流重试
    _nq_state = NativePairState::CANCEL_PENDING;
}

void FutuQuoter::onNativeLegOrderUnlocked(uint32_t localid, bool isCanceled, double leftQty)
{
    const double left = (leftQty > 0.0) ? leftQty : 0.0;
    bool touched = false;
    if (localid == _nq_bid_lid && _nq_bid_lid != 0) {
        touched = true;
        if (isCanceled || left <= 0.0) {
            _nq_bid_terminal = true;
            _nq_bid_left = 0.0;
        } else {
            // 限价单剩余手数单调不增: 取 min 防乱序旧快照把剩余量刷大
            _nq_bid_left = std::min(_nq_bid_left, left);
        }
    } else if (localid == _nq_ask_lid && _nq_ask_lid != 0) {
        touched = true;
        if (isCanceled || left <= 0.0) {
            _nq_ask_terminal = true;
            _nq_ask_left = 0.0;
        } else {
            _nq_ask_left = std::min(_nq_ask_left, left);
        }
    }
    if (!touched)
        return;

    if (_nq_bid_terminal && _nq_ask_terminal) {
        // 双腿均终态: 回到 IDLE (新对仅在下次 refresh 触发且受最小间隔保护)
        _nq_state = NativePairState::IDLE;
    } else if (_nq_state == NativePairState::WORKING && (_nq_bid_terminal != _nq_ask_terminal)) {
        // WORKING 中一腿单独终态而兄弟腿仍在场 -> 立即撤掉剩余腿所在整对, 防单边裸腿
        sendNativeCancelUnlocked(_ctx, effectiveNowLocked());
    }
}

uint32_t FutuQuoter::refreshNativeAUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt)
{
    risk_exempt = false;
    const uint64_t now = (req.now > 0) ? req.now : effectiveNowLocked();

    // 原生报价无法表达单腿 0 手: 任何 allow 抑制或流控阻断在模式 A 下按风控抑制整对停报处理
    if (!req.allow_bid || !req.allow_ask || req.verdict.pending_drain_bid || req.verdict.pending_drain_ask) {
        risk_exempt = true;
        sendNativeCancelUnlocked(ctx, now);
        return 0;
    }

    // CANCEL_PENDING: 等双腿终态确认, 期间只按节流重试撤, 绝不叠挂新对
    if (_nq_state == NativePairState::CANCEL_PENDING) {
        if (_nq_bid_terminal && _nq_ask_terminal) {
            _nq_state = NativePairState::IDLE;
            // 落入下方 IDLE 分支 (仍受 min_quote_interval_ms 限速)
        } else {
            sendNativeCancelUnlocked(ctx, now);
            return 0;
        }
    }

    const ObligationBandResult band = computeObligationBandForReq(req);

    // WORKING: 检查在场报价对是否仍符合保有滞回条件
    if (_nq_state == NativePairState::WORKING) {
        if (_nq_bid_terminal && _nq_ask_terminal) {
            _nq_state = NativePairState::IDLE;
        } else if (_nq_bid_terminal != _nq_ask_terminal) {
            sendNativeCancelUnlocked(ctx, now);
            return 0;
        } else {
            const double min_depth = std::max(1.0, _cfg.min_valid_qty);
            const double spread_ticks = (_cfg.tick_size > 0.0) ? ((_nq_ask_price - _nq_bid_price) / _cfg.tick_size) : 0.0;
            const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;
            // 非对称安全保有 (不追窄目标带漂移): 未穿对手价且未显著贴近对手侧 (变便宜外侧旧单不撤)
            long long guard_pt = static_cast<long long>(_cfg.obligation_max_spread_ticks);
            if (_cfg.price_protection && std::isfinite(_cfg.protect_ticks) && _cfg.protect_ticks >= 0.0)
                guard_pt = std::max(0LL, static_cast<long long>(std::llround(_cfg.protect_ticks))) +
                           std::max(2LL, static_cast<long long>(_cfg.obligation_max_spread_ticks / 4));
            ObligationBandInput rin;
            fillRetreatBandInputUnlocked(rin, now);
            const bool b_ret_ok = !rin.bid_retreat_active || (_nq_bid_price <= rin.bid_retreat_price + 1e-6);
            const bool a_ret_ok = !rin.ask_retreat_active || (_nq_ask_price >= rin.ask_retreat_price - 1e-6);
            const bool pos_ok = (req.best_ask <= 0.0 || _nq_bid_price <= req.best_ask - tick + 1e-6) &&
                                (req.best_bid <= 0.0 || _nq_bid_price <= req.best_bid + guard_pt * tick + 1e-6) &&
                                (req.best_bid <= 0.0 || _nq_ask_price >= req.best_bid + tick - 1e-6) &&
                                (req.best_ask <= 0.0 || _nq_ask_price >= req.best_ask - guard_pt * tick - 1e-6) &&
                                b_ret_ok && a_ret_ok;
            const bool keep_ok = (_nq_bid_left >= min_depth - 1e-9 && _nq_ask_left >= min_depth - 1e-9 &&
                                  obligationSpreadWithinLimit(spread_ticks, _cfg.obligation_max_spread_ticks) &&
                                  pos_ok);
            if (keep_ok)
                return 0; // 滞回保有: 场内报价对仍合规, 不改价不撤单

            // 掉出考核带宽/深度不足 -> 整对撤, 等撤成后再挂新对
            sendNativeCancelUnlocked(ctx, now);
            return 0;
        }
    }

    // IDLE: 挂新原生报价对 (前置失败退避与最小发单间隔限速)
    if (now < _nq_backoff_until_ms)
        return 0;
    const uint64_t min_interval = _cfg.quote_min_interval_ms;
    if (min_interval > 0 && _nq_last_send_ms > 0 &&
        (now < _nq_last_send_ms || (now - _nq_last_send_ms) < min_interval))
        return 0;

    if (!band.valid) {
        // 宽度风控 (pt_max 内无法满足 W_max): 原生报价对不挂新对, 计风控豁免时长
        risk_exempt = true;
        return 0;
    }

    const double qty = mainQtyObUnlocked();

    const auto ids = orderApiCall([&] {
        return ctx->stra_quote(_cfg.code.c_str(), band.bid, qty, band.ask, qty, "MM_OBLIGATION");
    });

    const bool ok_ids = isValidLocalId(ids.first) && isValidLocalId(ids.second) && ids.first != ids.second;
    if (ok_ids) {
        // 清空旧终对 ID, 只跟踪当前活跃对 (IDLE 态保证上一对双腿已终态)
        _nq_tracked_lids.clear();
        _nq_tracked_lids.insert(ids.first);
        _nq_tracked_lids.insert(ids.second);
        noteRecentOrderLocked(ids.first, OrderLevelInfo{OrderLevelInfo::KIND_A_QUOTE, 0, true});
        noteRecentOrderLocked(ids.second, OrderLevelInfo{OrderLevelInfo::KIND_A_QUOTE, 0, false});

        _nq_bid_lid = ids.first;
        _nq_ask_lid = ids.second;
        _nq_bid_price = band.bid;
        _nq_ask_price = band.ask;
        _nq_qty = qty;
        _nq_bid_left = qty;
        _nq_ask_left = qty;
        _nq_bid_terminal = false;
        _nq_ask_terminal = false;
        _nq_state = NativePairState::WORKING;
        _nq_last_send_ms = now;
        _nq_fail_streak = 0;
        if (_perf)
            _perf->recordQuotePlaced();
        return 2; // 新报入报价对含买卖两子腿, 计入 2 笔报单频率统计
    }

    // 失败或契约破坏 (如网关仍返回同号 {L,L}): 尽力撤掉可能产生的部分腿, 状态回 IDLE 并指数退避防刷拒单
    const uint32_t bad_first = ids.first;
    if (bad_first != 0 && bad_first != UINT32_MAX) {
        orderApiCall([&] { return ctx->stra_cancel_quote(bad_first); });
        if (_cancel_req_hook)
            _cancel_req_hook();
    }
    _nq_state = NativePairState::IDLE;
    _nq_bid_lid = _nq_ask_lid = 0;
    _nq_bid_left = _nq_ask_left = 0.0;
    _nq_bid_terminal = _nq_ask_terminal = true;
    if (_nq_fail_streak < 100000u)
        ++_nq_fail_streak;
    const uint32_t shift = (_nq_fail_streak > 1) ? std::min(_nq_fail_streak - 1, 4u) : 0u;
    const uint64_t backoff_ms = std::min<uint64_t>(10000ULL, (500ULL << shift));
    _nq_backoff_until_ms = now + backoff_ms;
    WTSLogger::warn("[NATIVE-QUOTE] {} pair insert rejected/invalid ids ({}, {}) -> fail-closed cancel attempt + backoff {}ms",
                    _cfg.code, ids.first, ids.second, backoff_ms);
    return 0;
}

} // namespace futu
