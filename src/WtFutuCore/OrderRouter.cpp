/*!
 * \file OrderRouter.cpp
 * \brief Unified Order Router implementation for non-MM sources
 */
#include "OrderRouter.h"
#include "OrderApiGuard.h"
#include "UnifiedOrderTracker.h"
#include "../Includes/WTSMarcos.h"
#include "../Includes/IUftStraCtx.h"
#include "../WTSTools/WTSLogger.h"
#include "../Share/TimeUtils.hpp"

namespace futu
{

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
    rc.limit = limit;
    rc.window_ms = window_ms;
}

OrderSubmitResult
OrderRouter::submitBuy(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag)
{
    RecursiveSpinGuard _g(_lock);
    OrderSubmitResult result;

    // 价格0保护 — 防止无效价格下单
    if (price <= 0) {
        result.rejected = true;
        WTSLogger::error("OrderRouter: BUY {} rejected - invalid price={}", code, price);
        return result;
    }

    // 1. Rate limit check
    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    if (!checkRateLimit(src, now_ms)) {
        result.rate_limited = true;
        WTSLogger::warn("OrderRouter: BUY {} {}@{} rate limited (src={})", code, qty, price, static_cast<int>(src));
        return result;
    }

    // 2. Self-trade prevention
    if (checkSelfTrade(code, true, price)) {
        result.self_trade_blocked = true;
        WTSLogger::warn("OrderRouter: BUY {} {}@{} blocked by self-trade prevention", code, qty, price);
        return result;
    }

    // 3. Execute via ctx API
    result.localids = orderApiCall([&] { return ctx->stra_buy(code, price, qty, flag); });

    // 4. Track active order
    if (!result.localids.empty()) {
        for (uint32_t localid : result.localids) {
            recordActiveOrder(localid, code, true, price, qty, src, now_ms);
            if (_perf)
                _perf->recordOrderPlaced();
        }
    }

    return result;
}

OrderSubmitResult
OrderRouter::submitSell(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag)
{
    RecursiveSpinGuard _g(_lock);
    OrderSubmitResult result;

    // 价格0保护 — 防止无效价格下单
    if (price <= 0) {
        result.rejected = true;
        WTSLogger::error("OrderRouter: SELL {} rejected - invalid price={}", code, price);
        return result;
    }

    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    if (!checkRateLimit(src, now_ms)) {
        result.rate_limited = true;
        WTSLogger::warn("OrderRouter: SELL {} {}@{} rate limited (src={})", code, qty, price, static_cast<int>(src));
        return result;
    }

    if (checkSelfTrade(code, false, price)) {
        result.self_trade_blocked = true;
        WTSLogger::warn("OrderRouter: SELL {} {}@{} blocked by self-trade prevention", code, qty, price);
        return result;
    }

    result.localids = orderApiCall([&] { return ctx->stra_sell(code, price, qty, flag); });

    if (!result.localids.empty()) {
        for (uint32_t localid : result.localids) {
            recordActiveOrder(localid, code, false, price, qty, src, now_ms);
            if (_perf)
                _perf->recordOrderPlaced();
        }
    }

    return result;
}

OrderSubmitResult OrderRouter::submitExitLong(
    wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag)
{
    RecursiveSpinGuard _g(_lock);
    OrderSubmitResult result;

    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    if (!checkRateLimit(src, now_ms)) {
        result.rate_limited = true;
        WTSLogger::warn("OrderRouter: EXIT_LONG {} {}@{} rate limited", code, qty, price);
        return result;
    }

    // Self-trade: closing long = selling, check against MM buy orders
    if (checkSelfTrade(code, false, price)) {
        result.self_trade_blocked = true;
        WTSLogger::warn("OrderRouter: EXIT_LONG {} {}@{} blocked by self-trade prevention", code, qty, price);
        return result;
    }

    uint32_t localid = orderApiCall([&] { return ctx->stra_exit_long(code, price, qty, isToday, flag); });
    if (localid != 0) {
        result.localids.push_back(localid);
        recordActiveOrder(localid, code, false, price, qty, src, now_ms);
        if (_perf)
            _perf->recordOrderPlaced();
    }

    return result;
}

OrderSubmitResult OrderRouter::submitExitShort(
    wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag)
{
    RecursiveSpinGuard _g(_lock);
    OrderSubmitResult result;

    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    if (!checkRateLimit(src, now_ms)) {
        result.rate_limited = true;
        WTSLogger::warn("OrderRouter: EXIT_SHORT {} {}@{} rate limited", code, qty, price);
        return result;
    }

    // Self-trade: closing short = buying, check against MM sell orders
    if (checkSelfTrade(code, true, price)) {
        result.self_trade_blocked = true;
        WTSLogger::warn("OrderRouter: EXIT_SHORT {} {}@{} blocked by self-trade prevention", code, qty, price);
        return result;
    }

    uint32_t localid = orderApiCall([&] { return ctx->stra_exit_short(code, price, qty, isToday, flag); });
    if (localid != 0) {
        result.localids.push_back(localid);
        recordActiveOrder(localid, code, true, price, qty, src, now_ms);
        if (_perf)
            _perf->recordOrderPlaced();
    }

    return result;
}

void OrderRouter::cancelOrder(wtp::IUftStraCtx* ctx, uint32_t localid)
{
    RecursiveSpinGuard _g(_lock);
    // 标记 pending_cancel (与 cancelAllBySource/cancelByPair 一致),
    // 使 getActiveOrders/totalActiveOrders 在 cancel-ack 窗口内不再视其为活跃.
    // 12-06 U5-A4: 用 _order_source_map 定位来源桶 (原实现全 source×全订单 O(N)
    // 线性扫描; map 未命中 = 单已终态/非本 router 单, 无需标记, 撤单照发幂等)
    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    auto src_it = _order_source_map.find(localid);
    if (src_it != _order_source_map.end()) {
        auto orders_it = _active_orders.find(static_cast<int>(src_it->second));
        if (orders_it != _active_orders.end()) {
            for (auto& info : orders_it->second) {
                if (info.localid == localid && !info.pending_cancel) {
                    info.pending_cancel = true;
                    info.pending_cancel_ts = now_ms; // V10-P1-2b: 宽限期计数基准
                    break;
                }
            }
        }
    }
    orderApiCall([&] { return ctx->stra_cancel(localid); });
    if (_perf)
        _perf->recordCancelSent();
}

uint32_t OrderRouter::getActiveCountBySource(Source src, uint64_t now_ms) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _active_orders.find(static_cast<int>(src));
    if (it == _active_orders.end())
        return 0;
    // 默认口径 (now_ms==0): 排除 pending_cancel (与 totalActiveOrders/getActiveOrders 一致).
    // 宽限口径 (now_ms!=0, CloseoutExecutor 门禁用): 撤出未超 PENDING_CANCEL_GRACE_MS 的
    // pending_cancel 单仍计入 —— 原排除规则正是 V10-P1-2b 的过冲向量 (撤单静默失败时
    // 计数提前归零 → 代际重叠下单); 宽限期上界同时防止 ack 永久丢失导致门禁卡死.
    uint32_t n = 0;
    for (const auto& info : it->second) {
        if (!info.pending_cancel)
            ++n;
        else if (
            now_ms != 0 && info.pending_cancel_ts != 0 && now_ms > info.pending_cancel_ts &&
            now_ms - info.pending_cancel_ts < PENDING_CANCEL_GRACE_MS)
            ++n;
    }
    return n;
}

void OrderRouter::cancelAllBySource(wtp::IUftStraCtx* ctx, Source src)
{
    RecursiveSpinGuard _g(_lock);
    auto key = static_cast<int>(src);
    auto it = _active_orders.find(key);
    if (it == _active_orders.end())
        return;

    // Mark orders as pending_cancel before sending cancel request.
    // This prevents self-trade check from treating them as active orders
    // during the cancel-acknowledge window.
    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    for (auto& info : it->second) {
        if (!info.pending_cancel) {
            info.pending_cancel = true;
            info.pending_cancel_ts = now_ms; // V10-P1-2b: 宽限期计数基准
            orderApiCall([&] { return ctx->stra_cancel(info.localid); });
            if (_perf)
                _perf->recordCancelSent();
        }
    }
}

void OrderRouter::registerPairOrder(uint32_t localid, const std::string& pair_id, bool is_close)
{
    RecursiveSpinGuard _g(_lock);
    _oid_to_pair[localid] = pair_id;
    _oid_to_pair_close[localid] = is_close; // V10-P2-10
}

size_t OrderRouter::cancelByPair(wtp::IUftStraCtx* ctx, const std::string& pair_id, int channel)
{
    RecursiveSpinGuard _g(_lock);
    // 收集该 pair 全部活跃 localid (含历史加仓组, A7)
    // V10-P2-10: channel 过滤 —— 0=全部 / 1=仅 open 族 / 2=仅 close 族。
    // 通道未知 (未登记 is_close) 的 id 仅在 channel==0 时撤销, 防盲撤另一通道在飞单。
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
    uint64_t now_ms = _now_ms > 0 ? _now_ms : TimeUtils::getLocalTimeNow();
    for (uint32_t oid : ids) {
        bool sent = false;
        if (orders_it != _active_orders.end()) {
            for (auto& info : orders_it->second) {
                if (info.localid == oid) {
                    if (!info.pending_cancel) {
                        info.pending_cancel = true;
                        info.pending_cancel_ts = now_ms; // V10-P1-2b: 宽限期计数基准
                        orderApiCall([&] { return ctx->stra_cancel(oid); });
                        if (_perf)
                            _perf->recordCancelSent();
                        ++n;
                    }
                    sent = true;
                    break;
                }
            }
        }
        // 订单不在活跃表 (可能已 finalize 但 tag 未清): 防御性补撤, 幂等.
        // 旧条件额外要求 orders_it==end (ARBITRAGE 桶不存在), 但桶在构造时预创建,
        // 恒不成立 → 防御性补撤不可达. 改为仅判 !sent.
        if (!sent) {
            orderApiCall([&] { return ctx->stra_cancel(oid); });
            if (_perf)
                _perf->recordCancelSent();
            ++n;
        }
    }
    return n;
}

size_t OrderRouter::escalateStaleCancels(wtp::IUftStraCtx* ctx, uint64_t now_ms, uint8_t max_retries)
{
    if (!ctx || now_ms == 0)
        return 0;
    RecursiveSpinGuard _g(_lock);
    size_t resent = 0;
    for (auto& kv : _active_orders) {
        for (auto& info : kv.second) {
            if (!info.pending_cancel || info.pending_cancel_ts == 0)
                continue;
            if (now_ms <= info.pending_cancel_ts || now_ms - info.pending_cancel_ts <= PENDING_CANCEL_GRACE_MS)
                continue;
            if (info.cancel_retries >= max_retries) {
                if (!info.cancel_escalated) {
                    info.cancel_escalated = true;
                    WTSLogger::error("[ROUTER] Cancel ZOMBIE: order {} {} x{} pending-cancel unresolved after {} "
                                     "retries — residual exposure possible, reconcile on channel-ready",
                                     info.localid,
                                     info.code,
                                     info.qty,
                                     max_retries);
                }
                continue;
            }
            orderApiCall([&] { return ctx->stra_cancel(info.localid); });
            if (_perf)
                _perf->recordCancelSent();
            info.pending_cancel_ts = now_ms; // 刷新宽限窗
            ++info.cancel_retries;
            ++resent;
            WTSLogger::warn("[ROUTER] Cancel retry #{}: order {} {} (pending-cancel >{}ms)",
                            info.cancel_retries,
                            info.localid,
                            info.code,
                            PENDING_CANCEL_GRACE_MS);
        }
    }
    return resent;
}

bool OrderRouter::checkSelfTrade(const char* code, bool is_buy, double price) const
{
    RecursiveSpinGuard _g(_lock);
    if (!_mm_tracker)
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
    RecursiveSpinGuard _g(_lock);
    auto key = static_cast<int>(src);
    auto& orders = _active_orders[key];

    ActiveOrderInfo info;
    info.localid = localid;
    info.code = code;
    info.is_buy = is_buy;
    info.price = price;
    info.qty = qty;
    info.source = src;
    info.submit_ts = now_ms;

    orders.push_back(std::move(info));
    _order_source_map[localid] = src;
}

} // namespace futu
