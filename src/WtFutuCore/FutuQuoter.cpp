/*!
 * \file FutuQuoter.cpp
 * \brief Multi-level bilateral quoting engine implementation
 */
#include "FutuQuoter.h"
#include "OrderApiGuard.h"
#include "OrderIdUtils.h"
#include "FutuTime.h"
#include "UnifiedOrderTracker.h"
#include "BilateralQuoteStats.h"
#include "HotLogGate.h" // F-core P0-B: 热路径日志闸门
#include "../Includes/IUftStraCtx.h"
#include "../WTSTools/WTSLogger.h"
#include <cstring>
#include <mutex>
#include <utility>   // for std::pair and structured bindings
#include <algorithm> // for std::remove

namespace futu
{

namespace
{
/// 整数手数量归一: 非正/非有限 -> 0 (保留策略 qty<=0 不挂该层语义); 已决定挂出的正手数 round 且下限 1
inline double integerQuoteQty(double qty)
{
    if (!std::isfinite(qty) || qty <= 0.0)
        return 0.0;
    return std::max(1.0, std::round(qty));
}
} // namespace

// V8-R6/P3: 构造函数内自我加锁无意义(对象尚未发布, 无并发可能), 已删除
FutuQuoter::FutuQuoter() : _tracker(nullptr) {}

void FutuQuoter::init(const QuoterConfig& cfg)
{
    RecursiveSpinGuard _g(_lock);
    _cfg = cfg;
    _bid_levels.resize(cfg.num_levels);
    _ask_levels.resize(cfg.num_levels);
    _level_qtys.resize(cfg.num_levels);

    for (uint32_t i = 0; i < cfg.num_levels; i++) {
        _bid_levels[i].is_bid = true;
        _bid_levels[i].level_index = static_cast<uint8_t>(i);
        _ask_levels[i].is_bid = false;
        _ask_levels[i].level_index = static_cast<uint8_t>(i);

        double qty = cfg.base_qty * std::pow(cfg.level_qty_multiplier, i);
        _level_qtys[i] = integerQuoteQty(qty);
    }
}

uint64_t FutuQuoter::effectiveNowLocked() const
{
    // 报告遗留一-4: 回测统一回放时钟模式下不叠加真实 steady 推进差、不回退真实墙钟, 与 req.now 严格同域可复现
    if (_replay_clock_mode) {
        if (_last_quote_now_ms > 0)
            return _last_quote_now_ms;
        return _replay_clock_fn ? _replay_clock_fn() : 0;
    }
    // 与 processAutoCancel / refreshQuotes req.now 同域: 最近业务 now 加单调时钟推进量
    if (_last_quote_now_ms > 0) {
        const uint64_t steadyNow = futu::steadyNowMs();
        const uint64_t elapsed = (steadyNow >= _last_quote_steady_ms) ? (steadyNow - _last_quote_steady_ms) : 0;
        return _last_quote_now_ms + elapsed;
    }
    return futu::wallNowMs();
}

void FutuQuoter::setReplayClockMode(bool enable, std::function<uint64_t()> replay_now_fn)
{
    RecursiveSpinGuard _g(_lock);
    _replay_clock_mode = enable;
    _replay_clock_fn = std::move(replay_now_fn);
}

FutuQuoter::QuoteResult FutuQuoter::computeObligationPricesUnlocked(uint32_t level,
                                                                    double mid,
                                                                    double l0_bid_price,
                                                                    double l0_ask_price,
                                                                    bool allow_bid,
                                                                    bool allow_ask,
                                                                    double upper_limit,
                                                                    double lower_limit,
                                                                    double best_bid,
                                                                    double best_ask,
                                                                    const StrategyInputs& strategy,
                                                                    double long_decay,
                                                                    double short_decay)
{
    // 调用方 refreshQuotes 已持 _lock
    QuoteResult qr{};
    qr.is_obligation_bid = false;
    qr.is_obligation_ask = false;

    if (long_decay <= 0.0)
        long_decay = (strategy.long_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * strategy.long_delta_util) : 1.0;
    if (short_decay <= 0.0)
        short_decay = (strategy.short_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * strategy.short_delta_util) : 1.0;

    double level_offset = level * _cfg.level_step * _cfg.tick_size;
    qr.bidPrice = floor((l0_bid_price - level_offset) / _cfg.tick_size) * _cfg.tick_size;
    qr.askPrice = ceil((l0_ask_price + level_offset) / _cfg.tick_size) * _cfg.tick_size;
    // 义务层实际挂单手数 = baseQty 整数手; 若显式配 <=0 则保持 0 不挂 (不强行抬到 1)。
    qr.bidQty = integerQuoteQty(_cfg.base_qty);
    qr.askQty = integerQuoteQty(_cfg.base_qty);

    // Obligation band (exchange max spread requirement)
    // 注: 本函数仅被 obligation level 调用 (needObligation 保证 level==obligation_level),
    //     原 apply_obligation 检查恒 true, 已删除
    double ask_cap =
        ceil((mid + _cfg.obligation_max_spread_ticks * _cfg.tick_size) / _cfg.tick_size) * _cfg.tick_size;
    double bid_floor =
        floor((mid - _cfg.obligation_max_spread_ticks * _cfg.tick_size) / _cfg.tick_size) * _cfg.tick_size;

    if (strategy.force_ask_obligation) {
        qr.askPrice = std::min(qr.askPrice, ask_cap);
        qr.is_obligation_ask = true;
        if (qr.bidQty > 0)
            qr.bidPrice = std::max(qr.bidPrice, bid_floor);
    }
    if (strategy.force_bid_obligation) {
        qr.bidPrice = std::max(qr.bidPrice, bid_floor);
        qr.is_obligation_bid = true;
        if (qr.askQty > 0)
            qr.askPrice = std::min(qr.askPrice, ask_cap);
    }

    // Pending drain overrides obligation (flow control)
    if (!allow_bid) {
        qr.bidQty = 0;
        qr.is_obligation_bid = false;
    }
    if (!allow_ask) {
        qr.askQty = 0;
        qr.is_obligation_ask = false;
    }

    // CORE-13.3: 所有 qty 决策完成后统一整数手化 (正手数 round>=1, <=0 保持 0 不挂)
    qr.bidQty = integerQuoteQty(qr.bidQty);
    qr.askQty = integerQuoteQty(qr.askQty);

    applyPriceProtection(qr, mid, upper_limit, lower_limit, best_bid, best_ask);
    return qr;
}

FutuQuoter::QuoteResult FutuQuoter::computeFlexiblePricesUnlocked(uint32_t level,
                                                                  double mid,
                                                                  double l0_bid_price,
                                                                  double l0_ask_price,
                                                                  bool allow_bid,
                                                                  bool allow_ask,
                                                                  double upper_limit,
                                                                  double lower_limit,
                                                                  double best_bid,
                                                                  double best_ask,
                                                                  const StrategyInputs& strategy,
                                                                  double long_decay,
                                                                  double short_decay)
{
    QuoteResult qr{};
    qr.is_obligation_bid = false;
    qr.is_obligation_ask = false;

    if (long_decay <= 0.0)
        long_decay = (strategy.long_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * strategy.long_delta_util) : 1.0;
    if (short_decay <= 0.0)
        short_decay = (strategy.short_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * strategy.short_delta_util) : 1.0;

    double level_offset = level * _cfg.level_step * _cfg.tick_size;
    qr.bidPrice = floor((l0_bid_price - level_offset) / _cfg.tick_size) * _cfg.tick_size;
    qr.askPrice = ceil((l0_ask_price + level_offset) / _cfg.tick_size) * _cfg.tick_size;
    qr.bidQty = computeQty(level);
    qr.askQty = computeQty(level);

    // Flexible: withdraw during obligation period (only obligation layer quotes)
    if (strategy.force_ask_obligation || strategy.force_bid_obligation) {
        qr.bidQty = 0;
        qr.askQty = 0;
    } else if (level < _cfg.obligation_level) {
        qr.bidQty = std::min(qr.bidQty, _cfg.scout_qty);
        qr.askQty = std::min(qr.askQty, _cfg.scout_qty);
    }

    // Qty decay based on delta utilization
    if (strategy.long_delta_util > 0.0) {
        qr.bidQty = std::max(0.0, std::round(qr.bidQty * long_decay));
    }
    if (strategy.short_delta_util > 0.0) {
        qr.askQty = std::max(0.0, std::round(qr.askQty * short_decay));
    }

    // block_add: 策略库存管理 (非风控), flexible 加仓侧 qty=0
    if (strategy.block_add_long) {
        qr.bidQty = 0;
    }
    if (strategy.block_add_short) {
        qr.askQty = 0;
    }

    // Soft block (allow=false): flexible 直接 qty=0
    if (!allow_bid && !strategy.block_add_long) {
        qr.bidQty = 0;
    }
    if (!allow_ask && !strategy.block_add_short) {
        qr.askQty = 0;
    }

    // CORE-13.3: scout_qty / decay 后的小数手数统一整数化 (正手数 round>=1, 0 语义保留)
    qr.bidQty = integerQuoteQty(qr.bidQty);
    qr.askQty = integerQuoteQty(qr.askQty);

    applyPriceProtection(qr, mid, upper_limit, lower_limit, best_bid, best_ask);
    return qr;
}

void FutuQuoter::applyPriceProtection(QuoteResult& qr, double mid,
                                      double upper_limit, double lower_limit,
                                      double best_bid, double best_ask) const
{
    // Hard constraint: prevent crossing market (applies to all levels including obligation)
    if (qr.bidQty > 0 && best_ask > 0)
        qr.bidPrice = std::min(qr.bidPrice, best_ask - _cfg.tick_size);
    if (qr.askQty > 0 && best_bid > 0)
        qr.askPrice = std::max(qr.askPrice, best_bid + _cfg.tick_size);

    // Soft constraint: price protection (non-obligation only)
    if (_cfg.price_protection) {
        if (qr.bidQty > 0 && !qr.is_obligation_bid && best_bid > 0)
            qr.bidPrice = std::min(qr.bidPrice, best_bid + _cfg.protect_ticks * _cfg.tick_size);
        if (qr.askQty > 0 && !qr.is_obligation_ask && best_ask > 0)
            qr.askPrice = std::max(qr.askPrice, best_ask - _cfg.protect_ticks * _cfg.tick_size);
    }

    // Price boundary validation (limit up/down)
    if (qr.bidQty > 0) {
        if (qr.is_obligation_bid) {
            if (std::isnan(qr.bidPrice) || std::isinf(qr.bidPrice) || qr.bidPrice <= 0)
                qr.bidQty = 0;
            else {
                if (upper_limit > 0 && qr.bidPrice > upper_limit)
                    qr.bidPrice = upper_limit;
                if (lower_limit > 0 && qr.bidPrice < lower_limit)
                    qr.bidPrice = lower_limit;
            }
        } else if (!validatePrice(qr.bidPrice, mid, upper_limit, lower_limit)) {
            qr.bidQty = 0;
        }
    }
    if (qr.askQty > 0) {
        if (qr.is_obligation_ask) {
            if (std::isnan(qr.askPrice) || std::isinf(qr.askPrice) || qr.askPrice <= 0)
                qr.askQty = 0;
            else {
                if (upper_limit > 0 && qr.askPrice > upper_limit)
                    qr.askPrice = upper_limit;
                if (lower_limit > 0 && qr.askPrice < lower_limit)
                    qr.askPrice = lower_limit;
            }
        } else if (!validatePrice(qr.askPrice, mid, upper_limit, lower_limit)) {
            qr.askQty = 0;
        }
    }
}

bool FutuQuoter::registerPlacedOrderUnlocked(uint32_t localid,
                                            QuoteLevel& level,
                                            uint32_t levelIndex,
                                            bool isBid,
                                            double price,
                                            double qty,
                                            double mid,
                                            uint64_t now)
{
    // CORE-08: 无效 localid (0 / UINT32_MAX) 绝不进槽位/映射/tracker, 槽位保持可重挂
    if (!isValidLocalId(localid))
        return false;
    if (std::find(level.order_ids.begin(), level.order_ids.end(), localid) != level.order_ids.end())
        return false;
    if (_order_id_to_level.find(localid) != _order_id_to_level.end())
        return false;
    if (_tracker) {
        UnifiedOrderInfo existing;
        if (_tracker->getOrderInfoCopy(localid, existing))
            return false; // 已被其它槽位/合约跟踪的 localid 不重复开槽
    }

    level.order_ids.push_back(localid);
    level.price = price;
    _order_id_to_level[localid] = {static_cast<uint8_t>(levelIndex), isBid};

    // 整数手一致性: qty 已在 compute*Prices 归一为整数手, stra_* 与 trackMMOrder 收到同一个值
    const uint64_t effPlaceTime = now > 0 ? now : effectiveNowLocked();
    if (_tracker) {
        _tracker->trackMMOrder(localid,
                               levelIndex,
                               _cfg.code,
                               price,
                               qty,
                               mid,
                               effPlaceTime,
                               isBid);
        recomputeLevelQtyUnlocked(level);
    } else {
        level.qty = qty;
    }
    if (_perf)
        _perf->recordOrderPlaced();
    return true;
}

uint32_t FutuQuoter::handleBilateralQuoteUnlocked(uint32_t level, const QuoteResult& qr, double mid, uint64_t now)
{
    QuoteLevel& bid_level = _bid_levels[level];
    QuoteLevel& ask_level = _ask_levels[level];

    // 做市双边接口: 必须双边报单，顶单自动撤旧
    // B+ 修复(P2-4): sticky 判定用 slot 内最新 live 单 (从尾向头找首个非 pendingCancel)
    auto sideNeedUpdate = [&](QuoteLevel& lv, double newPrice, bool is_bid) -> bool {
        if (!_tracker) {
            if (lv.order_ids.empty())
                return true;
            return checkStickyUpdate(newPrice, lv.price, is_bid);
        }
        for (auto it = lv.order_ids.rbegin(); it != lv.order_ids.rend(); ++it) {
            UnifiedOrderInfo oi;
            if (_tracker->getOrderInfoCopy(*it, oi) && oi.isActive() && !oi.isPendingCancel())
                return checkStickyUpdate(newPrice, oi.price, is_bid);
        }
        return true;
    };

    bool bid_need_update = sideNeedUpdate(bid_level, qr.bidPrice, true);
    bool ask_need_update = sideNeedUpdate(ask_level, qr.askPrice, false);

    if (!bid_need_update && !ask_need_update)
        return 0;

    // 标记旧单 pending_cancel（stra_quote 顶单会自动撤旧）; 传入同域有效 now 保证 cancel_time 不丢
    const uint64_t effNow = now > 0 ? now : effectiveNowLocked();
    for (uint32_t id : bid_level.order_ids) {
        if (_tracker)
            _tracker->markPendingCancel(id, CancelReason::MANUAL, effNow);
    }
    for (uint32_t id : ask_level.order_ids) {
        if (_tracker)
            _tracker->markPendingCancel(id, CancelReason::MANUAL, effNow);
    }

    auto [bidId, askId] = orderApiCall([&] {
        return _ctx->stra_quote(_cfg.code.c_str(),
                                qr.bidPrice,
                                qr.bidQty,
                                qr.askPrice,
                                qr.askQty,
                                (_allow_bid && _allow_ask) ? "MM_BILATERAL" : "MM_OBLIGATION");
    });
    // 单侧成功也要登记跟踪 — 否则成功侧订单成为孤儿单(在场但无人管理/撤单)
    uint32_t placed = 0;
    if (registerPlacedOrderUnlocked(bidId, bid_level, level, true, qr.bidPrice, qr.bidQty, mid, now))
        ++placed;
    if (registerPlacedOrderUnlocked(askId, ask_level, level, false, qr.askPrice, qr.askQty, mid, now))
        ++placed;

    if (placed == 1) {
        WTSLogger::warn("FutuQuoter[{}]: stra_quote partial failure (bidId={}, askId={}), tracking orphan side",
                        _cfg.code,
                        bidId,
                        askId);
    }
    if (_perf && placed > 0)
        _perf->recordQuotePlaced(); // 一次双边/单侧重挂 = 一次报价更新
    return placed;
}

uint32_t FutuQuoter::handleObligationQuoteUnlocked(uint32_t level, const QuoteResult& qr, double mid, uint64_t now)
{
    QuoteLevel& bid_level = _bid_levels[level];
    QuoteLevel& ask_level = _ask_levels[level];

    auto sideDepthEnough = [&](bool is_bid) -> bool {
        const auto& levels = is_bid ? _bid_levels : _ask_levels;
        double total = 0;
        for (const auto& lv : levels) {
            if (lv.hasOrders() && lv.qty > 0)
                total += lv.qty;
        }
        return total >= _cfg.obligation_min_qty - 1e-9;
    };
    auto sideNeed = [&](QuoteLevel& lv, double newPrice, bool is_bid) -> bool {
        if (!lv.hasOrders())
            return true;
        if (!sideDepthEnough(is_bid))
            return true;
        double cur = lv.price;
        if (_tracker && !lv.order_ids.empty()) {
            UnifiedOrderInfo lv_oi;
            if (bool lv_found = _tracker->getOrderInfoCopy(lv.order_ids[0], lv_oi);
                lv_found && !lv_oi.isPendingCancel())
                cur = lv_oi.price;
            else
                return true; // 死单/pending-cancel -> 重挂
        }
        return checkStickyUpdate(newPrice, cur, is_bid);
    };

    bool bid_need = sideNeed(bid_level, qr.bidPrice, true);
    bool ask_need = sideNeed(ask_level, qr.askPrice, false);
    bool bid_cancel_only = (qr.bidQty == 0) && bid_level.hasOrders();
    bool ask_cancel_only = (qr.askQty == 0) && ask_level.hasOrders();
    if (!bid_need && !ask_need && !bid_cancel_only && !ask_cancel_only) {
        if (futu::HotLogGate::hit()) {
            WTSLogger::debug("[STICKY] {} skip requote (bid={} ask={} within threshold, depth ok)",
                             _cfg.code,
                             bid_level.price,
                             ask_level.price);
        }
        return 0;
    }

    uint32_t orders = 0;

    // qty=0 侧: 仅撤存量单 (allow 阻断), 不挂新单
    if (bid_cancel_only) {
        cancelLevelOrdersUnlocked(_ctx, bid_level, CancelReason::INVENTORY_LIMIT, now);
    }
    if (ask_cancel_only) {
        cancelLevelOrdersUnlocked(_ctx, ask_level, CancelReason::INVENTORY_LIMIT, now);
    }

    // B+: 撤单确认前 slot 保留 id, 仅当 slot 已空才挂新单; 无效 localid 不入槽下拍自然重试
    if (bid_need && qr.bidQty > 0) {
        cancelLevelOrdersUnlocked(_ctx, bid_level, CancelReason::MANUAL, now);
        if (bid_level.order_ids.empty()) {
            auto bidIds = orderApiCall([&] { return _ctx->stra_buy(_cfg.code.c_str(), qr.bidPrice, qr.bidQty); });
            for (uint32_t bidId : bidIds) {
                if (registerPlacedOrderUnlocked(bidId, bid_level, level, true, qr.bidPrice, qr.bidQty, mid, now))
                    orders++;
            }
            if (!bid_level.order_ids.empty() && _perf) {
                _perf->recordQuotePlaced();
            }
        }
    }

    if (ask_need && qr.askQty > 0) {
        cancelLevelOrdersUnlocked(_ctx, ask_level, CancelReason::MANUAL, now);
        if (ask_level.order_ids.empty()) {
            auto askIds = orderApiCall([&] { return _ctx->stra_sell(_cfg.code.c_str(), qr.askPrice, qr.askQty); });
            for (uint32_t askId : askIds) {
                if (registerPlacedOrderUnlocked(askId, ask_level, level, false, qr.askPrice, qr.askQty, mid, now))
                    orders++;
            }
            if (!ask_level.order_ids.empty() && _perf) {
                _perf->recordQuotePlaced();
            }
        }
    }

    return orders;
}

uint32_t FutuQuoter::handleFlexibleQuoteUnlocked(uint32_t level, const QuoteResult& qr, double mid, uint64_t now)
{
    QuoteLevel& bid_level = _bid_levels[level];
    QuoteLevel& ask_level = _ask_levels[level];
    uint32_t orders = 0;

    // Bid
    if (qr.bidQty == 0) {
        cancelLevelOrdersUnlocked(_ctx, bid_level, CancelReason::INVENTORY_LIMIT, now);
    } else {
        bool need_update = !bid_level.hasOrders();
        if (!need_update) {
            if (_tracker && !bid_level.order_ids.empty()) {
                UnifiedOrderInfo oi;
                if (_tracker->getOrderInfoCopy(bid_level.order_ids[0], oi) && !oi.isPendingCancel())
                    need_update = checkStickyUpdate(qr.bidPrice, oi.price, true);
                else
                    need_update = true;
            }
        }
        if (need_update) {
            cancelLevelOrdersUnlocked(_ctx, bid_level, CancelReason::PRICE_DEVIATION, now);
            if (bid_level.order_ids.empty()) {
                auto ids = orderApiCall([&] { return _ctx->stra_buy(_cfg.code.c_str(), qr.bidPrice, qr.bidQty); });
                for (uint32_t bidId : ids) {
                    if (registerPlacedOrderUnlocked(bidId, bid_level, level, true, qr.bidPrice, qr.bidQty, mid, now))
                        orders++;
                }
                if (!bid_level.order_ids.empty() && _perf)
                    _perf->recordQuotePlaced();
            }
        }
    }

    // Ask
    if (qr.askQty == 0) {
        cancelLevelOrdersUnlocked(_ctx, ask_level, CancelReason::INVENTORY_LIMIT, now);
    } else {
        bool need_update = !ask_level.hasOrders();
        if (!need_update) {
            if (_tracker && !ask_level.order_ids.empty()) {
                UnifiedOrderInfo oi;
                if (_tracker->getOrderInfoCopy(ask_level.order_ids[0], oi) && !oi.isPendingCancel())
                    need_update = checkStickyUpdate(qr.askPrice, oi.price, false);
                else
                    need_update = true;
            }
        }
        if (need_update) {
            cancelLevelOrdersUnlocked(_ctx, ask_level, CancelReason::PRICE_DEVIATION, now);
            if (ask_level.order_ids.empty()) {
                auto ids = orderApiCall([&] { return _ctx->stra_sell(_cfg.code.c_str(), qr.askPrice, qr.askQty); });
                for (uint32_t askId : ids) {
                    if (registerPlacedOrderUnlocked(askId, ask_level, level, false, qr.askPrice, qr.askQty, mid, now))
                        orders++;
                }
                if (!ask_level.order_ids.empty() && _perf)
                    _perf->recordQuotePlaced();
            }
        }
    }

    return orders;
}

uint32_t FutuQuoter::refreshQuotes(wtp::IUftStraCtx* ctx, const QuoteRequest& req)
{
    RecursiveSpinGuard _g(_lock);
    double mid = req.mid;
    double l0_bid_price = req.l0_bid_price;
    double l0_ask_price = req.l0_ask_price;
    bool allow_bid = req.allow_bid;
    bool allow_ask = req.allow_ask;
    uint64_t now = req.now;
    double upper_limit = req.upper_limit;
    double lower_limit = req.lower_limit;
    double best_bid = req.best_bid;
    double best_ask = req.best_ask;
    uint32_t orders_placed = 0;
    _ctx = ctx;
    _allow_bid = allow_bid;
    _allow_ask = allow_ask;
    if (!ctx)
        return 0;

    // 记录本 tick 业务时钟基准, 供后续无参 cancelAll/cancelSide/reconcile 取同域非零 now
    if (req.now > 0) {
        _last_quote_now_ms = req.now;
        if (!_replay_clock_mode)
            _last_quote_steady_ms = futu::steadyNowMs();
    }

    // 风控闸门: 净头寸超过 maxPosition → 暂停该合约全部报单 (cancelAll + 不再挂新单)
    if (req.verdict.halt_quoting) {
        cancelAll(ctx);
        return 0;
    }

    // 风控闸门: 同侧连续成交熔断 → 撤该合约全部报价 + 本轮不挂新单
    if (req.verdict.side_pause_bid || req.verdict.side_pause_ask) {
        cancelAll(ctx);
        return 0;
    }

    if (req.uTime > 0 && _bilateral_stats.hasSessionInfo()) {
        auto snapshot = getValidQuoteSnapshotUnlocked();
        _bilateral_stats.update(snapshot, req.uTime, req.sec_in_min);
    }

    const double long_decay =
        (req.strategy.long_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * req.strategy.long_delta_util) : 1.0;
    const double short_decay =
        (req.strategy.short_delta_util > 0.0) ? std::exp(-_cfg.qty_decay_factor * req.strategy.short_delta_util) : 1.0;

    // P-6: 整轮档位发撤共享外层 orderApiMutex (recursive_mutex, 内部 orderApiCall 同线程递归进入安全),
    // 消除每档 4~6 次全局 mutex lock/unlock。锁序仍为 quoter._lock → orderApiMutex, 发撤顺序与价格完全不变。
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
    for (uint32_t i = 0; i < _cfg.num_levels; i++) {
        bool is_obligation = needObligation(i);

        QuoteResult qr;
        if (is_obligation) {
            qr = computeObligationPricesUnlocked(i, mid, l0_bid_price, l0_ask_price,
                                                 allow_bid, allow_ask,
                                                 upper_limit, lower_limit,
                                                 best_bid, best_ask,
                                                 req.strategy, long_decay, short_decay);
        } else {
            qr = computeFlexiblePricesUnlocked(i, mid, l0_bid_price, l0_ask_price,
                                               allow_bid, allow_ask,
                                               upper_limit, lower_limit,
                                               best_bid, best_ask,
                                               req.strategy, long_decay, short_decay);
        }

        if (_cfg.use_bilateral_quote && i == 0) {
            orders_placed += handleBilateralQuoteUnlocked(i, qr, mid, now);
        } else if (is_obligation) {
            orders_placed += handleObligationQuoteUnlocked(i, qr, mid, now);
        } else {
            orders_placed += handleFlexibleQuoteUnlocked(i, qr, mid, now);
        }
    }

    return orders_placed;
}

void FutuQuoter::cancelAll(wtp::IUftStraCtx* ctx)
{
    RecursiveSpinGuard _g(_lock);
    if (!ctx)
        return;

    const uint64_t now = effectiveNowLocked();
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
    for (auto& level : _bid_levels) {
        cancelLevelOrdersUnlocked(ctx, level, CancelReason::MANUAL, now);
    }

    for (auto& level : _ask_levels) {
        cancelLevelOrdersUnlocked(ctx, level, CancelReason::MANUAL, now);
    }
}

void FutuQuoter::cancelSide(wtp::IUftStraCtx* ctx, bool cancel_bid)
{
    RecursiveSpinGuard _g(_lock);
    if (!ctx)
        return;

    const uint64_t now = effectiveNowLocked();
    auto& levels = cancel_bid ? _bid_levels : _ask_levels;
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
    for (auto& level : levels) {
        cancelLevelOrdersUnlocked(ctx, level, CancelReason::INVENTORY_LIMIT, now);
    }
}

void FutuQuoter::cancelSideByDirection(wtp::IUftStraCtx* ctx, bool cancelBidOrders)
{
    cancelSide(ctx, cancelBidOrders);
}

void FutuQuoter::noteSelfCancelledLocked(uint32_t id)
{
    if (!isValidLocalId(id))
        return;
    static constexpr size_t kCap = 4096;
    if (_self_cancel_ring.empty())
        _self_cancel_ring.reserve(kCap);
    auto ins = _self_cancel_set.emplace(id, true);
    if (!ins.second)
        return; // 已在窗口内, 保持原位置 (FIFO 不重复推进)
    if (_self_cancel_ring.size() < kCap) {
        _self_cancel_ring.push_back(id);
    } else {
        const uint32_t evicted = _self_cancel_ring[_self_cancel_head];
        _self_cancel_ring[_self_cancel_head] = id;
        _self_cancel_head = (_self_cancel_head + 1) % kCap;
        _self_cancel_set.erase(evicted);
    }
}

bool FutuQuoter::isSelfCancelledId(uint32_t id) const
{
    if (!isValidLocalId(id))
        return false;
    RecursiveSpinGuard _g(_lock);
    return _self_cancel_set.find(id) != _self_cancel_set.end();
}

uint32_t FutuQuoter::cancelLevelOrders(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now)
{
    RecursiveSpinGuard _g(_lock);
    return cancelLevelOrdersUnlocked(ctx, level, reason, now);
}

uint32_t FutuQuoter::cancelLevelOrdersUnlocked(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now)
{
    // 调用方均持有 _lock。B+: 撤单发出后 id 保留在 level.order_ids 至 onOrder 终态,
    // 撤单请求同步失败时同样保留 B+ pending 状态交 tracker 超时重试链, 但不计成功撤单数。
    if (!ctx)
        return 0;
    const uint64_t effNow = now > 0 ? now : effectiveNowLocked();
    uint32_t sent = 0;
    for (uint32_t id : level.order_ids) {
        if (!isValidLocalId(id))
            continue;

        bool shouldSend = true;
        if (_tracker && !_tracker->tryMarkPendingCancel(id, reason, effNow)) {
            // tryMark 返回 false 有两种含义: 已 pendingCancel (交给 tracker 重试, 不重复发) vs
            // tracker 未收录此 id (槽位孤儿, 仍应防御性补撤一次, 后续由 reconcileSlotsWithTracker 收敛)。
            UnifiedOrderInfo oi;
            shouldSend = !_tracker->getOrderInfoCopy(id, oi);
        }
        if (shouldSend) {
            bool ok = orderApiCall([&] { return ctx->stra_cancel(id); });
            // B4-07: 撤单请求计数包含同步被拒 (ok=false) 的请求尝试 —— 失败重试风暴同样在窗口内可见。
            if (_cancel_req_hook)
                _cancel_req_hook();
            if (ok) {
                noteSelfCancelledLocked(id); // 策略主动撤: 撤成回调不补挂 (由主动撤后的 tick/重挂链负责)
                if (_perf)
                    _perf->recordCancelSent();
                sent++;
            }
        }
    }
    return sent;
}

void FutuQuoter::reconcileSlotsWithTracker(wtp::IUftStraCtx* ctx)
{
    RecursiveSpinGuard _g(_lock);
    if (!_tracker)
        return;

    // 1) 先在 tracker 查出所有槽位候选 id 的存在集合 (只读查询; 锁序 quoter._lock → tracker._lock,
    //    本过程不调用任何外部回调, stra_cancel 在 tracker 锁已释放后执行)。
    std::vector<uint32_t> candidates;
    candidates.reserve(_order_id_to_level.size() + 16);
    for (const auto& lv : _bid_levels)
        for (uint32_t id : lv.order_ids)
            candidates.push_back(id);
    for (const auto& lv : _ask_levels)
        for (uint32_t id : lv.order_ids)
            candidates.push_back(id);

    wtp::wt_hashmap<uint32_t, bool> trackedIds;
    trackedIds.reserve(candidates.size() * 2 + 1);
    for (uint32_t id : candidates) {
        if (trackedIds.find(id) != trackedIds.end())
            continue;
        UnifiedOrderInfo oi;
        if (_tracker->getOrderInfoCopy(id, oi))
            trackedIds.emplace(id, true);
    }

    // 槽位 miss 宽限期时钟: 实盘用真实 steadyNowMs; 回测回放模式用 effectiveNowLocked() 纯回放时钟 (存取与比较同域)
    const uint64_t nowSteadyMs = _replay_clock_mode ? effectiveNowLocked() : futu::steadyNowMs();
    auto processLevel = [&](QuoteLevel& level) {
        bool changed = false;
        for (auto it = level.order_ids.begin(); it != level.order_ids.end();) {
            const uint32_t id = *it;
            if (trackedIds.find(id) != trackedIds.end()) {
                // 在 tracker 出现 (含迟到注册) -> 撤销 miss 记录, 绝不误删
                _slot_miss_since.erase(id);
                ++it;
                continue;
            }

            auto missIt = _slot_miss_since.find(id);
            if (missIt == _slot_miss_since.end()) {
                // 第一次发现 miss: 发一次防御性撤单 (防它仍是交易所活单) + 记录首次 miss 时刻
                _slot_miss_since[id] = nowSteadyMs;
                if (ctx && isValidLocalId(id)) {
                    const bool ok = orderApiCall([&] { return ctx->stra_cancel(id); });
                    if (_cancel_req_hook)
                        _cancel_req_hook();
                    if (ok) {
                        if (_perf)
                            _perf->recordCancelSent();
                    }
                }
                ++it;
                continue;
            }

            const uint64_t missAgeMs = nowSteadyMs >= missIt->second ? nowSteadyMs - missIt->second : 0;
            if (missAgeMs >= _reconcile_grace_ms) {
                // 连续两轮 (且距首次 >grace) 仍不在 tracker -> 清槽并释放挂单门禁
                _order_id_to_level.erase(id);
                _slot_miss_since.erase(missIt);
                it = level.order_ids.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed)
            recomputeLevelQtyUnlocked(level);
    };

    for (auto& lv : _bid_levels)
        processLevel(lv);
    for (auto& lv : _ask_levels)
        processLevel(lv);

    // 清理已不在任何槽位的残留 miss 记录
    wtp::wt_hashmap<uint32_t, bool> stillInSlots;
    for (const auto& lv : _bid_levels)
        for (uint32_t id : lv.order_ids)
            stillInSlots[id] = true;
    for (const auto& lv : _ask_levels)
        for (uint32_t id : lv.order_ids)
            stillInSlots[id] = true;
    for (auto it = _slot_miss_since.begin(); it != _slot_miss_since.end();) {
        if (stillInSlots.find(it->first) == stillInSlots.end())
            it = _slot_miss_since.erase(it);
        else
            ++it;
    }
}

bool FutuQuoter::onScoutFillCancelObligation(wtp::IUftStraCtx* ctx, uint32_t localid)
{
    RecursiveSpinGuard _g(_lock);
    if (!ctx)
        return false;
    if (_cfg.obligation_level >= _bid_levels.size())
        return false;

    auto it = _order_id_to_level.find(localid);
    if (it == _order_id_to_level.end())
        return false;
    const OrderLevelInfo info = it->second;

    if (info.level >= _cfg.obligation_level)
        return false;

    QuoteLevel& ob_lv = info.is_bid ? _bid_levels[_cfg.obligation_level] : _ask_levels[_cfg.obligation_level];
    if (!ob_lv.order_ids.empty()) {
        WTSLogger::info("[SCOUT] {} scout fill (lvl{}, {}) → cancel obligation lvl{} orders (avoid adverse fill)",
                        _cfg.code,
                        info.level,
                        info.is_bid ? "bid" : "ask",
                        _cfg.obligation_level);
        cancelLevelOrdersUnlocked(ctx, ob_lv, CancelReason::MANUAL, effectiveNowLocked());
    }
    return true;
}

void FutuQuoter::onOrder(uint32_t localid, bool isCanceled, double leftQty, uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);
    // Find level using tracker or linear search
    QuoteLevel* level = nullptr;

    if (_tracker) {
        UnifiedOrderInfo orderInfoBuf;
        if (_tracker->getOrderInfoCopy(localid, orderInfoBuf)) {
            const UnifiedOrderInfo* orderInfo = &orderInfoBuf;
            uint8_t idx = orderInfo->level_index;
            if (orderInfo->isBid() && idx < _bid_levels.size())
                level = &_bid_levels[idx];
            else if (!orderInfo->isBid() && idx < _ask_levels.size())
                level = &_ask_levels[idx];
        }
    }

    if (!level) {
        for (auto& l : _bid_levels) {
            for (uint32_t id : l.order_ids)
                if (id == localid) {
                    level = &l;
                    break;
                }
            if (level)
                break;
        }
        if (!level) {
            for (auto& l : _ask_levels) {
                for (uint32_t id : l.order_ids)
                    if (id == localid) {
                        level = &l;
                        break;
                    }
                if (level)
                    break;
            }
        }
    }

    if (level) {
        if (isCanceled || leftQty == 0) {
            level->order_ids.erase(std::remove(level->order_ids.begin(), level->order_ids.end(), localid),
                                   level->order_ids.end());
            if (_tracker)
                _tracker->untrackOrder(localid);
            _order_id_to_level.erase(localid);
            _slot_miss_since.erase(localid);
            recomputeLevelQtyUnlocked(*level);
        } else {
            if (_tracker)
                _tracker->updateOrderQty(localid, leftQty);
            recomputeLevelQtyUnlocked(*level);

            if (_tracker) {
                UnifiedOrderInfo orderInfoBuf;
                if (_tracker->getOrderInfoCopy(localid, orderInfoBuf)) {
                    bool should_cancel = false;
                    if (orderInfoBuf.isBid() && !_allow_bid)
                        should_cancel = true;
                    else if (!orderInfoBuf.isBid() && !_allow_ask)
                        should_cancel = true;

                    if (should_cancel && _ctx) {
                        if (_tracker->tryMarkPendingCancel(localid, CancelReason::INVENTORY_LIMIT, effectiveNowLocked())) {
                            WTSLogger::warn(
                                "[QUOTER] Post-submit cancel: {} order {} entered UnTrd but side blocked, cancelling",
                                _cfg.code,
                                localid);
                            bool ok = orderApiCall([&] { return _ctx->stra_cancel(localid); });
                            if (_cancel_req_hook)
                                _cancel_req_hook();
                            if (ok) {
                                {
                                    RecursiveSpinGuard _sg(_lock);
                                    noteSelfCancelledLocked(localid); // 保护性主动撤 (side blocked), 撤成不补挂
                                }
                                if (_perf)
                                    _perf->recordCancelSent();
                            }
                        }
                    }
                }
            }
        }

        if (uTime_HHMM > 0 && _bilateral_stats.hasSessionInfo()) {
            auto snapshot = getValidQuoteSnapshotUnlocked();
            _bilateral_stats.update(snapshot, uTime_HHMM, sec_in_min);
        }
    }
}

void FutuQuoter::onEntrustAck(uint32_t localid, uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);
    (void)localid;
    if (uTime_HHMM > 0 && _bilateral_stats.hasSessionInfo()) {
        auto snapshot = getValidQuoteSnapshotUnlocked();
        _bilateral_stats.update(snapshot, uTime_HHMM, sec_in_min);
    }
}

void FutuQuoter::onTrade(uint32_t localid, double vol, double price, uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);
    // 统计由 onOrder 独立驱动, 此处无双计
    (void)localid;
    (void)vol;
    (void)price;
    (void)uTime_HHMM;
    (void)sec_in_min;
}

void FutuQuoter::recomputeLevelQtyUnlocked(QuoteLevel& level) const
{
    if (!_tracker)
        return; // 无 tracker 时保留调用方设置的 qty

    double total = 0;
    for (uint32_t id : level.order_ids) {
        UnifiedOrderInfo oi;
        if (_tracker->getOrderInfoCopy(id, oi) && oi.isActive() && !oi.isPendingCancel())
            total += oi.qty;
    }
    level.qty = total;
}

bool FutuQuoter::isMyOrder(uint32_t localid) const
{
    RecursiveSpinGuard _g(_lock);
    return _order_id_to_level.find(localid) != _order_id_to_level.end();
}

ValidQuoteSnapshot FutuQuoter::getValidQuoteSnapshot() const
{
    RecursiveSpinGuard _g(_lock);
    return getValidQuoteSnapshotUnlocked();
}

ValidQuoteSnapshot FutuQuoter::getValidQuoteSnapshotUnlocked() const
{
    ValidQuoteSnapshot snapshot;
    snapshot.tick_size = _cfg.tick_size;

    const double target = _cfg.min_valid_qty;
    if (target <= 0)
        return snapshot;

    // Bid 侧累计加权（_bid_levels 已按价格优劣排序，level 0 = 最优 bid）
    {
        double cum_qty = 0;
        double weighted_sum = 0;
        for (const auto& level : _bid_levels) {
            if (!level.hasOrders() || level.qty <= 0)
                continue;
            if (snapshot.best_bid_price <= 0.0)
                snapshot.best_bid_price = level.price;
            double remain = target - cum_qty;
            if (remain <= 0)
                break;
            double take = (level.qty >= remain) ? remain : level.qty;
            weighted_sum += take * level.price;
            cum_qty += take;
            if (cum_qty >= target)
                break;
        }
        if (cum_qty >= target - 1e-9) {
            snapshot.has_valid_bid = true;
            snapshot.weighted_bid_price = weighted_sum / target;
        }
    }

    // Ask 侧累计加权
    {
        double cum_qty = 0;
        double weighted_sum = 0;
        for (const auto& level : _ask_levels) {
            if (!level.hasOrders() || level.qty <= 0)
                continue;
            if (snapshot.best_ask_price <= 0.0)
                snapshot.best_ask_price = level.price;
            double remain = target - cum_qty;
            if (remain <= 0)
                break;
            double take = (level.qty >= remain) ? remain : level.qty;
            weighted_sum += take * level.price;
            cum_qty += take;
            if (cum_qty >= target)
                break;
        }
        if (cum_qty >= target - 1e-9) {
            snapshot.has_valid_ask = true;
            snapshot.weighted_ask_price = weighted_sum / target;
        }
    }

    return snapshot;
}

} // namespace futu
