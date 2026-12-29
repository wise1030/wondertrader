/*!
 * \file OrderRouter.cpp
 * \brief Unified Order Router implementation for non-MM sources
 */
#include "order/OrderRouter.h"
#include "order/OrderApiGuard.h"
#include "order/UnifiedOrderTracker.h"
#include "../../Includes/WTSMarcos.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/TimeUtils.hpp"
#include <cmath>

namespace futu
{

namespace
{
inline bool isUrgentRiskSource(Source src)
{
    return src == Source::RISK_REDUCE || src == Source::CLOSEOUT;
}
} // namespace

OrderRouter::OrderRouter()
{
    RecursiveSpinGuard _g(_lock);
    // Pre-allocate rate counters for all sources
    _rate_counters[static_cast<int>(Source::ARBITRAGE)] = RateCounter{};
    _rate_counters[static_cast<int>(Source::HEDGING)] = RateCounter{};
    _rate_counters[static_cast<int>(Source::CLOSEOUT)] = RateCounter{};
    _rate_counters[static_cast<int>(Source::RISK_REDUCE)] = RateCounter{}; // V8-R6/P2-3

    // Pre-allocate active order lists with reasonable capacity
    _active_orders[static_cast<int>(Source::ARBITRAGE)].reserve(16);
    _active_orders[static_cast<int>(Source::HEDGING)].reserve(8);
    _active_orders[static_cast<int>(Source::CLOSEOUT)].reserve(8);
    _active_orders[static_cast<int>(Source::RISK_REDUCE)].reserve(8); // V8-R6/P2-3
}

void OrderRouter::setRateLimit(Source src, uint32_t limit, uint32_t window_ms)
{
    RecursiveSpinGuard _g(_lock);
    auto key = static_cast<int>(src);
    auto& rc = _rate_counters[key];
    if (limit > 0 && window_ms == 0) {
        WTSLogger::warn("OrderRouter setRateLimit src={} limit={} invalid window_ms=0 -> fallback 1000ms window "
                        "(prevent window reset every check disabling rate limit)", key, limit);
        window_ms = 1000;
    }
    rc.limit = limit;
    rc.window_ms = window_ms;
}

void OrderRouter::setMmCancelRequestHook(std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> fn)
{
    RecursiveSpinGuard _g(_lock);
    _mm_cancel_hook = std::move(fn);
}

uint64_t OrderRouter::clockNowMsLocked() const
{
    // 与 pending_cancel_ts 写入严格同一时钟源: _now_ms>0 用 replay/注入时钟, 否则本地 epoch ms
    return _now_ms > 0 ? _now_ms : static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
}

OrderSubmitResult
OrderRouter::submitBuy(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag)
{
    OrderSubmitResult result;
    const char* safeCode = code ? code : "";

    // C3-04: 四入口统一参数校验 (NaN/Inf/非正价格, 非有限或 <1 手数量一律拒绝, 不发 stra_*)
    if (!ctx || !code || !*code || !std::isfinite(price) || price <= 0.0 || !std::isfinite(qty) || qty < 1.0) {
        result.rejected = true;
        WTSLogger::warn("OrderRouter: BUY {} rejected - invalid price={} qty={}", safeCode, price, qty);
        return result;
    }
    const double orderQty = std::floor(qty); // CORE-13.3: 整数手 floor

    bool needMmCancel = false;
    bool mmCancelIsBidSide = false;
    std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> mmHook;
    {
        RecursiveSpinGuard _g(_lock);
        uint64_t now_ms = clockNowMsLocked();
        if (!checkRateLimit(src, now_ms)) {
            result.rate_limited = true;
            WTSLogger::warn("OrderRouter: BUY {} {}@{} rate limited (src={})", safeCode, orderQty, price, static_cast<int>(src));
        } else if (checkSelfTradeForSource(safeCode, true, price, src)) {
            result.self_trade_blocked = true;
            WTSLogger::warn("OrderRouter: BUY {} {}@{} blocked by self-trade prevention", safeCode, orderQty, price);
            if (isUrgentRiskSource(src)) {
                // B4-08 CANCEL_MM_FIRST: 拟买与 MM 卖单冲突 -> 请求撤 MM ask 侧 (isBidSide=false)
                result.cooldown_ms = 200;
                needMmCancel = true;
                mmCancelIsBidSide = false;
                mmHook = _mm_cancel_hook;
            }
        } else {
            auto rawIds = orderApiCall([&] { return ctx->stra_buy(safeCode, price, orderQty, flag); });
            for (uint32_t localid : rawIds) {
                if (!isValidLocalId(localid)) {
                    WTSLogger::warn("OrderRouter: BUY {} ignored invalid localid={}", safeCode, localid);
                    continue;
                }
                if (_order_source_map.find(localid) != _order_source_map.end()) {
                    WTSLogger::warn("OrderRouter: BUY {} duplicate localid={} already tracked, skipped", safeCode, localid);
                    continue;
                }
                result.localids.push_back(localid);
                recordActiveOrder(localid, safeCode, true, price, orderQty, src, now_ms);
                if (_perf)
                    _perf->recordOrderPlaced();
            }
        }
    } // 先释放 _lock 再触发外部回调, 防回调嵌套/跨模块锁序反转

    if (needMmCancel && mmHook)
        mmHook(ctx, std::string(safeCode), mmCancelIsBidSide);
    return result;
}

OrderSubmitResult
OrderRouter::submitSell(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag)
{
    OrderSubmitResult result;
    const char* safeCode = code ? code : "";

    if (!ctx || !code || !*code || !std::isfinite(price) || price <= 0.0 || !std::isfinite(qty) || qty < 1.0) {
        result.rejected = true;
        WTSLogger::warn("OrderRouter: SELL {} rejected - invalid price={} qty={}", safeCode, price, qty);
        return result;
    }
    const double orderQty = std::floor(qty);

    bool needMmCancel = false;
    bool mmCancelIsBidSide = false;
    std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> mmHook;
    {
        RecursiveSpinGuard _g(_lock);
        uint64_t now_ms = clockNowMsLocked();
        if (!checkRateLimit(src, now_ms)) {
            result.rate_limited = true;
            WTSLogger::warn("OrderRouter: SELL {} {}@{} rate limited (src={})", safeCode, orderQty, price, static_cast<int>(src));
        } else if (checkSelfTradeForSource(safeCode, false, price, src)) {
            result.self_trade_blocked = true;
            WTSLogger::warn("OrderRouter: SELL {} {}@{} blocked by self-trade prevention", safeCode, orderQty, price);
            if (isUrgentRiskSource(src)) {
                // 拟卖与 MM 买单冲突 -> 请求撤 MM bid 侧 (isBidSide=true)
                result.cooldown_ms = 200;
                needMmCancel = true;
                mmCancelIsBidSide = true;
                mmHook = _mm_cancel_hook;
            }
        } else {
            auto rawIds = orderApiCall([&] { return ctx->stra_sell(safeCode, price, orderQty, flag); });
            for (uint32_t localid : rawIds) {
                if (!isValidLocalId(localid)) {
                    WTSLogger::warn("OrderRouter: SELL {} ignored invalid localid={}", safeCode, localid);
                    continue;
                }
                if (_order_source_map.find(localid) != _order_source_map.end()) {
                    WTSLogger::warn("OrderRouter: SELL {} duplicate localid={} already tracked, skipped", safeCode, localid);
                    continue;
                }
                result.localids.push_back(localid);
                recordActiveOrder(localid, safeCode, false, price, orderQty, src, now_ms);
                if (_perf)
                    _perf->recordOrderPlaced();
            }
        }
    }

    if (needMmCancel && mmHook)
        mmHook(ctx, std::string(safeCode), mmCancelIsBidSide);
    return result;
}

OrderSubmitResult OrderRouter::submitExitLong(
    wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag)
{
    OrderSubmitResult result;
    const char* safeCode = code ? code : "";

    if (!ctx || !code || !*code || !std::isfinite(price) || price <= 0.0 || !std::isfinite(qty) || qty < 1.0) {
        result.rejected = true;
        WTSLogger::warn("OrderRouter: EXIT_LONG {} rejected - invalid price={} qty={}", safeCode, price, qty);
        return result;
    }
    const double orderQty = std::floor(qty);

    // 真·CANCEL_MM_FIRST (先撤后平, 同一轮内完成):
    //   紧急纯平仓源 (RISK_REDUCE/CLOSEOUT) 且已装配 mmHook 时, 首检冲突先在锁外撤冲突侧 MM (Quoter 同步标 pendingCancel),
    //   随后 pass=1 在本轮立即发出纯平仓 FAK (不再先 block 本轮平仓再等 200ms 空转);
    //   未装 mmHook 的裸路由或非紧急源保持原 self_trade_blocked 拦截语义。
    for (int pass = 0; pass < 2; ++pass) {
        bool needMmCancel = false;
        bool mmCancelIsBidSide = false;
        bool retryAfterMmCancel = false;
        std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> mmHook;
        {
            RecursiveSpinGuard _g(_lock);
            uint64_t now_ms = clockNowMsLocked();
            if (!checkRateLimit(src, now_ms)) {
                result.rate_limited = true;
                WTSLogger::warn("OrderRouter: EXIT_LONG {} {}@{} rate limited", safeCode, orderQty, price);
            } else if (checkSelfTradeForSource(safeCode, false, price, src)) {
                if (isUrgentRiskSource(src) && _mm_cancel_hook && pass == 0) {
                    needMmCancel = true;
                    mmCancelIsBidSide = true; // 平多卖出冲突 MM 买盘 -> 撤 MM bid 侧
                    mmHook = _mm_cancel_hook;
                    retryAfterMmCancel = true;
                    WTSLogger::warn("OrderRouter: EXIT_LONG {} {}@{} STP conflict -> cancel MM bid first, submit exit same round",
                                    safeCode, orderQty, price);
                } else {
                    result.self_trade_blocked = true;
                    WTSLogger::warn("OrderRouter: EXIT_LONG {} {}@{} blocked by self-trade prevention", safeCode, orderQty, price);
                    if (isUrgentRiskSource(src)) {
                        result.cooldown_ms = 200;
                        needMmCancel = true;
                        mmCancelIsBidSide = true;
                        mmHook = _mm_cancel_hook;
                    }
                }
            } else {
                uint32_t localid = orderApiCall([&] { return ctx->stra_exit_long(safeCode, price, orderQty, isToday, flag); });
                if (isValidLocalId(localid)) {
                    if (_order_source_map.find(localid) == _order_source_map.end()) {
                        result.localids.push_back(localid);
                        recordActiveOrder(localid, safeCode, false, price, orderQty, src, now_ms);
                        if (_perf)
                            _perf->recordOrderPlaced();
                    } else {
                        WTSLogger::warn("OrderRouter: EXIT_LONG {} duplicate localid={} already tracked, skipped", safeCode, localid);
                    }
                } else if (localid != 0) {
                    WTSLogger::warn("OrderRouter: EXIT_LONG {} ignored invalid localid={}", safeCode, localid);
                }
            }
        }

        if (needMmCancel && mmHook)
            mmHook(ctx, std::string(safeCode), mmCancelIsBidSide);
        if (!retryAfterMmCancel)
            break;
    }
    return result;
}

OrderSubmitResult OrderRouter::submitExitShort(
    wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag)
{
    OrderSubmitResult result;
    const char* safeCode = code ? code : "";

    if (!ctx || !code || !*code || !std::isfinite(price) || price <= 0.0 || !std::isfinite(qty) || qty < 1.0) {
        result.rejected = true;
        WTSLogger::warn("OrderRouter: EXIT_SHORT {} rejected - invalid price={} qty={}", safeCode, price, qty);
        return result;
    }
    const double orderQty = std::floor(qty);

    for (int pass = 0; pass < 2; ++pass) {
        bool needMmCancel = false;
        bool mmCancelIsBidSide = false;
        bool retryAfterMmCancel = false;
        std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> mmHook;
        {
            RecursiveSpinGuard _g(_lock);
            uint64_t now_ms = clockNowMsLocked();
            if (!checkRateLimit(src, now_ms)) {
                result.rate_limited = true;
                WTSLogger::warn("OrderRouter: EXIT_SHORT {} {}@{} rate limited", safeCode, orderQty, price);
            } else if (checkSelfTradeForSource(safeCode, true, price, src)) {
                if (isUrgentRiskSource(src) && _mm_cancel_hook && pass == 0) {
                    needMmCancel = true;
                    mmCancelIsBidSide = false; // 平空买入冲突 MM 卖盘 -> 撤 MM ask 侧
                    mmHook = _mm_cancel_hook;
                    retryAfterMmCancel = true;
                    WTSLogger::warn("OrderRouter: EXIT_SHORT {} {}@{} STP conflict -> cancel MM ask first, submit exit same round",
                                    safeCode, orderQty, price);
                } else {
                    result.self_trade_blocked = true;
                    WTSLogger::warn("OrderRouter: EXIT_SHORT {} {}@{} blocked by self-trade prevention", safeCode, orderQty, price);
                    if (isUrgentRiskSource(src)) {
                        result.cooldown_ms = 200;
                        needMmCancel = true;
                        mmCancelIsBidSide = false;
                        mmHook = _mm_cancel_hook;
                    }
                }
            } else {
                uint32_t localid = orderApiCall([&] { return ctx->stra_exit_short(safeCode, price, orderQty, isToday, flag); });
                if (isValidLocalId(localid)) {
                    if (_order_source_map.find(localid) == _order_source_map.end()) {
                        result.localids.push_back(localid);
                        recordActiveOrder(localid, safeCode, true, price, orderQty, src, now_ms);
                        if (_perf)
                            _perf->recordOrderPlaced();
                    } else {
                        WTSLogger::warn("OrderRouter: EXIT_SHORT {} duplicate localid={} already tracked, skipped", safeCode, localid);
                    }
                } else if (localid != 0) {
                    WTSLogger::warn("OrderRouter: EXIT_SHORT {} ignored invalid localid={}", safeCode, localid);
                }
            }
        }

        if (needMmCancel && mmHook)
            mmHook(ctx, std::string(safeCode), mmCancelIsBidSide);
        if (!retryAfterMmCancel)
            break;
    }
    return result;
}

void OrderRouter::resetPendingCancelForRetry(uint32_t localid)
{
    if (localid == 0 || localid == UINT32_MAX)
        return;
    RecursiveSpinGuard _g(_lock);
    for (auto& kv : _active_orders) {
        for (auto& info : kv.second) {
            if (info.localid == localid) {
                info.pending_cancel = false;
                info.cancel_escalated = false;
                info.cancel_retries = 0;
                info.pending_cancel_ts = 0;
                info.last_cancel_attempt_ts = 0;
                info.next_cancel_attempt_ts = 0;
                info.last_escalated_alert_ts = 0;
            }
        }
    }
}

void OrderRouter::cancelOrder(wtp::IUftStraCtx* ctx, uint32_t localid)
{
    if (!ctx || !isValidLocalId(localid))
        return;
    RecursiveSpinGuard _g(_lock);
    // 标记 pending_cancel (与 cancelAllBySource/cancelByPair 一致),
    // 使 getActiveOrders/totalActiveOrders 在 cancel-ack 窗口内不再视其为活跃.
    uint64_t now_ms = clockNowMsLocked();
    auto src_it = _order_source_map.find(localid);
    if (src_it != _order_source_map.end()) {
        auto orders_it = _active_orders.find(static_cast<int>(src_it->second));
        if (orders_it != _active_orders.end()) {
            for (auto& info : orders_it->second) {
                if (info.localid == localid && !info.pending_cancel) {
                    info.pending_cancel = true;
                    info.pending_cancel_ts = now_ms; // V10-P1-2b: 宽限期计数基准 (内部时钟域)
                    info.last_cancel_attempt_ts = now_ms;
                    info.next_cancel_attempt_ts = 0;
                    info.cancel_retries = 0;
                    info.cancel_escalated = false;
                    info.last_escalated_alert_ts = 0;
                    break;
                }
            }
        }
    }
    bool ok = orderApiCall([&] { return ctx->stra_cancel(localid); });
    if (_cancel_req_hook)
        _cancel_req_hook(); // 含同步拒发 ok=false 的请求尝试
    if (ok) {
        if (_perf)
            _perf->recordCancelSent();
    }
}

uint32_t OrderRouter::getActiveCountBySource(Source src, uint64_t now_ms) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _active_orders.find(static_cast<int>(src));
    if (it == _active_orders.end())
        return 0;

    // CORE-07 同域时钟比较:
    //   pending_cancel_ts 由 clockNowMsLocked() 写入 (_now_ms>0 时为 replay 伪 epoch ~1.75e12,
    //   否则为本地 epoch ms)。调用方传入的 now_ms 在 CloseoutExecutor 里却是 ms-of-day (~5.3e7),
    //   旧代码 `now_ms - pending_cancel_ts` 恒下溢/恒 false 导致宽限期自上线起从未生效。
    (void)now_ms; // 参数仅保留签名兼容, 宽限比较恒用下方内部同域时钟
    // P0 修复: 不再因外部传 now_ms==0 (CloseoutExecutor DRAIN 生产调用全传 0) 关闭宽限期。
    // 统一用 clockNowMsLocked() —— 与 pending_cancel_ts 写入完全同一时钟源 (_now_ms>0 用 _now_ms, 否则本地 epoch ms)。
    const uint64_t ref_now = clockNowMsLocked();

    uint32_t n = 0;
    for (const auto& info : it->second) {
        if (!info.pending_cancel) {
            ++n;
        } else if (info.pending_cancel_ts > 0 && ref_now >= info.pending_cancel_ts &&
                   ref_now - info.pending_cancel_ts < PENDING_CANCEL_GRACE_MS) {
            ++n; // 宽限期内保守视为仍占额度 (撤单确认前活单仍可能成交)
        }
    }
    return n;
}

void OrderRouter::cancelAllBySource(wtp::IUftStraCtx* ctx, Source src)
{
    if (!ctx)
        return;
    RecursiveSpinGuard _g(_lock);
    auto key = static_cast<int>(src);
    auto it = _active_orders.find(key);
    if (it == _active_orders.end())
        return;

    // Mark orders as pending_cancel before sending cancel request.
    uint64_t now_ms = clockNowMsLocked();
    for (auto& info : it->second) {
        if (!info.pending_cancel) {
            info.pending_cancel = true;
            info.pending_cancel_ts = now_ms;
            info.last_cancel_attempt_ts = now_ms;
            info.next_cancel_attempt_ts = 0;
            info.cancel_retries = 0;
            info.cancel_escalated = false;
            info.last_escalated_alert_ts = 0;
            bool ok = orderApiCall([&] { return ctx->stra_cancel(info.localid); });
            if (_cancel_req_hook)
                _cancel_req_hook();
            if (!ok)
                info.next_cancel_attempt_ts = now_ms + CANCEL_FAILURE_BACKOFF_MS;
            else {
                if (_perf)
                    _perf->recordCancelSent();
            }
        }
    }
}

void OrderRouter::registerPairOrder(uint32_t localid, const std::string& pair_id, bool is_close)
{
    if (!isValidLocalId(localid))
        return;
    RecursiveSpinGuard _g(_lock);
    _oid_to_pair[localid] = pair_id;
    _oid_to_pair_close[localid] = is_close; // V10-P2-10
}

size_t OrderRouter::cancelByPair(wtp::IUftStraCtx* ctx, const std::string& pair_id, int channel)
{
    if (!ctx)
        return 0;
    RecursiveSpinGuard _g(_lock);
    // 收集该 pair 全部活跃 localid (含历史加仓组, A7)
    std::vector<uint32_t> ids;
    ids.reserve(4);
    for (const auto& kv : _oid_to_pair) {
        if (kv.second != pair_id)
            continue;
        if (channel != 0) {
            auto close_it = _oid_to_pair_close.find(kv.first);
            if (close_it == _oid_to_pair_close.end())
                continue; // 通道未知 → 过滤模式下跳过
            bool is_close = close_it->second;
            if ((channel == 1 && is_close) || (channel == 2 && !is_close))
                continue;
        }
        ids.push_back(kv.first);
    }
    if (ids.empty())
        return 0;

    auto key = static_cast<int>(Source::ARBITRAGE);
    auto orders_it = _active_orders.find(key);

    size_t n = 0;
    uint64_t now_ms = clockNowMsLocked();
    for (uint32_t oid : ids) {
        if (!isValidLocalId(oid))
            continue;
        bool sent = false;
        if (orders_it != _active_orders.end()) {
            for (auto& info : orders_it->second) {
                if (info.localid == oid) {
                    if (!info.pending_cancel) {
                        info.pending_cancel = true;
                        info.pending_cancel_ts = now_ms;
                        info.last_cancel_attempt_ts = now_ms;
                        info.next_cancel_attempt_ts = 0;
                        info.cancel_retries = 0;
                        info.cancel_escalated = false;
                        info.last_escalated_alert_ts = 0;
                        bool ok = orderApiCall([&] { return ctx->stra_cancel(oid); });
                        if (_cancel_req_hook)
                            _cancel_req_hook();
                        if (ok) {
                            if (_perf)
                                _perf->recordCancelSent();
                            ++n;
                        } else {
                            info.next_cancel_attempt_ts = now_ms + CANCEL_FAILURE_BACKOFF_MS;
                        }
                    }
                    sent = true;
                    break;
                }
            }
        }
        // 订单不在活跃表 (可能已 finalize 但 tag 未清): 防御性补撤, 幂等.
        if (!sent) {
            bool ok = orderApiCall([&] { return ctx->stra_cancel(oid); });
            if (_cancel_req_hook)
                _cancel_req_hook();
            if (ok) {
                if (_perf)
                    _perf->recordCancelSent();
                ++n;
            }
        }
    }
    return n;
}

size_t OrderRouter::escalateStaleCancels(wtp::IUftStraCtx* ctx, uint64_t now_ms, uint8_t max_retries)
{
    if (!ctx)
        return 0;
    RecursiveSpinGuard _g(_lock);
    // 与 pending_cancel_ts 写入同源: _now_ms>0 时用内部时钟, 避免外部传入其它域参数混减
    const uint64_t effectiveNow = (_now_ms > 0) ? _now_ms : now_ms;
    if (effectiveNow == 0)
        return 0;

    size_t resent = 0;
    for (auto& kv : _active_orders) {
        for (auto& info : kv.second) {
            if (!info.pending_cancel || info.pending_cancel_ts == 0)
                continue;
            const uint64_t sinceMark = (effectiveNow >= info.pending_cancel_ts) ? (effectiveNow - info.pending_cancel_ts) : 0;

            // 正常重试阶段: 沿用撤单确认宽限期 (成功重试会刷新 pending_cancel_ts);
            // 已进入守护阶段 (cancel_retries >= max_retries) 不受 2s 宽限限制, 由下方 10s 间隔节流。
            if (info.cancel_retries < max_retries && sinceMark <= PENDING_CANCEL_GRACE_MS)
                continue;

            // stra_cancel 同步失败后的短退避 (或上次失败门限) 未到点不重试
            if (info.next_cancel_attempt_ts != 0 && effectiveNow < info.next_cancel_attempt_ts)
                continue;

            if (info.cancel_retries >= max_retries) {
                // B+ 撤单托管不放弃: 超 max_retries 仅进入 ≥10s 降频持续守护 (cancel_escalated 只代表已告警)
                if (info.last_cancel_attempt_ts != 0 && effectiveNow >= info.last_cancel_attempt_ts &&
                    effectiveNow - info.last_cancel_attempt_ts < CANCEL_WATCHDOG_INTERVAL_MS)
                    continue;

                if (!info.cancel_escalated) {
                    info.cancel_escalated = true;
                    info.last_escalated_alert_ts = effectiveNow;
                    WTSLogger::error("[ROUTER] Cancel ZOMBIE: order {} {} x{} pending-cancel unresolved after {} "
                                     "retries — entering >=10s watchdog cancel loop (never abandoned)",
                                     info.localid,
                                     info.code,
                                     info.qty,
                                     max_retries);
                } else if (effectiveNow >= info.last_escalated_alert_ts &&
                           effectiveNow - info.last_escalated_alert_ts >= CANCEL_ESCALATED_ALERT_INTERVAL_MS) {
                    info.last_escalated_alert_ts = effectiveNow;
                    WTSLogger::error("[ROUTER] Cancel ZOMBIE watchdog still active: order {} {} pending-cancel "
                                     "unresolved, continuing cancel every >=10s (retries={})",
                                     info.localid,
                                     info.code,
                                     info.cancel_retries);
                }
            }

            info.last_cancel_attempt_ts = effectiveNow;
            const bool ok = orderApiCall([&] { return ctx->stra_cancel(info.localid); });
            if (_cancel_req_hook)
                _cancel_req_hook(); // 含同步 false 的发撤尝试也计入请求压力
            if (!ok) {
                // CORE-07: stra_cancel 同步 false 不增成功重试、不刷成功重试时间戳, 仅设短退避下次再试
                info.next_cancel_attempt_ts = effectiveNow + CANCEL_FAILURE_BACKOFF_MS;
                continue;
            }

            info.next_cancel_attempt_ts = 0;
            if (_perf)
                _perf->recordCancelSent();
            if (info.cancel_retries < max_retries) {
                ++info.cancel_retries;
                info.pending_cancel_ts = effectiveNow; // 成功重试刷新宽限窗 (同内部时钟域)
            }
            ++resent;
            WTSLogger::warn("[ROUTER] Cancel retry sent: order {} {} retry_count={} (watchdog={})",
                            info.localid,
                            info.code,
                            info.cancel_retries,
                            info.cancel_retries >= max_retries);
        }
    }
    return resent;
}

bool OrderRouter::checkSelfTradeForSource(const char* code, bool is_buy, double price, Source src) const
{
    RecursiveSpinGuard _g(_lock);
    (void)src;
    if (!_mm_tracker || !code)
        return false;

    // 统一标准 STP 口径 (尊重 stp_enabled 配置, 排除 pendingCancel)。
    // 拍板红线修复: 纯平仓/紧急减仓通道不得被已发撤 (pendingCancel) 的本方 MM 单卡死 —
    // 原对紧急源额外纳入 pendingCancel 的保守拦截会在撤单在途期直接吞掉平仓指令, 故删除该额外拦截。
    return checkSelfTrade(code, is_buy, price);
}

bool OrderRouter::checkSelfTrade(const char* code, bool is_buy, double price) const
{
    RecursiveSpinGuard _g(_lock);
    if (!_mm_tracker || !code)
        return false;

    // Delegate to UnifiedOrderTracker's existing self-trade check
    auto result = _mm_tracker->checkSelfTrade(std::string(code), is_buy, price, /*is_market_order=*/false);
    if (result.has_risk) {
        WTSLogger::warn("[ROUTER] Self-trade blocked: {} {}@{} (conflict with active MM order)",
                        code,
                        is_buy ? "BUY" : "SELL",
                        price);
    }
    return result.has_risk;
}

void OrderRouter::onOrderDone(uint32_t localid)
{
    RecursiveSpinGuard _g(_lock);
    auto src_it = _order_source_map.find(localid);
    if (src_it == _order_source_map.end())
        return;

    Source src = src_it->second;
    _order_source_map.erase(src_it);
    _oid_to_pair.erase(localid); // A7: 同步清理 pair 映射
    _oid_to_pair_close.erase(localid); // V10-P2-10: 同步清理通道标记

    auto key = static_cast<int>(src);
    auto orders_it = _active_orders.find(key);
    if (orders_it == _active_orders.end())
        return;

    auto& orders = orders_it->second;
    for (auto it = orders.begin(); it != orders.end(); ++it) {
        if (it->localid == localid) {
            // Swap with last and pop (O(1) removal, order doesn't matter)
            *it = std::move(orders.back());
            orders.pop_back();
            return;
        }
    }
}

std::vector<ActiveOrderInfo> OrderRouter::getActiveOrders(Source src) const
{
    RecursiveSpinGuard _g(_lock);
    auto key = static_cast<int>(src);
    auto it = _active_orders.find(key);
    if (it == _active_orders.end())
        return {};
    // Filter out pending_cancel orders from the returned list
    std::vector<ActiveOrderInfo> result;
    for (const auto& info : it->second) {
        if (!info.pending_cancel)
            result.push_back(info);
    }
    return result;
}

std::vector<ActiveOrderInfo> OrderRouter::getAllOrdersBySourceIncludingPending(Source src) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _active_orders.find(static_cast<int>(src));
    if (it == _active_orders.end())
        return {};
    return it->second;
}

size_t OrderRouter::totalActiveOrders() const
{
    RecursiveSpinGuard _g(_lock);
    size_t total = 0;
    for (const auto& kv : _active_orders) {
        // Exclude pending_cancel orders from active count
        for (const auto& info : kv.second) {
            if (!info.pending_cancel)
                ++total;
        }
    }
    return total;
}

void OrderRouter::recordActiveOrder(
    uint32_t localid, const char* code, bool is_buy, double price, double qty, Source src, uint64_t now_ms)
{
    if (!isValidLocalId(localid))
        return;
    RecursiveSpinGuard _g(_lock);
    if (_order_source_map.find(localid) != _order_source_map.end())
        return; // 幂等: 同一 localid 不在多个 source 桶重复登记

    auto key = static_cast<int>(src);
    auto& orders = _active_orders[key];

    ActiveOrderInfo info;
    info.localid = localid;
    info.code = code ? code : "";
    info.is_buy = is_buy;
    info.price = price;
    info.qty = qty;
    info.source = src;
    info.submit_ts = now_ms;

    orders.push_back(std::move(info));
    _order_source_map[localid] = src;
}

} // namespace futu
