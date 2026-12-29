/*!
 * \file RiskLiquidator.h
 * \brief P0-1 (v7.4): 统一强平/减仓执行原语
 *
 * CORE-12 (2026-12-23) 纯平仓化:
 *   - 减多仓 (position>0): submitExitLong (内部 stra_exit_long → closeLong SELL, WOT_CLOSE/WOT_CLOSETODAY)
 *   - 减空仓 (position<0): submitExitShort (内部 stra_exit_short → closeShort BUY, WOT_CLOSE/WOT_CLOSETODAY)
 *   - 绝不走带 AT_Open 反向开仓尾规则的 submitBuy/submitSell (stra_buy/stra_sell);
 *   - 价格只需对应有效盘口 (或回退有效 last/另一侧盘口), 不再因 last_price<=0 遗弃残腿;
 *   - 返回实际有效发出手数 (rate/STP/rejected/无 isValidLocalId 一律返回 0, 不谎报计划量);
 *   - 所有减仓量 clamp 到实际持仓且向下取整手, 不超卖不开反向仓。
 */
#pragma once

#include <string>
#include <cmath>
#include <algorithm>
#include <unordered_map>
#include "../../Includes/FasterDefs.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../WTSTools/WTSLogger.h"
#include "core/FutuPortfolio.h"
#include "order/OrderRouter.h"
#include "order/OrderIdUtils.h"
#include "core/ApplicationDeps.h"

namespace futu {

/// 查询品种是否 CM_CoverToday (SHFE/INE 等区分开平仓与平今平昨); commInfo 为空安全返回 false
inline bool riskIsCoverTodayCommodity(wtp::IUftStraCtx* ctx, const char* code)
{
    if (!ctx || !code)
        return false;
    wtp::WTSCommodityInfo* ci = ctx->stra_get_comminfo(code);
    return ci != nullptr && ci->getCoverMode() == wtp::CM_CoverToday;
}

/// \brief 统一减仓数量截断: 请求量 vs 实际可平量, 取较小值, 不超卖/不开反向仓
inline double clampReduceQty(double requested_qty, double actual_position)
{
    if (requested_qty <= 0.0 || std::abs(actual_position) < 0.01)
        return 0.0;
    return std::min(requested_qty, std::abs(actual_position));
}

class RiskLiquidator
{
public:
    void setDeps(const ApplicationDeps& deps)
    {
        _deps = deps;
        _deps.validate("RiskLiquidator");
    }

    /// 对手价 FAK 全组合强平 (HALT IRREVERSIBLE 场景): 逐合约按实际持仓纯平仓
    /// @return 实际有效发出的减仓手数 (被风控/路由拦截或无效 localid 不计)
    double forceFlatAll(wtp::IUftStraCtx* ctx, const char* reason)
    {
        if (!_deps.portfolio || !_deps.order_router || !ctx)
            return 0;
        double total = 0;
        for (const auto& c : _deps.portfolio->getAllContractsSnapshot())
        {
            if (std::abs(c.position) >= 1.0)
                total += reduceContract(ctx, c.code, std::abs(c.position), 1, reason);
        }
        return total;
    }

    /// 对手价纯平仓减 code 合约 qty 手 (position>0 平多用 submitExitLong, position<0 平空用 submitExitShort)
    /// @return 实际有效发出手数; rate_limited/self_trade_blocked/rejected/无有效 localid 均返回 0.0
    double reduceContract(wtp::IUftStraCtx* ctx, const std::string& code,
                          double qty, int flag, const char* reason)
    {
        if (!_deps.order_router || !_deps.portfolio || !ctx || !(qty > 0.0) || !std::isfinite(qty))
            return 0.0;
        ContractState cs_buf;
        const ContractState* cs = _deps.portfolio->getContractSnapshot(code, cs_buf) ? &cs_buf : nullptr;
        if (!cs || std::abs(cs->position) < 1.0)
            return 0.0;

        const bool close_long = (cs->position > 0); // 持多减多 = 卖平 (submitExitLong)
        const double bid = (std::isfinite(cs->bid1) && cs->bid1 > 0) ? cs->bid1 : 0.0;
        const double ask = (std::isfinite(cs->ask1) && cs->ask1 > 0) ? cs->ask1 : 0.0;
        const double last = (std::isfinite(cs->last_price) && cs->last_price > 0) ? cs->last_price : 0.0;
        // 定价盘口有效即可发单: last<=0 但对手价有效照发; 对手价缺失回退 last/另一侧, 全无效才 skip
        const double price = close_long
            ? (bid > 0 ? bid : (last > 0 ? last : ask))
            : (ask > 0 ? ask : (last > 0 ? last : bid));
        if (!(price > 0) || !std::isfinite(price)) {
            WTSLogger::warn("[LIQUIDATE] {} skip: no valid book/last price (bid={} ask={} last={}) ({})",
                            code, cs->bid1, cs->ask1, cs->last_price, reason ? reason : "");
            return 0.0;
        }

        // 统一截断 + 整数手向下取整, 不超卖不开反向仓
        const double exec_qty = std::floor(clampReduceQty(qty, cs->position));
        if (exec_qty < 1.0)
            return 0.0;

        // CoverToday: 无今/昨拆分缓存时先 isToday=false (WOT_CLOSE), 每次尝试后翻转 isToday
        // 交替尝试平今/平昨, 混合今昨仓可在持续收敛下全部平掉且绝不发 WOT_OPEN。
        const bool cover_today = riskIsCoverTodayCommodity(ctx, code.c_str());
        bool is_today = false;
        if (cover_today)
            is_today = _cover_today_prefer[code];

        OrderSubmitResult res = close_long
            ? _deps.order_router->submitExitLong(ctx, code.c_str(), price, exec_qty, is_today, Source::RISK_REDUCE, flag)
            : _deps.order_router->submitExitShort(ctx, code.c_str(), price, exec_qty, is_today, Source::RISK_REDUCE, flag);

        if (cover_today)
            _cover_today_prefer[code] = !is_today;

        if (res.rate_limited || res.self_trade_blocked || res.rejected ||
            futu::countValidDistinctLocalIds(res.localids) == 0) {
            WTSLogger::warn("[LIQUIDATE] {} close not sent (rate={} stp={} rej={} ids={} cooldown={}ms) ({})",
                            code, res.rate_limited, res.self_trade_blocked, res.rejected,
                            res.localids.size(), res.cooldown_ms, reason ? reason : "");
            return 0.0;
        }

        WTSLogger::error("[LIQUIDATE] {} {} x{:.0f} @ {:.1f} (isToday={}) ({})",
                         close_long ? "SELL_CLOSE(submitExitLong)" : "BUY_CLOSE(submitExitShort)",
                         code, exec_qty, price, is_today, reason ? reason : "");
        return exec_qty;
    }

private:
    ApplicationDeps _deps;
    std::unordered_map<std::string, bool> _cover_today_prefer; ///< CoverToday 平今/平昨交替游标
};

} // namespace futu
