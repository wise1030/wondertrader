/*!
 * \file UnifiedOrderTracker.cpp
 * \brief Unified Order Tracker Implementation
 */

#include "order/UnifiedOrderTracker.h"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/TimeUtils.hpp"
#include <algorithm>
#include <limits>

namespace futu
{

//==============================================================================
// Internal: Track Order
//==============================================================================

uint32_t UnifiedOrderTracker::trackOrderInternal(uint32_t orderId,
                                                 uint32_t levelIndex,
                                                 const std::string& code,
                                                 double price,
                                                 double qty,
                                                 double placeMid,
                                                 uint64_t placeTime,
                                                 bool isBid,
                                                 bool isMM,
                                                 bool isArb)
{
    RecursiveSpinGuard _g(_lock);
    // CORE-08: 无效 localid (0=无单号, UINT32_MAX=柜台同步拒发哨兵) 直接忽略, 不占槽不计 pending
    if (orderId == 0 || orderId == UINT32_MAX)
        return UINT32_MAX;

    // CORE-08: localid 重复 (重发/回报重入) 幂等忽略 — 不重开槽、不累加 _order_count / _pending_*。
    // 返回既有槽位下标 (成功 track 亦返回槽位下标, 失败返回 UINT32_MAX)。
    auto dupIt = _order_index.find(orderId);
    if (dupIt != _order_index.end()) {
        const uint64_t warnNow = futu::steadyNowMs();
        if (_last_dup_track_warn_ms == 0 || warnNow < _last_dup_track_warn_ms ||
            warnNow - _last_dup_track_warn_ms >= 5000) {
            _last_dup_track_warn_ms = warnNow;
            WTSLogger::warn("UnifiedOrderTracker: duplicate localid {} track ignored (slot {} kept)", orderId, dupIt->second);
        }
        return dupIt->second;
    }

    if (!std::isfinite(qty))
        qty = 0.0; // 防御 NaN 手数污染 _pending_buy/sell_all 增量账

    // Get or allocate slot
    uint32_t index = !_free_slots.empty() ? _free_slots.back() : static_cast<uint32_t>(_orders.size());
    if (!_free_slots.empty())
        _free_slots.pop_back();
    else
        _orders.emplace_back();

    // Fill order info
    UnifiedOrderInfo& order = _orders[index];
    order.order_id = orderId;
    order.level_index = levelIndex;
    strncpy(order.code, code.c_str(), MAX_CODE_LEN - 1);
    order.code[MAX_CODE_LEN - 1] = '\0';
    order.price = price;
    order.qty = qty;
    order.filled_qty = 0;
    order.original_qty = qty; // 原始下单量, 供 recordOrderFill 判定完全成交 (不被 updateOrderQty 改写)
    order.place_mid = placeMid;
    order.place_time = placeTime;
    order.last_check = placeTime;
    order.last_inv_cancel_check = 0;
    order.cancel_time = 0;
    order.cancel_retry_count = 0;
    order.place_steady_ns = futu::steadyNowNs();
    order.cancel_steady_ns = 0;

    // Set flags
    order.flags = OrderFlags::IS_ACTIVE;
    if (isBid)
        order.flags = order.flags | OrderFlags::IS_BID;
    if (isMM)
        order.flags = order.flags | OrderFlags::IS_MM_ORDER;
    if (isArb)
        order.flags = order.flags | OrderFlags::IS_ARB_ORDER;
    order.cancel_reason = CancelReason::NONE;

    // Update indices
    _order_index[orderId] = index;
    _order_place_times[orderId] = placeTime;

    // Update per-contract indices
    _orders_by_code[code].push_back(orderId);
    _active_by_code[code].insert(index); // §20.7-S2: 活跃槽位索引 (新单恒 active)

    // F9: 全源 pending 增量 (新单恒 active 非 pendingCancel)
    addPendingQty(code.c_str(), isBid, qty);

    if (isMM) {
        if (isBid)
            _mm_buy_by_code[code].push_back(orderId);
        else
            _mm_sell_by_code[code].push_back(orderId);

        // Update best price cache
        updateBestPrices(code, price, isBid);
    }

    _order_count++;
    _generation.fetch_add(1, std::memory_order_relaxed);
    _stats.orders_placed++;

    return index;
}

//==============================================================================
// Untrack Order
//==============================================================================

void UnifiedOrderTracker::untrackOrder(uint32_t orderId, uint64_t currentTime)
{
    RecursiveSpinGuard _g(_lock);
    auto it = _order_index.find(orderId);
    if (it == _order_index.end())
        return;

    uint32_t index = it->second;
    UnifiedOrderInfo& order = _orders[index];
    std::string code = order.code;
    bool isBid = order.isBid();
    bool isMM = order.isMMOrder();
    double price = order.price;

    // F9/B+: 全源 pending 减量 (active 单 mark 时不再扣除, 统一在 untrack 时减)
    if (order.isActive())
        addPendingQty(code.c_str(), isBid, -order.qty);

    // Update statistics
    if (order.isPendingCancel()) {
        _stats.orders_canceled++;
        _stats.recordCancel(order.cancel_reason);

        // 统一使用 epoch ms (TimeUtils), 与 shouldCancelDueToRate 的调用方时间基准一致.
        // 旧代码用 steady_clock(开机起算), 与 epoch ms 相差数十年 → 撤单率统计恒≈0,
        // max_cancel_rate 限制形同虚设.
        _cancel_timestamps.push_back(currentTime > 0 ? currentTime
                                                     : static_cast<uint64_t>(TimeUtils::getLocalTimeNow()));
    } else {
        _stats.orders_filled++;
    }

    // Update average lifetime
    auto timeIt = _order_place_times.find(orderId);
    if (timeIt != _order_place_times.end()) {
        uint64_t placeTime = timeIt->second;
        uint64_t now = currentTime > 0 ? currentTime : placeTime;
        double lifetime = static_cast<double>(now >= placeTime ? now - placeTime : 0);
        if (_stats.orders_placed > 0) {
            _stats.avg_order_lifetime_ms =
                (_stats.avg_order_lifetime_ms * (_stats.orders_placed - 1) + lifetime) / _stats.orders_placed;
        }
        _order_place_times.erase(timeIt);
    }

    // Remove from per-contract indices
    {
        auto codeIt = _orders_by_code.find(code);
        if (codeIt != _orders_by_code.end()) {
            auto& ids = codeIt->second;
            ids.erase(std::remove(ids.begin(), ids.end(), orderId), ids.end());
            if (ids.empty())
                _orders_by_code.erase(codeIt);
        }
        // §20.7-S2: 活跃索引同步清除 (pending/zombie 集合按槽位无条件 erase)
        auto ait = _active_by_code.find(code);
        if (ait != _active_by_code.end()) {
            ait->second.erase(index);
            if (ait->second.empty())
                _active_by_code.erase(ait);
        }
        _pending_cancel_slots.erase(index);
        _zombie_slots.erase(index);
    }

    if (isMM) {
        if (isBid) {
            auto it2 = _mm_buy_by_code.find(code);
            if (it2 != _mm_buy_by_code.end()) {
                auto& ids = it2->second;
                ids.erase(std::remove(ids.begin(), ids.end(), orderId), ids.end());
                if (ids.empty()) {
                    _mm_buy_by_code.erase(it2);
                    // 清除幽灵最优价 — 旧代码 erase 后又用 operator[] 重插空 vector,
                    // 导致下面的重算分支不可达, 陈旧 best price 永久残留.
                    _best_buy_price.erase(code);
                } else {
                    double best = 0;
                    for (uint32_t id : ids) {
                        const UnifiedOrderInfo* o = getOrderByOrderId(id);
                        if (o && o->isActive() && o->price > best)
                            best = o->price;
                    }
                    _best_buy_price[code] = best;
                }
            }
        } else {
            auto it2 = _mm_sell_by_code.find(code);
            if (it2 != _mm_sell_by_code.end()) {
                auto& ids = it2->second;
                ids.erase(std::remove(ids.begin(), ids.end(), orderId), ids.end());
                if (ids.empty()) {
                    _mm_sell_by_code.erase(it2);
                    _best_sell_price.erase(code);
                } else {
                    double best = std::numeric_limits<double>::max();
                    for (uint32_t id : ids) {
                        const UnifiedOrderInfo* o = getOrderByOrderId(id);
                        if (o && o->isActive() && o->price < best)
                            best = o->price;
                    }
                    _best_sell_price[code] = (best == std::numeric_limits<double>::max()) ? 0 : best;
                }
            }
        }
    }

    // Clear order and free slot
    _orders[index] = UnifiedOrderInfo();
    _free_slots.push_back(index);
    _order_index.erase(it);
    _order_count--;
    _generation.fetch_add(1, std::memory_order_relaxed);
}

//==============================================================================
// Update Best Prices
//==============================================================================

void UnifiedOrderTracker::updateBestPrices(const std::string& code, double price, bool is_buy)
{
    RecursiveSpinGuard _g(_lock);
    if (is_buy) {
        auto it = _best_buy_price.find(code);
        if (it == _best_buy_price.end() || price > it->second)
            _best_buy_price[code] = price;
    } else {
        auto it = _best_sell_price.find(code);
        if (it == _best_sell_price.end() || price < it->second || it->second == 0)
            _best_sell_price[code] = price;
    }
}

//==============================================================================
// Per-Contract Query
//==============================================================================

std::vector<uint32_t> UnifiedOrderTracker::getOrderIdsForContract(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<uint32_t> result;
    auto it = _orders_by_code.find(code);
    if (it != _orders_by_code.end()) {
        for (uint32_t id : it->second) {
            const UnifiedOrderInfo* order = getOrderByOrderId(id);
            if (order && order->isActive())
                result.push_back(id);
        }
    }
    return result;
}

std::vector<uint32_t> UnifiedOrderTracker::getMMBuyOrderIds(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<uint32_t> result;
    auto it = _mm_buy_by_code.find(code);
    if (it != _mm_buy_by_code.end()) {
        for (uint32_t id : it->second) {
            const UnifiedOrderInfo* order = getOrderByOrderId(id);
            if (order && order->isActive())
                result.push_back(id);
        }
    }
    return result;
}

std::vector<uint32_t> UnifiedOrderTracker::getMMSellOrderIds(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<uint32_t> result;
    auto it = _mm_sell_by_code.find(code);
    if (it != _mm_sell_by_code.end()) {
        for (uint32_t id : it->second) {
            const UnifiedOrderInfo* order = getOrderByOrderId(id);
            if (order && order->isActive())
                result.push_back(id);
        }
    }
    return result;
}

double UnifiedOrderTracker::getBestMMBuy(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _best_buy_price.find(code);
    if (it != _best_buy_price.end())
        return it->second;
    return 0;
}

double UnifiedOrderTracker::getBestMMSell(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _best_sell_price.find(code);
    if (it != _best_sell_price.end())
        return it->second;
    return 0;
}

bool UnifiedOrderTracker::hasMMOrders(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    auto buyIt = _mm_buy_by_code.find(code);
    if (buyIt != _mm_buy_by_code.end() && !buyIt->second.empty())
        return true;

    auto sellIt = _mm_sell_by_code.find(code);
    if (sellIt != _mm_sell_by_code.end() && !sellIt->second.empty())
        return true;

    return false;
}

double UnifiedOrderTracker::getPendingBuyQty(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    double total_qty = 0;
    auto it = _mm_buy_by_code.find(code);
    if (it != _mm_buy_by_code.end()) {
        for (uint32_t order_id : it->second) {
            auto idx_it = _order_index.find(order_id);
            if (idx_it != _order_index.end()) {
                const UnifiedOrderInfo& order = _orders[idx_it->second];
                if (order.isActive() && !order.isPendingCancel()) {
                    total_qty += order.qty;
                }
            }
        }
    }
    return total_qty;
}


// T4: 全源口径 (MM+arb 全量); F9: 增量维护 O(1) 查询
double UnifiedOrderTracker::getPendingBuyQtyAllSources(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _pending_buy_all.find(code);
    return it != _pending_buy_all.end() ? it->second : 0.0;
}

double UnifiedOrderTracker::getPendingSellQtyAllSources(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    auto it = _pending_sell_all.find(code);
    return it != _pending_sell_all.end() ? it->second : 0.0;
}

//==============================================================================
// §20.8-B3: 长闩锁升级诊断 — 指定合约挂起的 zombie 单号清单
//==============================================================================

std::vector<std::string> UnifiedOrderTracker::getZombieOrderIds(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<std::string> ids;
    for (uint32_t i : _zombie_slots) {
        const UnifiedOrderInfo& order = _orders[i];
        if (order.isActive() && order.isZombie() && order.code == code)
            ids.push_back(std::to_string(order.order_id));
    }
    return ids;
}

std::vector<uint32_t> UnifiedOrderTracker::getZombieLocalIds(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<uint32_t> ids;
    for (uint32_t i : _zombie_slots) {
        const UnifiedOrderInfo& order = _orders[i];
        if (order.isActive() && order.isZombie() && order.isMMOrder() && order.code == code)
            ids.push_back(order.order_id);
    }
    return ids;
}

//==============================================================================
// Auto-Cancel Check
//==============================================================================

const std::vector<CancelAction>& UnifiedOrderTracker::checkAutoCancel(const std::string& code,
                                                                      uint64_t currentTime,
                                                                      double currentMid,
                                                                      double tickSize,
                                                                      bool stateChanged)
{
    RecursiveSpinGuard _g(_lock);
    // 复用成员缓冲 (主线程单线程调用), 消除每 tick 3 次 vector 堆分配
    _actions_buf.clear();

    // B+: 卡死的 pending_cancel 单 — 超时**重发撤单**而非遗忘 (旧实现 force untrack
    //   是 2026-08-19 僵尸单事故根源: 撤单被 CTP 前置流控静默吞掉后策略遗忘活单,
    //   其在交易所存续/幽灵成交污染簿记)。
    // D1-08: 自动撤单重试 / zombie 升级只作用于 MM 单; arb/router 非 MM 单由 OrderRouter
    //   escalateStaleCancels 等各自属主管控, 本 tracker 仅保留其状态统计/STP 可见性, 不抢撤。
    if (_cfg.pending_cancel_timeout_ms > 0) {
        _zombie_codes_buf.clear();
        // §20.7-S2: scan1 由全量扫描改活跃索引驱动 (槽位升序, 相对顺序不变);
        // setZombie 迁移先收集、循环后批量移动, 避免迭代中改集合。
        _stale_slots_buf.clear();
        for (uint32_t i : _pending_cancel_slots) {
            UnifiedOrderInfo& order = _orders[i];
            if (!order.isActive() || !order.isPendingCancel() || order.isZombie() || !order.isMMOrder())
                continue; // 非 MM 单或非 pending 状态跳过 (D1-08 / 不变量防御)
            if (order.cancel_time == 0) {
                order.cancel_time = currentTime; // 懒赋值兜底 (mark 时未带时刻的路径)
                if (order.cancel_steady_ns == 0)
                    order.cancel_steady_ns = futu::steadyNowNs();
            } else {
                // §20.8-B2(2026-11-02) 指数退避 (B4-10 仅修正注释口径, 保持原安全时序不变):
                //   第 1..K 次重发间隔 base<<0, base<<1, ... (默认 1s/2s/4s, 于 t=+1s/+3s/+7s 发出);
                //   第 K 次重发发出后仍须给予 base<<K (默认 8s) 的 ack 确认宽限, 宽限耗尽仍无 ack 才升 zombie。
                //   自首次标记 pending_cancel 起总升级预算 = sum_{j=0}^{K} base*2^j
                //   = base*(2^(K+1)-1) (默认 K=3 为 15s, 旧注释误写为 7s 漏算了末次 8s ack 宽限)。
                //   绝不压缩末次 ack 宽限(零宽限会让第 3 次重发失去意义并增加误升 zombie 停合约风险)。
                const uint32_t shift = order.cancel_retry_count >= 3 ? 3 : order.cancel_retry_count;
                uint64_t interval = static_cast<uint64_t>(_cfg.pending_cancel_timeout_ms);
                if (shift >= 32)
                    interval = std::numeric_limits<uint64_t>::max() / 4; // 防左移溢出 UB
                else
                    interval <<= shift;
                const uint64_t elapsed = (currentTime >= order.cancel_time) ? (currentTime - order.cancel_time) : 0;
                if (elapsed >= interval) {
                    if (order.cancel_retry_count < _cfg.cancel_max_retries) {
                        order.cancel_retry_count++;
                        order.cancel_time = currentTime; // 重试刷新业务计时 (不覆盖首次 cancel_steady_ns)
                        WTSLogger::warn("UnifiedOrderTracker: cancel ack timeout ({}ms), retry #{} order {}",
                                        interval,
                                        order.cancel_retry_count,
                                        order.order_id);
                        CancelAction retry_action;
                        retry_action.order_id = order.order_id;
                        retry_action.reason = CancelReason::TIMEOUT;
                        _actions_buf.push_back(retry_action);
                    } else {
                        order.setZombie();
                        WTSLogger::error(
                            "UnifiedOrderTracker: order {} cancel retry x{} all failed -> ZOMBIE (kept tracked, escalate)",
                            order.order_id,
                            order.cancel_retry_count);
                        if (!_zombie_escalated[order.code]) {
                            _zombie_escalated[order.code] = true;
                            _zombie_codes_buf.push_back(order.code);
                        }
                        _stale_slots_buf.push_back(i); // 待迁移到 _zombie_slots
                    }
                }
            }
        }
        for (uint32_t i : _stale_slots_buf) {
            _pending_cancel_slots.erase(i);
            _zombie_slots.insert(i);
        }

        // B+ 修复(P2-3): 维护存活 MM zombie 合约集合; zombie 已清零 (被兜底 cancelAll
        // 杀掉且回报清账) 的合约重置升级去重 -- 同合约再度出现 MM zombie 时可重新升级。
        // D1-08: 只统计 MM zombie 合约, 供 retainZombieHalts 释放 MM 停合约闩锁, 不被非 MM zombie 误留。
        _zombie_alive_buf.clear();
        for (uint32_t i : _zombie_slots) {
            const UnifiedOrderInfo& order = _orders[i];
            if (order.isActive() && order.isZombie() && order.isMMOrder() &&
                std::find(_zombie_alive_buf.begin(), _zombie_alive_buf.end(), order.code) ==
                    _zombie_alive_buf.end())
                _zombie_alive_buf.push_back(order.code);
        }
        for (auto it = _zombie_escalated.begin(); it != _zombie_escalated.end();) {
            if (std::find(_zombie_alive_buf.begin(), _zombie_alive_buf.end(), it->first) ==
                _zombie_alive_buf.end())
                it = _zombie_escalated.erase(it);
            else
                ++it;
        }
    }

    // CORE-05: STALE 检查直接遍历本合约 _active_by_code 索引 (std::set 槽位升序 = 原全扫相对顺序)。
    // 旧实现把活跃下标缓冲的 clear() 误写在行尾 // 注释里, 缓冲跨调用/跨合约永久累积:
    //   既 O(t²) 越扫越慢, 又把 A 合约订单拿到 B 合约 currentMid 下判 STALE (跨合约污染)。
    // 现彻底删除该中转成员, 零跨调用状态累积; code 为空回退遍历 _orders 也不累积。
    auto checkStaleSlot = [&](uint32_t idx) {
        if (idx >= _orders.size())
            return;
        UnifiedOrderInfo& order = _orders[idx];
        if (!order.isActive() || order.isPendingCancel() || !order.isMMOrder())
            return; // D1-08: 自动超时/STALE 撤单仅 MM 单
        if (!code.empty() && order.code != code)
            return; // 防御: 索引与合约严格匹配, 绝不跨合约错用 mid

        order.last_check = currentTime;
        uint64_t age = currentTime >= order.place_time ? currentTime - order.place_time : 0;
        if (age > _cfg.max_age_ms) {
            // 价格有效性检查：如果价格仍在合理范围内，延迟撤单 (公式与阈值原样保持)
            double price_deviation = tickSize > 0.0
                                         ? std::abs(order.price - currentMid) / tickSize
                                         : std::numeric_limits<double>::infinity();

            if (price_deviation <= _cfg.stale_extension_ticks) {
                // 价格仍在有效范围内，延长订单寿命（给 50% 额外时间）
                uint64_t extended_age = _cfg.max_age_ms + (_cfg.max_age_ms / 2);
                if (age <= extended_age) {
                    // 在扩展时间内，不撤单
                    return;
                }
            }

            CancelAction action;
            action.order_id = order.order_id;
            action.reason = CancelReason::STALE;
            _actions_buf.push_back(action);
            // B+: pendingCancel 仍计入全源 pending, 不再扣减; 撤单时刻=动作发出时刻
            order.setPendingCancel(CancelReason::STALE, currentTime);
            _pending_cancel_slots.insert(idx); // §20.7-S2
        }
    };

    if (!code.empty()) {
        const auto codeIt = _active_by_code.find(code);
        if (codeIt != _active_by_code.end()) {
            for (uint32_t i : codeIt->second)
                checkStaleSlot(i);
        }
    } else {
        for (size_t i = 0; i < _orders.size(); ++i)
            checkStaleSlot(static_cast<uint32_t>(i));
    }

    return _actions_buf;
}

//==============================================================================
// Self-Trade Prevention
//==============================================================================

SelfTradeCheckResult UnifiedOrderTracker::checkArbitrageOrder(const ArbitrageOrderRequest& request) const
{
    RecursiveSpinGuard _g(_lock);
    return checkSelfTrade(request.code, request.is_buy, request.price, request.is_market_order);
}

SelfTradeCheckResult
UnifiedOrderTracker::checkSelfTrade(const std::string& code, bool is_buy, double price, bool is_market_order) const
{
    RecursiveSpinGuard _g(_lock);
    SelfTradeCheckResult result;

    if (!_cfg.stp_enabled)
        return result;

    // Arbitrage buy would conflict with MM sell orders at or below arbitrage price
    // Arbitrage sell would conflict with MM buy orders at or above arbitrage price

    const auto& mmOrders = is_buy ? _mm_sell_by_code : _mm_buy_by_code;
    auto it = mmOrders.find(code);
    if (it == mmOrders.end() || it->second.empty())
        return result;

    for (uint32_t orderId : it->second) {
        const UnifiedOrderInfo* order = getOrderByOrderId(orderId);
        // 排除 PENDING_CANCEL: 做市报价刷新先撤旧单(markPendingCancel)再下新单,
        // cancel-ack 窗口内旧单仍 isActive 但即将离场, 不应参与自成交判定,
        // 否则高频刷新时 ARB 信号被旧报价误拒 (与 getPendingBuyQty 过滤口径一致).
        if (!order || !order->isActive() || order->isPendingCancel())
            continue;

        bool conflict = false;
        if (is_market_order) {
            // Market orders always conflict
            conflict = true;
        } else if (is_buy) {
            // Buying: conflicts with MM sell orders at or below our price
            conflict = (order->price <= price);
        } else {
            // Selling: conflicts with MM buy orders at or above our price
            conflict = (order->price >= price);
        }

        if (conflict) {
            result.has_risk = true;
            result.risk_code = code;
            result.conflict_price = order->price;
            result.conflict_qty += order->qty;
            result.conflicting_order_ids.push_back(orderId);
        }
    }

    if (result.has_risk) {
        // Recommend canceling MM orders first
        result.recommended_action = SelfTradeCheckResult::Action::CANCEL_MM_FIRST;
    }

    return result;
}

std::vector<uint32_t>
UnifiedOrderTracker::getConflictingMMOrders(const std::string& code, bool arb_is_buy, double arb_price) const
{
    RecursiveSpinGuard _g(_lock);
    std::vector<uint32_t> result;

    const auto& mmOrders = arb_is_buy ? _mm_sell_by_code : _mm_buy_by_code;
    auto it = mmOrders.find(code);
    if (it == mmOrders.end())
        return result;

    for (uint32_t orderId : it->second) {
        const UnifiedOrderInfo* order = getOrderByOrderId(orderId);
        // 排除 PENDING_CANCEL: 已在撤单途中, 无需再判冲突/再撤
        if (!order || !order->isActive() || order->isPendingCancel())
            continue;

        bool conflict = false;
        if (arb_is_buy)
            conflict = (order->price <= arb_price);
        else
            conflict = (order->price >= arb_price);

        if (conflict)
            result.push_back(orderId);
    }

    return result;
}

//==============================================================================
// Cancel Rate Check
//==============================================================================

bool UnifiedOrderTracker::shouldCancelDueToRate(uint64_t currentTime)
{
    RecursiveSpinGuard _g(_lock);
    if (_cfg.max_cancel_rate > 0) {
        auto it = _cancel_timestamps.begin();
        while (it != _cancel_timestamps.end()) {
            if (currentTime >= *it ? (currentTime - *it > 1000) : true)
                it = _cancel_timestamps.erase(it);
            else
                ++it;
        }
        _stats.cancel_rate = static_cast<double>(_cancel_timestamps.size());
        return _stats.cancel_rate > _cfg.max_cancel_rate;
    }
    return false;
}

//==============================================================================
// B+: Clear Zombies (通道恢复锚点)
//==============================================================================

std::vector<uint32_t> UnifiedOrderTracker::clearZombies()
{
    RecursiveSpinGuard _g(_lock);
    _stale_buf.clear();
    for (size_t i = 0; i < _orders.size(); ++i) {
        const UnifiedOrderInfo& order = _orders[i];
        if (order.isActive() && order.isZombie())
            _stale_buf.push_back(order.order_id);
    }
    for (uint32_t oid : _stale_buf) {
        WTSLogger::warn("UnifiedOrderTracker: clearZombies untrack order {} (hand off to position reconciliation)", oid);
        untrackOrder(oid, 0);
    }
    if (!_zombie_escalated.empty())
        _zombie_escalated.clear();
    _zombie_alive_buf.clear();

    // B+ 修复(P1-2): 返回被遗忘的 zombie id, 调用方需引擎侧补发全撤 + 清孤儿槽
    return std::vector<uint32_t>(_stale_buf.begin(), _stale_buf.end());
}

} // namespace futu
