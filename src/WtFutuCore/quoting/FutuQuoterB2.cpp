/*!
 * \file FutuQuoterB2.cpp
 * \brief B2 普通单自由做市内核 (v2.0: 主报价单层, 手数/retreat/价格与 B1 同源, 唯一区别为单腿独立准入可挂单边)
 *
 * 拍板契约 (v2.0):
 *   - B2 不需要完全满足做市义务, 可以挂单边; 除此之外与 B1 一致:
 *     * 手数 q_ob 与 B1 完全相同 (base_qty 满手数且 >= min_valid_qty 整数手; 无 util 手数衰减、无层乘数、无多层偏移);
 *     * 价格来源 l0_bid/l0_ask 与 retreat 硬检验公式与 B1/A 完全相同;
 *     * teenie 执行名义 pt_base (单腿无 W_max 装宽需求, 不放宽 pt_base), 与 retreat 硬边界取交集并做防穿/涨跌停约束;
 *     * 单腿保有判据与 B1 单腿非对称护栏同源 (不做 W_max 成对宽度考核: 两腿都在但全宽 > W_max 也合法);
 *     * 某条腿 retreat/teenie 区间为空装不出合法价 -> 只停该单腿 (撤/不挂该腿), 另一腿照常保有或挂出;
 *     * 部分成交整对撤主剩余由 onTrade 统一完成, 重算挂单在下一 tick processQuoting 执行 (槽位未空不叠单);
 *     * 保守风控甲: allow=false / pending_drain 抑制沿用 B1 风控抑制 (撤被禁侧、计 riskp 豁免), 策略库存调节不混 riskp。
 */
#include "quoting/FutuQuoter.h"
#include "order/OrderApiGuard.h"
#include "order/UnifiedOrderTracker.h"
#include "../../Includes/IUftStraCtx.h"
#include <algorithm>
#include <cmath>
#include <mutex>

namespace futu
{

uint32_t FutuQuoter::refreshB2FlexibleUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt)
{
    risk_exempt = false;
    const uint64_t now = (req.now > 0) ? req.now : effectiveNowLocked();

    const double q_ob = mainQtyObUnlocked();

    // 保守风控甲 (与 B1 一致): allow 抑制/pending_drain -> 撤被禁侧, 计豁免停报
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

    const double tick = (_cfg.tick_size > 0.0) ? _cfg.tick_size : 1.0;

    // 场内主报价实时状态 (非 pending 实时量与均价)
    double bq = 0, bpx = 0, aq = 0, apx = 0;
    uint32_t bcnt = 0, acnt = 0;
    computeLevelLiveStatsUnlocked(_ob_bid_level, bq, bpx, bcnt);
    computeLevelLiveStatsUnlocked(_ob_ask_level, aq, apx, acnt);

    // 与 B1 同源: 非对称保有护栏 + 带输入 + 单腿保有判据共用同一 helper (唯一区别是不做成对 pair_spread_ok 考核)
    const long long guard_pt = mainGuardTicksUnlocked();
    ObligationBandInput bin;
    fillMainBandInputUnlocked(req, bin, now);

    const bool bid_leg_keep = mainSingleLegKeepOkUnlocked(true, bpx, bq, bcnt, true,
                                                          req.best_bid, req.best_ask, bin, guard_pt);
    const bool ask_leg_keep = mainSingleLegKeepOkUnlocked(false, apx, aq, acnt, true,
                                                          req.best_bid, req.best_ask, bin, guard_pt);

    uint32_t placed = 0;
    {
        std::lock_guard<std::recursive_mutex> apiBatchLock(orderApiMutex());

        // ---- 买腿独立准入 ----
        if (!bid_leg_keep) {
            long long b_lo = 0, b_hi = 0;
            double b_target = 0.0;
            const bool leg_ok = solveSingleLegBounds(bin, true, b_lo, b_hi, b_target) &&
                                validatePrice(b_target, req.mid, req.upper_limit, req.lower_limit);
            cancelLevelOrdersUnlocked(ctx, _ob_bid_level, CancelReason::MANUAL, now);
            if (leg_ok && _ob_bid_level.order_ids.empty()) {
                const auto ids = orderApiCall([&] { return ctx->stra_buy(_cfg.code.c_str(), b_target, q_ob); });
                for (uint32_t id : ids) {
                    if (registerPlacedOrderUnlocked(id, _ob_bid_level, 0, true, b_target, q_ob, req.mid, now,
                                                    OrderLevelInfo::KIND_B2_LEVEL)) {
                        ++placed;
                        if (_perf)
                            _perf->recordQuotePlaced();
                    }
                }
            }
        }

        // ---- 卖腿独立准入 (与买腿互不牵制: 一腿停不影响另一腿挂出) ----
        if (!ask_leg_keep) {
            long long a_lo = 0, a_hi = 0;
            double a_target = 0.0;
            const bool leg_ok = solveSingleLegBounds(bin, false, a_lo, a_hi, a_target) &&
                                validatePrice(a_target, req.mid, req.upper_limit, req.lower_limit);
            cancelLevelOrdersUnlocked(ctx, _ob_ask_level, CancelReason::MANUAL, now);
            if (leg_ok && _ob_ask_level.order_ids.empty()) {
                const auto ids = orderApiCall([&] { return ctx->stra_sell(_cfg.code.c_str(), a_target, q_ob); });
                for (uint32_t id : ids) {
                    if (registerPlacedOrderUnlocked(id, _ob_ask_level, 0, false, a_target, q_ob, req.mid, now,
                                                    OrderLevelInfo::KIND_B2_LEVEL)) {
                        ++placed;
                        if (_perf)
                            _perf->recordQuotePlaced();
                    }
                }
            }
        }
    }

    // 可选 scout 插件 (默认关闭; B1/B2 主槽参考价取实时主价)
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
