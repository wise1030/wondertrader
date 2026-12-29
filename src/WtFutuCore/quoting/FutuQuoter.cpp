/*!
 * \file FutuQuoter.cpp
 * \brief Multi-mode quoting engine — 公共门面 / 生命周期 / 槽位账本与统计
 *
 * 具体模式内核拆分为同成员函数实现:
 *   - FutuQuoterB1.cpp      : B1 单层义务报价内核
 *   - FutuQuoterB2.cpp      : B2 单层自由做市报价内核
 *   - FutuQuoterNativeA.cpp : 模式 A 原生报价对状态机
 *   - FutuQuoterScout.cpp   : 可选 scout 探测插件
 */
#include "quoting/FutuQuoter.h"
#include "order/OrderApiGuard.h"
#include "order/OrderIdUtils.h"
#include "infra/FutuTime.h"
#include "order/UnifiedOrderTracker.h"
#include "quoting/BilateralQuoteStats.h"
#include "infra/HotLogGate.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../WTSTools/WTSLogger.h"
#include <algorithm>
#include <mutex>
#include <utility>

namespace futu
{

FutuQuoter::FutuQuoter() : _tracker(nullptr) {}

void FutuQuoter::init(const QuoterConfig& cfg)
{
    RecursiveSpinGuard _g(_lock);
    _cfg = cfg;

    _ob_bid_level = QuoteLevel();
    _ob_bid_level.is_bid = true;
    _ob_ask_level = QuoteLevel();
    _ob_ask_level.is_bid = false;
    _scout_bid_level = QuoteLevel();
    _scout_bid_level.is_bid = true;
    _scout_ask_level = QuoteLevel();
    _scout_ask_level.is_bid = false;
    _scout_last_place_ms = 0;
    _scout_last_cancel_ms = 0;

    _order_id_to_level.clear();
    _recent_order_info.clear();
    _recent_order_ring.clear();
    _recent_order_head = 0;
    _slot_miss_since.clear();
    _self_cancel_set.clear();
    _self_cancel_ring.clear();
    _self_cancel_head = 0;

    _nq_state = NativePairState::IDLE;
    _nq_bid_lid = 0;
    _nq_ask_lid = 0;
    _nq_bid_price = _nq_ask_price = _nq_qty = 0.0;
    _nq_bid_left = _nq_ask_left = 0.0;
    _nq_bid_terminal = _nq_ask_terminal = true;
    _nq_last_send_ms = _nq_last_cancel_attempt_ms = _nq_backoff_until_ms = 0;
    _nq_fail_streak = 0;
    _nq_tracked_lids.clear();

    _ret_ticks = 2.0;
    _ret_cooldown_ms = 3000;
    _ret_buy_px = 0.0;
    _ret_buy_until_ms = 0;
    _ret_sell_px = 0.0;
    _ret_sell_until_ms = 0;
    _cur_risk_exempt_state = false;
}

void FutuQuoter::setMainRetreatParams(double ticks, uint32_t cooldown_ms)
{
    RecursiveSpinGuard _g(_lock);
    _ret_ticks = (std::isfinite(ticks) && ticks >= 0.0) ? ticks : 2.0;
    _ret_cooldown_ms = cooldown_ms;
    if (cooldown_ms == 0) {
        _ret_buy_px = 0.0;
        _ret_buy_until_ms = 0;
        _ret_sell_px = 0.0;
        _ret_sell_until_ms = 0;
    }
}

void FutuQuoter::noteExternalManagerCancelId(uint32_t id)
{
    RecursiveSpinGuard _g(_lock);
    noteSelfCancelledLocked(id);
}

void FutuQuoter::expireRetreatLocked(uint64_t now_ms)
{
    if (_ret_cooldown_ms == 0) {
        _ret_buy_px = 0.0;
        _ret_buy_until_ms = 0;
        _ret_sell_px = 0.0;
        _ret_sell_until_ms = 0;
        return;
    }
    if (_ret_buy_until_ms != 0 && now_ms >= _ret_buy_until_ms) {
        _ret_buy_px = 0.0;
        _ret_buy_until_ms = 0;
    }
    if (_ret_sell_until_ms != 0 && now_ms >= _ret_sell_until_ms) {
        _ret_sell_px = 0.0;
        _ret_sell_until_ms = 0;
    }
}

void FutuQuoter::fillRetreatBandInputUnlocked(ObligationBandInput& in, uint64_t now_ms) const
{
    in.bid_retreat_active = (_ret_cooldown_ms > 0 && _ret_buy_px > 0.0 && now_ms < _ret_buy_until_ms);
    in.bid_retreat_price = in.bid_retreat_active ? _ret_buy_px : 0.0;
    in.ask_retreat_active = (_ret_cooldown_ms > 0 && _ret_sell_px > 0.0 && now_ms < _ret_sell_until_ms);
    in.ask_retreat_price = in.ask_retreat_active ? _ret_sell_px : 0.0;
}

void FutuQuoter::writeMainRetreatOnFillUnlocked(bool is_buy, double price, uint64_t now_ms)
{
    if (!(price > 0.0) || !std::isfinite(price) || _ret_cooldown_ms == 0)
        return;
    const double t = (_cfg.tick_size > 0.0 && std::isfinite(_cfg.tick_size)) ? _cfg.tick_size : 1.0;
    const double rt = (std::isfinite(_ret_ticks) && _ret_ticks >= 0.0) ? std::min(_ret_ticks, 1e6) : 2.0;
    const double aligned_ticks = std::ceil(rt - 1e-9);
    const double offset = aligned_ticks * t;
    const uint64_t base_now = (now_ms > 0) ? now_ms : effectiveNowLocked();
    if (is_buy) {
        _ret_buy_px = price - offset;
        _ret_buy_until_ms = base_now + _ret_cooldown_ms;
    } else {
        _ret_sell_px = price + offset;
        _ret_sell_until_ms = base_now + _ret_cooldown_ms;
    }
}

void FutuQuoter::cancelOrdinaryMainBothUnlocked(wtp::IUftStraCtx* ctx, uint64_t now)
{
    cancelLevelOrdersUnlocked(ctx, _ob_bid_level, CancelReason::MANUAL, now);
    cancelLevelOrdersUnlocked(ctx, _ob_ask_level, CancelReason::MANUAL, now);
}

void FutuQuoter::setReplayClockMode(bool enable, std::function<uint64_t()> replay_now_fn)
{
    RecursiveSpinGuard _g(_lock);
    _replay_clock_mode = enable;
    _replay_clock_fn = std::move(replay_now_fn);
}

uint64_t FutuQuoter::effectiveNowLocked() const
{
    if (_replay_clock_mode) {
        if (_last_quote_now_ms > 0)
            return _last_quote_now_ms;
        return _replay_clock_fn ? _replay_clock_fn() : 0;
    }
    if (_last_quote_now_ms > 0) {
        const uint64_t steadyNow = futu::steadyNowMs();
        const uint64_t elapsed = (steadyNow >= _last_quote_steady_ms) ? (steadyNow - _last_quote_steady_ms) : 0;
        return _last_quote_now_ms + elapsed;
    }
    return futu::wallNowMs();
}

ObligationBandResult FutuQuoter::computeObligationBandForReq(const QuoteRequest& req) const
{
    ObligationBandInput in;
    in.mid = req.mid;
    in.tick_size = _cfg.tick_size;
    in.best_bid = req.best_bid;
    in.best_ask = req.best_ask;
    in.upper_limit = req.upper_limit;
    in.lower_limit = req.lower_limit;
    in.raw_bid = req.l0_bid_price;
    in.raw_ask = req.l0_ask_price;
    in.max_spread_ticks = _cfg.obligation_max_spread_ticks;
    in.protect_ticks = _cfg.protect_ticks;
    in.price_protection = _cfg.price_protection;
    fillRetreatBandInputUnlocked(in, (req.now > 0) ? req.now : effectiveNowLocked());
    return computeObligationBand(in);
}

uint32_t FutuQuoter::refreshQuotes(wtp::IUftStraCtx* ctx, const QuoteRequest& req)
{
    RecursiveSpinGuard _g(_lock);
    _ctx = ctx;
    _allow_bid = req.allow_bid;
    _allow_ask = req.allow_ask;
    if (!ctx)
        return 0;

    if (req.now > 0) {
        _last_quote_now_ms = req.now;
        if (!_replay_clock_mode)
            _last_quote_steady_ms = futu::steadyNowMs();
    }

    expireRetreatLocked((req.now > 0) ? req.now : effectiveNowLocked());

    bool risk_exempt = false;
    uint32_t placed = 0;

    // 硬风控停报对所有模式一致 (保守风控甲): halt_quoting / side_pause -> 撤该模式全部报价, 计豁免停报时长
    if (req.verdict.halt_quoting || req.verdict.side_pause_bid || req.verdict.side_pause_ask) {
        cancelAll(ctx);
        risk_exempt = true;
        sampleBilateralStatsUnlocked(req.uTime, req.sec_in_min, true);
        return 0;
    }

    switch (_cfg.quote_mode) {
    case QuoteMode::B1:
        placed = refreshB1ObligationUnlocked(ctx, req, risk_exempt);
        break;
    case QuoteMode::B2:
        placed = refreshB2FlexibleUnlocked(ctx, req, risk_exempt);
        break;
    case QuoteMode::A:
        placed = refreshNativeAUnlocked(ctx, req, risk_exempt);
        // v2.1: A 开放可选 scout (默认关闭)。A 风控抑制/allow 抑制 (risk_exempt) 时 scout 同步撤净不留探测单;
        // 正常报价/撤对重挂窗口 scout 参考当前原生对非终态价 (_nq_*) 或回退 mid 做价格包络防自成交。
        if (!_cfg.scout_enabled || risk_exempt) {
            if (scoutHasAnyOrdersUnlocked()) {
                std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
                cancelScoutUnlocked(ctx, (req.now > 0) ? req.now : effectiveNowLocked());
            }
        } else {
            const double rb_ref = (!_nq_bid_terminal && _nq_bid_price > 0.0) ? _nq_bid_price : req.mid;
            const double ra_ref = (!_nq_ask_terminal && _nq_ask_price > 0.0) ? _nq_ask_price : req.mid;
            maintainScoutUnlocked(ctx, req, rb_ref, ra_ref);
        }
        break;
    }

    // 后置采样: 反映本拍发撤完成后的当前在场报价快照, 而非挂单前旧快照
    sampleBilateralStatsUnlocked(req.uTime, req.sec_in_min, risk_exempt);
    return placed;
}

void FutuQuoter::recordRiskExemptSample(uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);
    sampleBilateralStatsUnlocked(uTime_HHMM, sec_in_min, true);
}

void FutuQuoter::sampleBilateralStatsUnlocked(uint32_t uTime, uint32_t sec, bool risk_exempt)
{
    _cur_risk_exempt_state = risk_exempt;
    if (uTime > 0 && _bilateral_stats.hasSessionInfo())
        _bilateral_stats.update(getValidQuoteSnapshotUnlocked(), uTime, sec, risk_exempt);
}

void FutuQuoter::cancelAll(wtp::IUftStraCtx* ctx)
{
    RecursiveSpinGuard _g(_lock);
    if (!ctx)
        return;
    const uint64_t now = effectiveNowLocked();
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());

    if (_cfg.quote_mode == QuoteMode::A) {
        sendNativeCancelUnlocked(ctx, now);
        cancelScoutUnlocked(ctx, now);
        return;
    }
    // B1 / B2 普通单主报价 + 各自 scout 槽全部撤 (幂等去重)
    cancelOrdinaryMainBothUnlocked(ctx, now);
    cancelLevelOrdersUnlocked(ctx, _scout_bid_level, CancelReason::MANUAL, now);
    cancelLevelOrdersUnlocked(ctx, _scout_ask_level, CancelReason::MANUAL, now);
}

void FutuQuoter::cancelSide(wtp::IUftStraCtx* ctx, bool cancel_bid)
{
    RecursiveSpinGuard _g(_lock);
    if (!ctx)
        return;
    const uint64_t now = effectiveNowLocked();
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());

    if (_cfg.quote_mode == QuoteMode::A) {
        // 原生 quote 整对原子撤销, 不支持单腿取消; 对应侧 scout 普通单同步撤
        sendNativeCancelUnlocked(ctx, now);
        cancelLevelOrdersUnlocked(ctx, cancel_bid ? _scout_bid_level : _scout_ask_level, CancelReason::INVENTORY_LIMIT, now);
        return;
    }
    cancelLevelOrdersUnlocked(ctx, cancel_bid ? _ob_bid_level : _ob_ask_level, CancelReason::INVENTORY_LIMIT, now);
    cancelLevelOrdersUnlocked(ctx, cancel_bid ? _scout_bid_level : _scout_ask_level, CancelReason::INVENTORY_LIMIT, now);
}

uint32_t FutuQuoter::cancelLevelOrders(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now)
{
    RecursiveSpinGuard _g(_lock);
    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
    return cancelLevelOrdersUnlocked(ctx, level, reason, now > 0 ? now : effectiveNowLocked());
}

uint32_t FutuQuoter::cancelLevelOrdersUnlocked(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now)
{
    if (!ctx)
        return 0;
    const uint64_t effNow = now > 0 ? now : effectiveNowLocked();
    uint32_t sent = 0;
    for (uint32_t id : level.order_ids) {
        if (!isValidLocalId(id))
            continue;

        bool shouldSend = true;
        if (_tracker && !_tracker->tryMarkPendingCancel(id, reason, effNow)) {
            UnifiedOrderInfo oi;
            shouldSend = !_tracker->getOrderInfoCopy(id, oi);
        }
        if (shouldSend) {
            bool ok = orderApiCall([&] { return ctx->stra_cancel(id); });
            if (_cancel_req_hook)
                _cancel_req_hook();
            if (ok) {
                noteSelfCancelledLocked(id);
                if (_perf)
                    _perf->recordCancelSent();
                sent++;
            }
        }
    }
    return sent;
}

void FutuQuoter::noteSelfCancelledLocked(uint32_t id)
{
    if (!isValidLocalId(id))
        return;
    if (_self_cancel_set.find(id) != _self_cancel_set.end())
        return;
    if (_self_cancel_ring.size() < 4096) {
        _self_cancel_ring.push_back(id);
    } else {
        const uint32_t old = _self_cancel_ring[_self_cancel_head];
        _self_cancel_set.erase(old);
        _self_cancel_ring[_self_cancel_head] = id;
        _self_cancel_head = (_self_cancel_head + 1) % 4096;
    }
    _self_cancel_set[id] = true;
}

bool FutuQuoter::isSelfCancelledId(uint32_t id) const
{
    RecursiveSpinGuard _g(_lock);
    return _self_cancel_set.find(id) != _self_cancel_set.end();
}

void FutuQuoter::noteRecentOrderLocked(uint32_t localid, const OrderLevelInfo& info)
{
    if (!isValidLocalId(localid))
        return;
    if (_recent_order_info.find(localid) == _recent_order_info.end()) {
        if (_recent_order_ring.size() < RECENT_ORDER_CAP) {
            _recent_order_ring.push_back(localid);
        } else {
            const uint32_t old = _recent_order_ring[_recent_order_head];
            _recent_order_info.erase(old);
            _recent_order_ring[_recent_order_head] = localid;
            _recent_order_head = (_recent_order_head + 1) % RECENT_ORDER_CAP;
        }
    }
    _recent_order_info[localid] = info;
}

double FutuQuoter::mainQtyObUnlocked() const
{
    double q_ob = normalizeQuoteLots(_cfg.base_qty);
    if (q_ob < _cfg.min_valid_qty)
        q_ob = normalizeQuoteLots(std::max(1.0, _cfg.min_valid_qty));
    if (q_ob < 1.0)
        q_ob = 1.0;
    return q_ob;
}

long long FutuQuoter::mainGuardTicksUnlocked() const
{
    const double w_max = _cfg.obligation_max_spread_ticks;
    long long guard_pt = static_cast<long long>(w_max);
    if (_cfg.price_protection && std::isfinite(_cfg.protect_ticks) && _cfg.protect_ticks >= 0.0) {
        const long long pt_base = std::max(0LL, static_cast<long long>(std::llround(_cfg.protect_ticks)));
        const long long slack = std::max(2LL, static_cast<long long>(w_max / 4));
        guard_pt = pt_base + slack;
    }
    return guard_pt;
}

void FutuQuoter::fillMainBandInputUnlocked(const QuoteRequest& req, ObligationBandInput& bin, uint64_t now_ms) const
{
    const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;
    bin.mid = req.mid;
    bin.tick_size = tick;
    bin.best_bid = req.best_bid;
    bin.best_ask = req.best_ask;
    bin.upper_limit = req.upper_limit;
    bin.lower_limit = req.lower_limit;
    bin.raw_bid = req.l0_bid_price;
    bin.raw_ask = req.l0_ask_price;
    bin.max_spread_ticks = _cfg.obligation_max_spread_ticks;
    bin.protect_ticks = _cfg.protect_ticks;
    bin.price_protection = _cfg.price_protection;
    fillRetreatBandInputUnlocked(bin, now_ms);
}

bool FutuQuoter::mainSingleLegKeepOkUnlocked(bool is_bid, double px, double live_q, uint32_t live_cnt, bool snap_ok,
                                             double best_bid, double best_ask, const ObligationBandInput& rin,
                                             long long guard_pt) const
{
    const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;
    if (is_bid) {
        const bool b_ret_ok = !rin.bid_retreat_active || (px > 0.0 && px <= rin.bid_retreat_price + 1e-6);
        return (live_cnt > 0 && live_q >= _cfg.min_valid_qty - 1e-9 && snap_ok && px > 0.0) &&
               (best_ask <= 0.0 || px <= best_ask - tick + 1e-6) &&
               (best_bid <= 0.0 || px <= best_bid + guard_pt * tick + 1e-6) && b_ret_ok;
    }
    const bool a_ret_ok = !rin.ask_retreat_active || (px > 0.0 && px >= rin.ask_retreat_price - 1e-6);
    return (live_cnt > 0 && live_q >= _cfg.min_valid_qty - 1e-9 && snap_ok && px > 0.0) &&
           (best_bid <= 0.0 || px >= best_bid + tick - 1e-6) &&
           (best_ask <= 0.0 || px >= best_ask - guard_pt * tick - 1e-6) && a_ret_ok;
}

void FutuQuoter::recomputeLevelQtyUnlocked(QuoteLevel& level) const
{
    if (!_tracker)
        return;
    double total = 0;
    for (uint32_t id : level.order_ids) {
        UnifiedOrderInfo oi;
        if (_tracker->getOrderInfoCopy(id, oi) && oi.isActive() && !oi.isPendingCancel())
            total += oi.qty;
    }
    level.qty = total;
}

void FutuQuoter::computeLevelLiveStatsUnlocked(const QuoteLevel& level,
                                               double& liveQty, double& wAvgPrice, uint32_t& liveCnt) const
{
    liveQty = 0.0;
    wAvgPrice = level.price;
    liveCnt = 0;
    double wsum = 0.0;
    if (!_tracker) {
        if (level.hasOrders() && level.qty > 0.0)
            liveQty = level.qty;
        return;
    }
    for (uint32_t id : level.order_ids) {
        UnifiedOrderInfo oi;
        if (_tracker->getOrderInfoCopy(id, oi) && oi.isActive() && !oi.isPendingCancel() && oi.qty > 0.0) {
            liveQty += oi.qty;
            wsum += oi.qty * oi.price;
            ++liveCnt;
        }
    }
    if (liveQty > 0.0 && liveCnt > 0)
        wAvgPrice = wsum / liveQty;
}

QuoteLevel* FutuQuoter::resolveOwnedLevelUnlocked(const OrderLevelInfo& info)
{
    switch (info.kind) {
    case OrderLevelInfo::KIND_B2_LEVEL:
    case OrderLevelInfo::KIND_B1_OBLIGATION:
        return info.is_bid ? &_ob_bid_level : &_ob_ask_level;
    case OrderLevelInfo::KIND_SCOUT:
        return info.is_bid ? &_scout_bid_level : &_scout_ask_level;
    }
    return nullptr;
}

void FutuQuoter::collectOrdinaryLevelsUnlocked(std::vector<QuoteLevel*>& out)
{
    out.clear();
    // B1 / B2 普通单主报价为同一对主槽; A 模式 _ob_* 不使用 (仅 scout 独立槽进普通 tracker 收敛)
    if (_cfg.quote_mode != QuoteMode::A) {
        out.push_back(&_ob_bid_level);
        out.push_back(&_ob_ask_level);
    }
    if (_cfg.scout_enabled) {
        out.push_back(&_scout_bid_level);
        out.push_back(&_scout_ask_level);
    }
}

bool FutuQuoter::registerPlacedOrderUnlocked(uint32_t localid,
                                             QuoteLevel& level,
                                             uint32_t levelIndex,
                                             bool isBid,
                                             double price,
                                             double qty,
                                             double mid,
                                             uint64_t now,
                                             uint8_t kind)
{
    if (!isValidLocalId(localid))
        return false;
    if (std::find(level.order_ids.begin(), level.order_ids.end(), localid) != level.order_ids.end())
        return false;
    if (_order_id_to_level.find(localid) != _order_id_to_level.end())
        return false;
    if (_tracker) {
        UnifiedOrderInfo existing;
        if (_tracker->getOrderInfoCopy(localid, existing))
            return false;
    }

    level.order_ids.push_back(localid);
    level.price = price;
    OrderLevelInfo oi;
    oi.kind = kind;
    oi.level = static_cast<uint8_t>(kind == OrderLevelInfo::KIND_B2_LEVEL ? levelIndex : 0);
    oi.is_bid = isBid;
    _order_id_to_level[localid] = oi;
    noteRecentOrderLocked(localid, oi);

    const uint64_t effPlaceTime = now > 0 ? now : effectiveNowLocked();
    if (_tracker) {
        _tracker->trackMMOrder(localid, levelIndex, _cfg.code, price, qty, mid, effPlaceTime, isBid);
        recomputeLevelQtyUnlocked(level);
    } else {
        level.qty = qty;
    }
    if (_perf)
        _perf->recordOrderPlaced();
    return true;
}

void FutuQuoter::reconcileSlotsWithTracker(wtp::IUftStraCtx* ctx)
{
    RecursiveSpinGuard _g(_lock);
    if (!_tracker)
        return; // 模式 A 原生报价腿不进普通槽位收敛 (collectOrdinaryLevelsUnlocked 已排除 _ob_*), 仅收敛 scout

    std::vector<QuoteLevel*> levels;
    collectOrdinaryLevelsUnlocked(levels);

    std::vector<uint32_t> candidates;
    candidates.reserve(_order_id_to_level.size() + 16);
    for (const auto* lv : levels)
        for (uint32_t id : lv->order_ids)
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

    const uint64_t nowSteadyMs = _replay_clock_mode ? effectiveNowLocked() : futu::steadyNowMs();
    auto processLevel = [&](QuoteLevel& level) {
        bool changed = false;
        for (auto it = level.order_ids.begin(); it != level.order_ids.end();) {
            const uint32_t id = *it;
            if (trackedIds.find(id) != trackedIds.end()) {
                _slot_miss_since.erase(id);
                ++it;
                continue;
            }

            auto missIt = _slot_miss_since.find(id);
            if (missIt == _slot_miss_since.end()) {
                _slot_miss_since[id] = nowSteadyMs;
                if (ctx && isValidLocalId(id)) {
                    const bool ok = orderApiCall([&] { return ctx->stra_cancel(id); });
                    if (_cancel_req_hook)
                        _cancel_req_hook();
                    if (ok) {
                        noteSelfCancelledLocked(id);
                        if (_perf)
                            _perf->recordCancelSent();
                    }
                }
                ++it;
                continue;
            }

            const uint64_t missAgeMs = nowSteadyMs >= missIt->second ? nowSteadyMs - missIt->second : 0;
            if (missAgeMs >= _reconcile_grace_ms) {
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

    for (auto* lv : levels)
        processLevel(*lv);

    wtp::wt_hashmap<uint32_t, bool> stillInSlots;
    for (const auto* lv : levels)
        for (uint32_t id : lv->order_ids)
            stillInSlots[id] = true;
    for (auto it = _slot_miss_since.begin(); it != _slot_miss_since.end();) {
        if (stillInSlots.find(it->first) == stillInSlots.end())
            it = _slot_miss_since.erase(it);
        else
            ++it;
    }
}

void FutuQuoter::onOrder(uint32_t localid, bool isCanceled, double leftQty, uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);

    // 模式 A 报价腿独立处理 (不走普通槽位/_tracker MM 池)
    if (_nq_tracked_lids.find(localid) != _nq_tracked_lids.end()) {
        onNativeLegOrderUnlocked(localid, isCanceled, leftQty);
        sampleBilateralStatsUnlocked(uTime_HHMM, sec_in_min, _cur_risk_exempt_state);
        return;
    }

    auto mapIt = _order_id_to_level.find(localid);
    if (mapIt == _order_id_to_level.end())
        return;
    const OrderLevelInfo info = mapIt->second;
    QuoteLevel* level = resolveOwnedLevelUnlocked(info);
    if (!level) {
        _order_id_to_level.erase(mapIt);
        return;
    }

    if (isCanceled || leftQty == 0) {
        level->order_ids.erase(std::remove(level->order_ids.begin(), level->order_ids.end(), localid),
                               level->order_ids.end());
        if (_tracker)
            _tracker->untrackOrder(localid);
        _order_id_to_level.erase(localid);
        _slot_miss_since.erase(localid);
        recomputeLevelQtyUnlocked(*level);
    } else {
        if (_tracker) {
            _tracker->updateOrderQty(localid, leftQty);
            recomputeLevelQtyUnlocked(*level);

            // Post-submit side blocked cancel (scout 由 scout 自身 owner 管理, 不走此分支)
            if (info.kind != OrderLevelInfo::KIND_SCOUT) {
                UnifiedOrderInfo orderInfoBuf;
                if (_tracker->getOrderInfoCopy(localid, orderInfoBuf)) {
                    bool should_cancel = false;
                    if (orderInfoBuf.isBid() && !_allow_bid)
                        should_cancel = true;
                    else if (!orderInfoBuf.isBid() && !_allow_ask)
                        should_cancel = true;

                    if (should_cancel && _ctx) {
                        if (_tracker->tryMarkPendingCancel(localid, CancelReason::INVENTORY_LIMIT, effectiveNowLocked())) {
                            WTSLogger::warn("[QUOTER] Post-submit cancel: {} order {} entered UnTrd but side blocked, cancelling",
                                            _cfg.code, localid);
                            bool ok = orderApiCall([&] { return _ctx->stra_cancel(localid); });
                            if (_cancel_req_hook)
                                _cancel_req_hook();
                            if (ok) {
                                noteSelfCancelledLocked(localid);
                                if (_perf)
                                    _perf->recordCancelSent();
                            }
                        }
                    }
                }
            }
        }
    }

    sampleBilateralStatsUnlocked(uTime_HHMM, sec_in_min, _cur_risk_exempt_state);
}

void FutuQuoter::onEntrustAck(uint32_t /*localid*/, uint32_t uTime_HHMM, uint32_t sec_in_min)
{
    RecursiveSpinGuard _g(_lock);
    sampleBilateralStatsUnlocked(uTime_HHMM, sec_in_min, _cur_risk_exempt_state);
}

bool FutuQuoter::onTrade(uint32_t localid, double vol, double price, uint32_t /*uTime*/, uint32_t /*sec*/)
{
    // v2.1 成交回报线程唯一入口 (一次加锁 + 一次查近期发单保留环):
    //   - 路由依据 _recent_order_info 而非终态即删的 _order_id_to_level, 实盘「先终态 on_order 后 on_trade」
    //     或发撤后迟到成交回报仍能识别本方向主腿/scout, 不漏写 retreat 锚、不漏整对撤;
    //   - scout 成交: 快撤全部剩余 scout + 强制连带撤主做市剩余 (不写主 retreat 锚);
    //   - 主腿成交: 写本方向主 retreat 锚 + 整对撤主剩余;
    //   - 重挂统一留给下一 tick 行情线程 processQuoting (撤单未确认不叠单, 回报线程绝不发新单)。
    //   - 重复/迟到回报幂等安全: tryMarkPendingCancel 与 sendNativeCancelUnlocked 重试节流去重, 不会重复物理发撤。
    RecursiveSpinGuard _g(_lock);
    if (!_ctx || !(vol > 0.0))
        return false;

    auto it = _recent_order_info.find(localid);
    if (it == _recent_order_info.end())
        return false; // 非本 Quoter 近期发单 (或已超 4096 条 FIFO 淘汰)
    const OrderLevelInfo info = it->second;

    std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
    const uint64_t now = effectiveNowLocked();

    if (info.kind == OrderLevelInfo::KIND_SCOUT) {
        cancelScoutUnlocked(_ctx, now);
        if (_cfg.quote_mode == QuoteMode::A) {
            sendNativeCancelUnlocked(_ctx, now);
        } else {
            cancelOrdinaryMainBothUnlocked(_ctx, now);
        }
        WTSLogger::info("[SCOUT] {} scout filled (localid={}, side={}) -> fast cancel scout + force cancel main pair (next-tick requote)",
                        _cfg.code, localid, info.is_bid ? "bid" : "ask");
        return true;
    }

    writeMainRetreatOnFillUnlocked(info.is_bid, price, now);
    if (_cfg.quote_mode == QuoteMode::A) {
        sendNativeCancelUnlocked(_ctx, now);
    } else {
        cancelOrdinaryMainBothUnlocked(_ctx, now);
    }
    return true;
}

bool FutuQuoter::isMyOrder(uint32_t localid) const
{
    RecursiveSpinGuard _g(_lock);
    return _order_id_to_level.find(localid) != _order_id_to_level.end() ||
           _nq_tracked_lids.find(localid) != _nq_tracked_lids.end();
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

    if (_cfg.quote_mode == QuoteMode::B1 || _cfg.quote_mode == QuoteMode::B2) {
        // B1 / B2 单层主报价: 只读主槽实时非 pending 量/价 (scout 不凑数也不污染加权价)
        double bq = 0, bpx = 0, aq = 0, apx = 0;
        uint32_t bcnt = 0, acnt = 0;
        computeLevelLiveStatsUnlocked(_ob_bid_level, bq, bpx, bcnt);
        computeLevelLiveStatsUnlocked(_ob_ask_level, aq, apx, acnt);
        if (bq > 0.0) {
            snapshot.best_bid_price = bpx;
            if (bq >= target - 1e-9) {
                snapshot.has_valid_bid = true;
                snapshot.weighted_bid_price = bpx;
            }
        }
        if (aq > 0.0) {
            snapshot.best_ask_price = apx;
            if (aq >= target - 1e-9) {
                snapshot.has_valid_ask = true;
                snapshot.weighted_ask_price = apx;
            }
        }
        return snapshot;
    }

    // 模式 A: 报价对双腿实时剩余有效手数 (终态腿不再计入在场深度)
    const double bleft = (!_nq_bid_terminal && _nq_bid_lid != 0) ? _nq_bid_left : 0.0;
    const double aleft = (!_nq_ask_terminal && _nq_ask_lid != 0) ? _nq_ask_left : 0.0;
    if (bleft > 0.0) {
        snapshot.best_bid_price = _nq_bid_price;
        if (bleft >= target - 1e-9) {
            snapshot.has_valid_bid = true;
            snapshot.weighted_bid_price = _nq_bid_price;
        }
    }
    if (aleft > 0.0) {
        snapshot.best_ask_price = _nq_ask_price;
        if (aleft >= target - 1e-9) {
            snapshot.has_valid_ask = true;
            snapshot.weighted_ask_price = _nq_ask_price;
        }
    }
    return snapshot;
}

} // namespace futu
