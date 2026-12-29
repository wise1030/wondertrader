/*!
 * \file FutuQuoterB1.cpp
 * \brief B1 普通单做市义务内核 (单层主义务对 + 内钳定价 + 非对称安全保有 + 成交整对撤重挂 + 宽度风控选A)
 *
 * 拍板终稿契约 (2026-12-27 第二批):
 *   - 非豁免正常报价时段 (风控/流控/allow 全放行): 主義务每边挂 Q_ob (>= base_qty 且 >= min_valid_qty 整数手);
 *   - 保有判据 (不追窄目标带/mid 微动):
 *       1) 两侧在场非 pending 深度均 >= min_valid_qty;
 *       2) 两侧实时价正价差全宽 <= W_max (考核上限), 且未穿对手价;
 *       3) 非对称激进护栏: 买价未高于 best_bid + guard_pt*t (变激进贴近盘口深处才重排),
 *          卖价未低于 best_ask - guard_pt*t; 若旧买价低于买一/旧卖价高于卖一 (变得比盘口更保守) -> 保留不动不追价;
 *   - 部分成交立即整对撤: 已在 FutuQuoter::onTrade 对主義务成交当拍撤双腿剩余, 撤成清槽后由本函数重挂;
 *   - 重排挂出: 优先只修失配侧 (若新旧配对宽度超 W_max 则整对换), 手数恒为 Q_ob 不因偏离清 0;
 *     若单侧重挂会超 W_max, 升级整对撤挂;
 *   - 宽度风控 (band.valid=false, 即 pt 调至 pt_max 仍满足不了 W_max): 不发任何新报单、不撤场上存量单 (选 A);
 *       场上快照仍构成完整合规双边 -> 按真实在场正常统计; 若因此未能形成完整合规双边 -> 计 riskp 风控豁免不进质量 inv。
 */
#include "quoting/FutuQuoter.h"
#include "order/OrderApiGuard.h"
#include "order/UnifiedOrderTracker.h"
#include "infra/HotLogGate.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../WTSTools/WTSLogger.h"
#include <algorithm>
#include <cmath>
#include <mutex>

namespace futu
{

uint32_t FutuQuoter::refreshB1ObligationUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt)
{
    risk_exempt = false;
    const uint64_t now = (req.now > 0) ? req.now : effectiveNowLocked();

    // 义务手数: 与 B2 同源 helper (运行时直读 _cfg.base_qty, 不低于 min_valid_qty)
    const double q_ob = mainQtyObUnlocked();

    // 保守风控甲: 流控/allow 抑制照常执行撤对应侧, 不强行内钳满挂
    const bool allow_b = req.allow_bid && !req.verdict.pending_drain_bid;
    const bool allow_a = req.allow_ask && !req.verdict.pending_drain_ask;
    if (!allow_b || !allow_a) {
        std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
        if (!allow_b)
            cancelLevelOrdersUnlocked(ctx, _ob_bid_level, CancelReason::INVENTORY_LIMIT, now);
        if (!allow_a)
            cancelLevelOrdersUnlocked(ctx, _ob_ask_level, CancelReason::INVENTORY_LIMIT, now);
        cancelScoutUnlocked(ctx, now);
        risk_exempt = true;
        return 0;
    }

    const double w_max = _cfg.obligation_max_spread_ticks;
    const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;

    // 场内当前主義务对真实状态 (非 pending 实时量与均价)
    double bq = 0, bpx = 0, aq = 0, apx = 0;
    uint32_t bcnt = 0, acnt = 0;
    computeLevelLiveStatsUnlocked(_ob_bid_level, bq, bpx, bcnt);
    computeLevelLiveStatsUnlocked(_ob_ask_level, aq, apx, acnt);

    const ValidQuoteSnapshot snap0 = getValidQuoteSnapshotUnlocked();
    const double live_spread_ticks = (bq > 0.0 && aq > 0.0 && tick > 0.0) ? ((apx - bpx) / tick) : 0.0;

    // 非对称保有护栏与单腿保有判据: 与 B2 共用同源 helper (B1 额外加 pair_spread_ok 成对考核)
    const long long guard_pt = mainGuardTicksUnlocked();
    ObligationBandInput rin;
    fillMainBandInputUnlocked(req, rin, now);

    const bool bid_side_ok = mainSingleLegKeepOkUnlocked(true, bpx, bq, bcnt, snap0.has_valid_bid,
                                                         req.best_bid, req.best_ask, rin, guard_pt);
    const bool ask_side_ok = mainSingleLegKeepOkUnlocked(false, apx, aq, acnt, snap0.has_valid_ask,
                                                         req.best_bid, req.best_ask, rin, guard_pt);
    const bool pair_spread_ok = (bpx > 0.0 && apx > bpx &&
                                 obligationSpreadWithinLimit(live_spread_ticks, w_max));

    const bool keep_ok = bid_side_ok && ask_side_ok && pair_spread_ok;

    uint32_t placed = 0;
    if (!keep_ok) {
        const ObligationBandResult band = computeObligationBandForReq(req);
        std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());

        if (band.valid) {
            bool replace_bid = !bid_side_ok;
            bool replace_ask = !ask_side_ok;
            if (!replace_bid && !replace_ask) {
                // 双侧自身位置与深度尚可, 仅组合全宽不合规: 按库存方向选一侧调整试算
                if (req.strategy.long_delta_util >= req.strategy.short_delta_util)
                    replace_ask = true;
                else
                    replace_bid = true;
            }

            // 单侧重挂与保留旧价组合仍需满足硬防穿 + 全宽 <= W_max; 不满足则整对换 (绝不挂超宽无效对)
            auto pairComboOk = [&](bool rb, bool ra) -> bool {
                const double cb = rb ? band.bid : bpx;
                const double ca = ra ? band.ask : apx;
                if (cb <= 0.0 || ca <= cb)
                    return false;
                if (req.best_ask > 0.0 && cb > req.best_ask - tick + 1e-6)
                    return false;
                if (req.best_bid > 0.0 && ca < req.best_bid + tick - 1e-6)
                    return false;
                return obligationSpreadWithinLimit((ca - cb) / tick, w_max);
            };
            if (!pairComboOk(replace_bid, replace_ask)) {
                replace_bid = true;
                replace_ask = true;
            }

            if (replace_bid) {
                cancelLevelOrdersUnlocked(ctx, _ob_bid_level, CancelReason::MANUAL, now);
                if (_ob_bid_level.order_ids.empty()) {
                    const auto ids = orderApiCall([&] { return ctx->stra_buy(_cfg.code.c_str(), band.bid, q_ob); });
                    uint32_t reg = 0;
                    for (uint32_t id : ids) {
                        if (registerPlacedOrderUnlocked(id, _ob_bid_level, 0, true, band.bid, q_ob, req.mid, now,
                                                        OrderLevelInfo::KIND_B1_OBLIGATION))
                            ++reg;
                    }
                    placed += reg;
                    if (reg > 0 && _perf)
                        _perf->recordQuotePlaced();
                }
            }

            if (replace_ask) {
                cancelLevelOrdersUnlocked(ctx, _ob_ask_level, CancelReason::MANUAL, now);
                if (_ob_ask_level.order_ids.empty()) {
                    const auto ids = orderApiCall([&] { return ctx->stra_sell(_cfg.code.c_str(), band.ask, q_ob); });
                    uint32_t reg = 0;
                    for (uint32_t id : ids) {
                        if (registerPlacedOrderUnlocked(id, _ob_ask_level, 0, false, band.ask, q_ob, req.mid, now,
                                                        OrderLevelInfo::KIND_B1_OBLIGATION))
                            ++reg;
                    }
                    placed += reg;
                    if (reg > 0 && _perf)
                        _perf->recordQuotePlaced();
                }
            }
        } else {
            // v2.0 宽度/retreat 装不下风控: 暂停双边新发报单;
            //   - 场上若仍有【同时满足宽度与 retreat 硬检验】的完整合规存量对 (选 A): 保留存量合规旧单 (按真实在场统计);
            //   - 若场上已无合规存量对 (如部分成交整对撤后槽内仅余 pending 单, 或存量价违反 retreat): 幂等撤残余非 pending 违规单, 计 riskp 豁免。
            if (futu::HotLogGate::hit()) {
                WTSLogger::warn("[B1-WIDTH-RISK] {} band width/retreat risk pause (W_max={:.0f}t, mid={:.2f}, bb={:.2f}, ba={:.2f}, bRet={}/{:.2f}, aRet={}/{:.2f}) -> pause new quotes",
                                _cfg.code, w_max, req.mid, req.best_bid, req.best_ask,
                                rin.bid_retreat_active, rin.bid_retreat_price, rin.ask_retreat_active, rin.ask_retreat_price);
            }
            const ValidQuoteSnapshot cur = getValidQuoteSnapshotUnlocked();
            const bool cur_b_ret_ok = !rin.bid_retreat_active || (cur.best_bid_price > 0.0 && cur.best_bid_price <= rin.bid_retreat_price + 1e-6);
            const bool cur_a_ret_ok = !rin.ask_retreat_active || (cur.best_ask_price > 0.0 && cur.best_ask_price >= rin.ask_retreat_price - 1e-6);
            const bool live_pair_qualified = cur.has_valid_bid && cur.has_valid_ask &&
                (cur.getSpreadTicks() > 1e-9) && (cur.getSpreadTicks() <= w_max + 1e-9) &&
                cur_b_ret_ok && cur_a_ret_ok;
            if (live_pair_qualified) {
                risk_exempt = false;
                return 0;
            }
            cancelOrdinaryMainBothUnlocked(ctx, now); // pendingCancel 由 tracker 去重, 不重复物理发撤
            risk_exempt = true;
            return 0;
        }
    }

    // 可选 scout 插件: 包络参考当前主義务对有效价 (替换未即时成交时参考 band)
    if (_cfg.scout_enabled) {
        const double rb_ref = (bpx > 0.0) ? bpx : req.mid;
        const double ra_ref = (apx > 0.0) ? apx : req.mid;
        maintainScoutUnlocked(ctx, req, rb_ref, ra_ref);
    } else if (scoutHasAnyOrdersUnlocked()) {
        std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());
        cancelScoutUnlocked(ctx, now);
    }

    return placed;
}

} // namespace futu
