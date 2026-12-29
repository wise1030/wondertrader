/*!
 * \file FutuQuoterScout.cpp
 * \brief 可选 Scout 探测插件 (A/B1/B2 均可选开启, 默认关闭)
 *
 * 业务定位:
 *   - 以固定小手数 (scoutQty, 不衰减) 挂在比主義务价更靠前的位置探测即时吃单冲击;
 *   - 快速撤单优先: 盘口逆向移动超 scoutMoveCancelTicks、scout 掉出安全价格包络或 scout 成交时立即撤剩余 scout,
 *     快撤绝不走 sticky、绝不因预算/间隔节流而延迟;
 *   - 新 scout 挂入受两道安全锁约束:
 *     ① 显式自成交与价格包络 (不依赖 OrderRouter STP, 因 MM 直发单不经 OrderRouter): 既满足市场盘口防穿, 又严格低于
 *        当前自家主義务/另一 scout 的实时非 pending 卖价 (卖 scout 对称), 再经 tracker->checkSelfTrade 复核;
 *     ② 撤单软预算: 当撤单窗口使用率 > scoutCancelBudgetRatio 时暂停新发 scout (只节流新发, 绝不延迟撤单),
 *        把撤单额度留给主报价与风控通道。
 */
#include "quoting/FutuQuoter.h"
#include "order/OrderApiGuard.h"
#include "order/OrderIdUtils.h"
#include "infra/HotLogGate.h"
#include "order/UnifiedOrderTracker.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../WTSTools/WTSLogger.h"
#include <algorithm>
#include <cmath>
#include <mutex>

namespace futu
{

namespace
{
constexpr uint64_t kScoutMinPlaceIntervalMs = 100; // 新 scout 挂入最小间隔 (防抖, 不影响快撤)

inline long long tickFloorToInt(double price, double tick)
{
    return static_cast<long long>(std::floor(price / tick + 1e-9));
}
inline long long tickCeilToInt(double price, double tick)
{
    return static_cast<long long>(std::ceil(price / tick - 1e-9));
}
} // namespace

bool FutuQuoter::scoutHasAnyOrdersUnlocked() const
{
    return !_scout_bid_level.order_ids.empty() || !_scout_ask_level.order_ids.empty();
}

void FutuQuoter::cancelScoutUnlocked(wtp::IUftStraCtx* ctx, uint64_t now)
{
    if (!ctx)
        return;
    if (scoutHasAnyOrdersUnlocked())
        _scout_last_cancel_ms = now;
    cancelLevelOrdersUnlocked(ctx, _scout_bid_level, CancelReason::MANUAL, now);
    cancelLevelOrdersUnlocked(ctx, _scout_ask_level, CancelReason::MANUAL, now);
}

uint32_t FutuQuoter::placeScoutSideUnlocked(wtp::IUftStraCtx* ctx, bool isBid, double price, double qty, double mid, uint64_t now)
{
    if (!ctx || qty <= 0.0 || price <= 0.0)
        return 0;

    // 发出前显式自成交检查 (不依赖 OrderRouter, 不做 CANCEL_MM_FIRST 动作: 冲突时宁可不挂 scout)
    if (_tracker) {
        const SelfTradeCheckResult stp = _tracker->checkSelfTrade(_cfg.code, isBid, price, false);
        if (stp.has_risk) {
            if (futu::HotLogGate::hit())
                WTSLogger::debug("[SCOUT] {} skip {} scout @ {:.2f}: explicit self-trade conflict", _cfg.code,
                                 isBid ? "bid" : "ask", price);
            return 0;
        }
    }

    QuoteLevel& lv = isBid ? _scout_bid_level : _scout_ask_level;
    if (!lv.order_ids.empty())
        return 0; // B+ 槽位门禁: 旧 scout 未终态清空前不挂新单

    const auto ids = orderApiCall([&]() {
        return isBid ? ctx->stra_buy(_cfg.code.c_str(), price, qty)
                     : ctx->stra_sell(_cfg.code.c_str(), price, qty);
    });
    uint32_t reg = 0;
    for (uint32_t id : ids) {
        if (registerPlacedOrderUnlocked(id, lv, SCOUT_TRACKER_LEVEL_INDEX, isBid, price, qty, mid, now,
                                        OrderLevelInfo::KIND_SCOUT))
            ++reg;
    }
    return reg;
}

void FutuQuoter::maintainScoutUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, double main_bid_px, double main_ask_px)
{
    if (!_cfg.scout_enabled) {
        if (scoutHasAnyOrdersUnlocked())
            cancelScoutUnlocked(ctx, (req.now > 0) ? req.now : effectiveNowLocked());
        return;
    }

    const uint64_t now = (req.now > 0) ? req.now : effectiveNowLocked();
    const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;
    const double best_bid = req.best_bid;
    const double best_ask = req.best_ask;

    if (!(best_bid > 0.0) || !(best_ask > best_bid) || !std::isfinite(best_bid) || !std::isfinite(best_ask)) {
        cancelScoutUnlocked(ctx, now);
        return;
    }

    // 实时主报价非 pending 价 (包络内界参考: B1/B2 主槽; A 模式 _ob_* 恒空, 自动回退调用方传入的 _nq/req.mid 参考价)
    double mb_q = 0, mb_px = main_bid_px, ma_q = 0, ma_px = main_ask_px;
    uint32_t mb_n = 0, ma_n = 0;
    computeLevelLiveStatsUnlocked(_ob_bid_level, mb_q, mb_px, mb_n);
    computeLevelLiveStatsUnlocked(_ob_ask_level, ma_q, ma_px, ma_n);
    if (mb_q <= 0.0)
        mb_px = main_bid_px;
    if (ma_q <= 0.0)
        ma_px = main_ask_px;

    // Scout 买价上界 (tick 数): 必须同时低于市场卖一与自家实时主義务卖一至少 1 tick
    double bid_cap_px = best_ask - tick;
    if (ma_px > 0.0)
        bid_cap_px = std::min(bid_cap_px, ma_px - tick);
    // Scout 卖价下界 (tick 数): 必须同时高于市场买一与自家实时主義务买一至少 1 tick
    double ask_floor_px = best_bid + tick;
    if (mb_px > 0.0)
        ask_floor_px = std::max(ask_floor_px, mb_px + tick);

    // 1) 快撤检查 (最高优先, 不受预算/间隔节流)
    double sb_lq = 0, sb_lpx = 0, sa_lq = 0, sa_lpx = 0;
    uint32_t sb_n = 0, sa_n = 0;
    computeLevelLiveStatsUnlocked(_scout_bid_level, sb_lq, sb_lpx, sb_n);
    computeLevelLiveStatsUnlocked(_scout_ask_level, sa_lq, sa_lpx, sa_n);

    const double move_ticks = _cfg.scout_move_cancel_ticks;
    const bool bid_fast_cancel = (sb_n > 0) &&
        (sb_lpx > bid_cap_px + 1e-9 || best_bid < sb_lpx - move_ticks * tick - 1e-9);
    const bool ask_fast_cancel = (sa_n > 0) &&
        (sa_lpx < ask_floor_px - 1e-9 || best_ask > sa_lpx + move_ticks * tick + 1e-9);

    if (bid_fast_cancel || ask_fast_cancel) {
        if (bid_fast_cancel)
            cancelLevelOrdersUnlocked(ctx, _scout_bid_level, CancelReason::MANUAL, now);
        if (ask_fast_cancel)
            cancelLevelOrdersUnlocked(ctx, _scout_ask_level, CancelReason::MANUAL, now);
        _scout_last_cancel_ms = now;
    }

    // 2) 计算目标探测价 (整数 tick 对齐)
    long long sbid_t = tickFloorToInt(best_bid + _cfg.scout_offset_ticks * tick, tick);
    sbid_t = std::min(sbid_t, tickFloorToInt(bid_cap_px, tick));
    long long sask_t = tickCeilToInt(best_ask - _cfg.scout_offset_ticks * tick, tick);
    sask_t = std::max(sask_t, tickCeilToInt(ask_floor_px, tick));

    const double sbid = static_cast<double>(sbid_t) * tick;
    const double sask = static_cast<double>(sask_t) * tick;
    const double sqty = normalizeQuoteLots(_cfg.scout_qty);

    // 区间可行性: 两 scout 目标价也必须严格正价差且在涨跌停内
    bool band_feasible = (sbid_t >= 1 && sbid_t < sask_t);
    if (req.lower_limit > 0.0 && sbid < req.lower_limit - 1e-9)
        band_feasible = false;
    if (req.upper_limit > 0.0 && sask > req.upper_limit + 1e-9)
        band_feasible = false;

    // 3) 新 scout 挂入预算与间隔节流 (只节流新发, 从不节流上面的快撤)
    const double cancel_usage = _cancel_window_usage_fn ? _cancel_window_usage_fn() : 0.0;
    const bool budget_ok = (cancel_usage <= _cfg.scout_cancel_budget_ratio + 1e-9);
    const bool interval_ok = (_scout_last_place_ms == 0 || now < _scout_last_place_ms ||
                              (now - _scout_last_place_ms) >= kScoutMinPlaceIntervalMs);

    if (band_feasible && budget_ok && interval_ok) {
        uint32_t placed_now = 0;
        // 买 scout: 槽内无残留 ID (B+), 且当前存活 scout 量不足或价已偏离目标才挂
        const bool bid_keep = (sb_n > 0 && !bid_fast_cancel && sb_lq >= sqty - 1e-9 &&
                               std::abs(sb_lpx - sbid) <= 0.5 * tick + 1e-6);
        if (!bid_keep && _scout_bid_level.order_ids.empty() && sbid <= bid_cap_px + 1e-9) {
            placed_now += placeScoutSideUnlocked(ctx, true, sbid, sqty, req.mid, now);
        }

        // 对称卖 scout (注意本侧检查基于当前 _scout_ask_level 状态)
        const bool ask_keep = (sa_n > 0 && !ask_fast_cancel && sa_lq >= sqty - 1e-9 &&
                               std::abs(sa_lpx - sask) <= 0.5 * tick + 1e-6);
        if (!ask_keep && _scout_ask_level.order_ids.empty() && sask >= ask_floor_px - 1e-9) {
            placed_now += placeScoutSideUnlocked(ctx, false, sask, sqty, req.mid, now);
        }

        if (placed_now > 0)
            _scout_last_place_ms = now;
    }
}

} // namespace futu
