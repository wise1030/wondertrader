/*!
 * \file FutuPortfolio.cpp
 * \brief Unified Portfolio Management Implementation
 *
 * Merged from: InventoryManager + FutuPortfolio
 * Performance optimized: O(1) contract lookup via hash map
 */
#include "FutuPortfolio.h"
#include "SpreadArbitrageManager.h" // B5: onOvershootDetected / hasActiveCloseIntent
#include "../Includes/WTSDataDef.hpp"
#include "../Share/TimeUtils.hpp"
#include "../WTSTools/WTSLogger.h"
#include <cmath>

namespace futu
{

FutuPortfolio::FutuPortfolio()
{
    RecursiveSpinGuard _g(_lock);
}

void FutuPortfolio::addContract(const std::string& code,
                                double multiplier,
                                double tickSize,
                                double hedgeRatio,
                                double maxPosition,
                                double contractMaxDelta,
                                double targetPosition)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    // O(1) check if contract already exists
    auto it = _code_to_state.find(code);
    if (it != _code_to_state.end()) {
        // Update existing contract
        ContractState& cs = _contracts[it->second];
        cs.multiplier = multiplier;
        cs.tick_size = tickSize;
        cs.hedge_ratio = hedgeRatio;
        cs.max_position = maxPosition;
        cs.contract_max_delta = contractMaxDelta;
        cs.target_position = targetPosition;
        return;
    }

    // Add new contract
    ContractState cs;
    cs.code = code;
    cs.multiplier = multiplier;
    cs.tick_size = tickSize;
    cs.hedge_ratio = hedgeRatio;
    cs.max_position = maxPosition;
    cs.contract_max_delta = contractMaxDelta; // 单合约 delta 软指标
    cs.target_position = targetPosition;
    _contracts.push_back(std::move(cs));

    // Update lookup map - store index (not pointer) to avoid dangling pointer on vector resize
    _code_to_state[code] = _contracts.size() - 1;

    // First contract becomes anchor by default
    if (_anchor_code.empty())
        _anchor_code = code;
}


void FutuPortfolio::onTick(const char* stdCode, wtp::WTSTickData* tick)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    if (!tick)
        return;

    // O(1) lookup
    ContractState* cs = getContract(stdCode);
    if (!cs)
        return;

    // M5: 当日无成交 tick 的 price()==0, 直接覆盖会把策略层刚写入的 mid 打回 0
    //     -> exposure() 对 last_price<=0 返回 0 -> 毛暴露硬风控静默失效。
    //     仅正价才写, 否则保留 markToMarket/上一有效值。
    if (tick->price() > 0)
        cs->last_price = tick->price();
    cs->bid1 = tick->bidprice(0);
    cs->ask1 = tick->askprice(0);
    cs->last_update = TimeUtils::getLocalTimeNow();

    // 12-06 U3.1: 昨收盘价缓存 (当日首有效 tick; PreClosePrice 全交易日不变,
    // 重启后首 tick 即恢复 → 无持久化锚; data 链: ParserCTP.cpp:335 → preclose())
    if (cs->preclose <= 0 && tick->preclose() > 0)
        cs->preclose = tick->preclose();
    // 2026-12-22: onTick 改写了 last_price/preclose 必须同步重算 daily_pnl,
    // 否则本行到 setShadowFromEngine 之间 daily_pnl 残留旧口径读数但 preclose 已就绪(绕过 H1c 降级门)。
    updateDailyPnL(stdCode);
}

void FutuPortfolio::markToMarket(const std::string& code, double lastPrice)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs)
        return;

    // H1b 修复(2026-12-07 复核): last_price 仅正价写入, 与 onTick 写入口径(:83)一致。
    // 此前无门 —— 上游传 0 会把有效 last_price 打回 0, updateDailyPnL 静默落入
    // 镜像口径(第三条静默退化路径, warn 条件同样不覆盖 last_price<=0)。
    if (lastPrice > 0)
        cs->last_price = lastPrice;
    // UnifiedNetBook：unrealized 由引擎 profit 权威更新，markToMarket 不再重算成本簿。
    updateDailyPnL(code);
}

void FutuPortfolio::updateDailyPnL(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs)
        return;

    // 12-06 U3.1: 昨收基准恒等式法 (用户裁定口径) ——
    //   day_pnl = (position×last_price − pos_bod×preclose)×multiplier + day_cashflow
    //   隔夜跳空归入新一日 (无日界漏损)、日内重启清零消除; unrealized/realized
    //   字段保持引擎镜像语义 (漂移检测用), 仅 daily_pnl 切换权威来源。
    //   anchor 不可得 → 退化镜像口径 (unrealized+realized, 现行为) + 一次性 warn。
    if (cs->close_basis_anchor_valid && cs->preclose > 0 && cs->last_price > 0)
    {
        cs->daily_pnl = (cs->position * cs->last_price - cs->pos_bod * cs->preclose) * cs->multiplier + cs->day_cashflow;
        return;
    }
    // H1a 修复(2026-12-07 复核): warn 条件补全 —— 原仅覆盖 !anchor_valid(pos_bod 未快照)分支,
    // anchor_valid=true 但 preclose 恒 0(行情通道未填 PreClose 字段)时静默退化且永不告警。
    // 两类缺失都属通道缺陷, 均须告警暴露 (一次性, 防刷屏)。
    if (cs->last_price > 0 && !cs->close_basis_missing_warned)
    {
        const bool anchor_missing = !cs->close_basis_anchor_valid;
        const bool preclose_missing = cs->close_basis_anchor_valid && cs->preclose <= 0;
        if (anchor_missing || preclose_missing)
        {
            cs->close_basis_missing_warned = true;
            WTSLogger::warn("Portfolio[{}] close-basis day anchor unavailable (preclose={} pos_bod_valid={}), "
                            "daily_pnl falls back to engine-mirror basis",
                            code,
                            cs->preclose,
                            cs->close_basis_anchor_valid);
        }
    }

    // daily_pnl = unrealized_pnl + realized_pnl (镜像退化口径)
    cs->daily_pnl = cs->unrealized_pnl + cs->realized_pnl;
}

void FutuPortfolio::resetDailyPnl()
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    for (auto& cs : _contracts) {
        // 12-06 U3.1: 昨收基准 — BOD 快照先取样 (此时 position 即交易日始持仓,
        // closeout 已于前日收市前完成), 现金流清零, preclose 等当日首有效 tick 缓存
        cs.pos_bod = cs.position;
        cs.day_cashflow = 0.0;
        cs.preclose = 0.0;
        cs.close_basis_anchor_valid = _pos_sync_done; // 持仓恢复中(false)时不可视为已快照, 待 reanchorPosBodAfterSync
        cs.close_basis_missing_warned = false;
        cs.realized_pnl = 0;
        cs.unrealized_pnl = 0;
        cs.daily_pnl = 0;
        cs.day_open_unrealized = 0;
        cs.day_unrealized_anchor_valid = false;
    }
}

// 12-06 U3.1: 昨收盘价缓存入口 —— tick 驱动 (onTick 首有效 tick) 与测试/外部
//   播种共用; 全交易日不变, 幂等 (仅未缓存时写入)。
void FutuPortfolio::seedDayAnchor(const std::string& code, double preclose)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs || !(preclose > 0))
        return;
    if (cs->preclose <= 0)
        cs->preclose = preclose;
}

void FutuPortfolio::markPositionRestorePending()
{
    RecursiveSpinGuard _g(_lock);
    _pos_sync_done = false;
    _pos_restore_pending = true;
    for (auto& cs : _contracts)
        cs.close_basis_anchor_valid = false;
}

void FutuPortfolio::reanchorPosBodAfterSync()
{
    RecursiveSpinGuard _g(_lock);
    _pos_sync_done = true;
    _pos_restore_pending = false;
    for (auto& cs : _contracts) {
        cs.pos_bod = cs.position;
        cs.close_basis_anchor_valid = true;
        cs.close_basis_missing_warned = false;
        updateDailyPnL(cs.code);
        WTSLogger::info("Portfolio[{}] pos_bod re-anchored after position sync: pos_bod={} last={} preclose={} daily_pnl={:.2f}",
                        cs.code, cs.pos_bod, cs.last_price, cs.preclose, cs.daily_pnl);
    }
}

void FutuPortfolio::onPositionUpdate(const char* stdCode, double newPos)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    // O(1) lookup
    ContractState* cs = getContract(stdCode);
    if (!cs)
        return;

    // 记录前一个position用于成交效果日志
    cs->prev_position = cs->position;
    cs->position = newPos;

    checkOvershootSignFlip(stdCode, cs->prev_position, newPos); // B5
}

void FutuPortfolio::updatePosition(const std::string& code, double position, double avgCost)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs)
        return;

    double prev = cs->position; // B5: 捕获前值 (本函数不维护 prev_position 字段)
    cs->position = position;

    checkOvershootSignFlip(code.c_str(), prev, position); // B5
}

void FutuPortfolio::onTradeFill(const std::string& code, bool is_long_side, int offset, double vol, double price)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs || vol <= 0)
        return;

    cs->prev_position = cs->position;

    // 12-06 U3.1: 今日买卖现金流累计 (恒等式法分量, 已含乘数)
    //   方向归一化与 FutuRuntimeOps::processTradeFill 同口径:
    //   is_buy = (is_long_side == isOpen): OPEN_LONG/CLOSE_SHORT=买, CLOSE_LONG/OPEN_SHORT=卖
    //   (position 随后由 setShadowFromEngine 镜像并触发 updateDailyPnL 收敛)
    const bool isOpen = (offset == 0);
    const bool is_buy = (is_long_side == isOpen);
    cs->day_cashflow += (is_buy ? -1.0 : 1.0) * vol * price * cs->multiplier;

    // UnifiedNetBook：成交后的净仓与 PnL 由 processTradeFill 从引擎 profit 镜像，
    // 本函数只保留 prev_position 供成交效果日志使用。
    (void)is_long_side;
    (void)offset;
    (void)vol;
    (void)price;
}

void FutuPortfolio::resyncPosition(const std::string& code, double engine_net)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContract(code);
    if (!cs)
        return;

    cs->prev_position = cs->position;
    cs->position = engine_net;
    checkOvershootSignFlip(code.c_str(), cs->prev_position, cs->position); // B5
    updateDailyPnL(code);
    // 引擎再同步意味着本地成本簿出现过偏差，保守标记 stale。
    cs->shadow_stale = true;
    WTSLogger::warn("Portfolio[{}] shadow cost basis stale after engine resync (engine_net={:.1f})",
                    code,
                    engine_net);
}

void FutuPortfolio::setShadowFromEngine(const std::string& code,
                                        double engine_net,
                                        double engine_realized,
                                        double engine_unrealized)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContract(code);
    if (!cs)
        return;

    cs->shadow_net = engine_net;
    cs->shadow_realized_pnl = engine_realized;

    if (!cs->day_unrealized_anchor_valid) {
        cs->day_open_unrealized = engine_unrealized;
        cs->day_unrealized_anchor_valid = true;
    }
    double day_unrealized = engine_unrealized - cs->day_open_unrealized;
    cs->shadow_unrealized_pnl = day_unrealized;

    // UnifiedNetBook 为唯一权威：canonical 字段直接镜像引擎 net/profit。
    double prev = cs->position;
    cs->position = engine_net;
    cs->realized_pnl = engine_realized;
    cs->unrealized_pnl = day_unrealized;
    checkOvershootSignFlip(code.c_str(), prev, engine_net);
    updateDailyPnL(code);
}

void FutuPortfolio::markShadowStale(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContract(code);
    if (cs) {
        cs->shadow_stale = true;
        _shadow_stale_total.fetch_add(1, std::memory_order_relaxed); // §20.9 批 4: KPI 计数
    }
}

void FutuPortfolio::clearShadowStale(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContract(code);
    if (cs)
        cs->shadow_stale = false;
}


// F-core C(2026-09-17): realized 滞后事件 —— 只计数。
//   机制: setShadowFromEngine() 每次成交都把引擎 realized 镜像为权威值, 而 FutuRuntimeOps 的
//   漂移判定只在 OPEN 成交时比较"上一次镜像值 vs 当前引擎值"; 上一笔是 CLOSE 时引擎 realized
//   在回报后一拍才更新 ⇒ 下一次 OPEN 必然检出差 (实测 100% realized_drift=true 且净仓无差,
//   09-17 达 92 次/日)。该差异属引擎口径滞后, 不代表成本基不可信, 故不置 shadow_stale、
//   不触发日亏熔断降级 (后者此前被这类事件常态化降级为 REVERSIBLE)。
void FutuPortfolio::noteRealizedLag(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContract(code);
    if (cs)
        ++cs->realized_lag_events;
    _realized_lag_total.fetch_add(1, std::memory_order_relaxed);
}

bool FutuPortfolio::hasStaleCostBasis() const
{
    RecursiveSpinGuard _g(_lock);
    for (const auto& c : _contracts) {
        if (c.shadow_stale)
            return true;
    }
    return false;
}

bool FutuPortfolio::hasInvalidCloseBasis() const
{
    RecursiveSpinGuard _g(_lock);
    if (_pos_restore_pending)
        return true; // 启动持仓恢复窗口: pos_bod 尚未按恢复后持仓重锚, 日亏基准不可信
    for (const auto& c : _contracts) {
        // pos_bod 已快照(anchor_valid) 但 preclose 缺失 = 通道未填 PreClose 字段(通道缺陷)。
        // 2026-12-22: 去掉 last_price>0 门 —— 镜像日亏在首个有效价到达前即可由 position
        // sync 就绪, 该盲区曾让失真日亏绕过 H1c 降级(12-21 09:31:08 重启后毫秒级再熔实证)。
        if (c.close_basis_anchor_valid && c.preclose <= 0)
            return true;
    }
    return false;
}

bool FutuPortfolio::hasMissingCloseBasisWithPrice() const
{
    RecursiveSpinGuard _g(_lock);
    for (const auto& c : _contracts) {
        if (c.close_basis_anchor_valid && c.preclose <= 0 && c.last_price > 0)
            return true;
    }
    return false;
}

double FutuPortfolio::getShadowNet(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    const ContractState* cs = getContract(code);
    return cs ? cs->shadow_net : 0.0;
}

double FutuPortfolio::getShadowRealizedPnl(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    const ContractState* cs = getContract(code);
    return cs ? cs->shadow_realized_pnl : 0.0;
}


void FutuPortfolio::checkOvershootSignFlip(const char* code, double prev, double now)
{
    RecursiveSpinGuard _g(_lock);
    if (!_arb_manager)
        return;
    if (prev == 0.0 || prev * now >= 0.0)
        return; // 未翻转 (含从零建仓/回到零)
    if (_arb_manager->hasActiveCloseIntent(code)) {
        WTSLogger::error("Portfolio[{}] OVERSHOOT sign-flip: {:.1f} -> {:.1f} during arb close", code, prev, now);
        _arb_manager->onOvershootDetected(code);
    }
}

//==========================================================================
// Position Reduction


void FutuPortfolio::smoothUpdateHedgeRatio(const std::string& code, double beta, long sample_count)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContract(code);
    if (!cs)
        return;
    if (!cs->hedge_ratio_initialized && cs->last_price > 0 && std::isfinite(beta) && beta > 0) {
        cs->hedge_ratio = beta;
        cs->hedge_ratio_initialized = true;
    } else {
        bool should_update = (sample_count >= 100);
        if (should_update && cs->hedge_ratio > 0) {
            double change_ratio = std::abs(beta - cs->hedge_ratio) / cs->hedge_ratio;
            if (change_ratio > 0.2) {
                beta = cs->hedge_ratio * (1.0 + (beta > cs->hedge_ratio ? 0.2 : -0.2));
            }
        }
        if (should_update && std::isfinite(beta) && beta > 0) {
            cs->hedge_ratio = beta;
        }
    }
    // 沿用旧语义: 不置聚合脏标 (原裸指针直写不置脏, 最晚下一 tick onTick 置脏收敛)
}

} // namespace futu
