/*!
 * \file FutuPortfolio.cpp
 * \brief Unified Portfolio Management Implementation
 *
 * Merged from: InventoryManager + FutuPortfolio
 * Performance optimized: O(1) contract lookup via hash map
 * P-4 (2026-12-23): 公开方法入口只加一次 _lock, 内部全部走 ...Locked 助手;
 *                   字段赋值顺序、浮点公式与中间时序逐字保持。
 */
#include "core/FutuPortfolio.h"
#include "arb/SpreadArbitrageManager.h" // B5: onOvershootDetected / hasActiveCloseIntent
#include "infra/FutuTime.h"
#include "../../Includes/WTSDataDef.hpp"
#include "../../Share/TimeUtils.hpp"
#include "../../WTSTools/WTSLogger.h"
#include <cmath>
#include <ctime>

namespace futu
{

FutuPortfolio::FutuPortfolio()
{
    RecursiveSpinGuard _g(_lock);
}

uint32_t FutuPortfolio::localWallDateYmd()
{
    const std::time_t sec = static_cast<std::time_t>(wallNowMs() / 1000ULL);
    std::tm tmv{};
    if (localtime_r(&sec, &tmv) == nullptr)
        return 0;
    return static_cast<uint32_t>((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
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

    // O(1) lookup (const char* 路径不构造临时 std::string)
    ContractState* cs = getContractCStringLocked(stdCode);
    if (!cs)
        return;

    // M5: 当日无成交 tick 的 price()==0, 直接覆盖会把策略层刚写入的 mid 打回 0
    //     -> 保留 markToMarket/上一有效值。仅正价才写, 与原时序一致。
    if (tick->price() > 0)
        cs->last_price = tick->price();

    // §6.5-5 脏盘口守卫 (3131 幽灵买一 vs last=3392, 偏低 7.68%):
    //   1) 拒绝非正价/NaN 单边覆盖有效盘口, 拒绝 bid>ask 倒挂;
    //   2) 相对参考价 (本 tick 有效 last 优先, 否则上一有效 last_price) 偏离 >5%
    //      的单边视为脏盘口丢弃, 保留上一有效盘口并限频 WARN。
    //   注: 真正的大幅跳空 tick 其 last 同步跳变, ref 跟随新 last 故不误杀真实跳空;
    //       单靠 20% 阈值抓不住 7.7%, 此处收紧至 5%, 且 closeout 另有 max_slip_ticks 地板兜底。
    const double tb = tick->bidprice(0);
    const double ta = tick->askprice(0);
    const double tick_last = tick->price();
    const double ref = (tick_last > 0 && std::isfinite(tick_last))
                           ? tick_last
                           : cs->last_price;
    auto book_side_valid = [ref](double p) -> bool {
        if (!(p > 0) || !std::isfinite(p))
            return false;
        if (ref > 0 && std::isfinite(ref) && std::abs(p - ref) / ref > 0.05)
            return false;
        return true;
    };
    bool b_ok = book_side_valid(tb);
    bool a_ok = book_side_valid(ta);
    if (b_ok && a_ok && tb > ta) {
        b_ok = false;
        a_ok = false; // 双边交叉异常: 不采用任一侧脏价
    }

    bool dirty_rejected = false;
    double new_b = cs->bid1;
    double new_a = cs->ask1;
    if (b_ok && a_ok) {
        new_b = tb;
        new_a = ta;
    } else if (b_ok && !a_ok && (cs->ask1 <= 0 || tb <= cs->ask1)) {
        new_b = tb;
        dirty_rejected = true;
    } else if (a_ok && !b_ok && (cs->bid1 <= 0 || ta >= cs->bid1)) {
        new_a = ta;
        dirty_rejected = true;
    } else {
        // 两侧均未通过或交叉: 检查是否原本就有脏报价被拒绝
        dirty_rejected = (tb > 0 || ta > 0);
    }

    if (dirty_rejected) {
        const uint64_t now_steady = steadyNowMs();
        uint64_t& last_warn = _last_dirty_book_warn_ms[cs->code];
        if (last_warn == 0 || now_steady < last_warn || now_steady - last_warn >= 5000) {
            last_warn = now_steady;
            WTSLogger::warn("Portfolio[{}] dirty book filtered: tick bid={} ask={} last={} ref={} -> keep bid={} ask={}",
                            cs->code, tb, ta, tick_last, ref, new_b, new_a);
        }
    }
    cs->bid1 = new_b;
    cs->ask1 = new_a;
    cs->last_update = TimeUtils::getLocalTimeNow();

    // 12-06 U3.1: 昨收盘价缓存 (当日首有效 tick; PreClosePrice 全交易日不变,
    // 重启后首 tick 即恢复 → 无持久化锚; data 链: ParserCTP.cpp:335 → preclose())
    if (cs->preclose <= 0 && tick->preclose() > 0)
        cs->preclose = tick->preclose();
    // 2026-12-22: onTick 改写了 last_price/preclose 必须同步重算 daily_pnl (P-4: 锁内直算不重入锁)
    updateDailyPnLForStateLocked(*cs);
}

void FutuPortfolio::markToMarket(const std::string& code, double lastPrice)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractLocked(code);
    if (!cs)
        return;

    // H1b 修复(2026-12-07 复核): last_price 仅正价写入, 与 onTick 写入口径一致。
    // UnifiedNetBook：unrealized 由引擎 profit 权威更新，markToMarket 不再重算成本簿。
    if (lastPrice > 0)
        cs->last_price = lastPrice;
    updateDailyPnLForStateLocked(*cs);
}

void FutuPortfolio::updateDailyPnL(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    updateDailyPnLLocked(code);
}

void FutuPortfolio::updateDailyPnLLocked(const std::string& code)
{
    ContractState* cs = getContractLocked(code);
    if (!cs)
        return;
    updateDailyPnLForStateLocked(*cs);
}

void FutuPortfolio::updateDailyPnLForStateLocked(ContractState& cs)
{
    markAggregatesDirty(); // F4

    // 12-06 U3.1: 昨收基准恒等式法 (用户裁定口径) ——
    //   day_pnl = (position×last_price − pos_bod×preclose)×multiplier + day_cashflow
    if (cs.close_basis_anchor_valid && cs.preclose > 0 && cs.last_price > 0)
    {
        cs.daily_pnl = (cs.position * cs.last_price - cs.pos_bod * cs.preclose) * cs.multiplier + cs.day_cashflow;
        return;
    }
    // H1a 修复(2026-12-07 复核): warn 条件补全 —— 两类缺失都属通道缺陷, 均须告警暴露 (一次性, 防刷屏)。
    if (cs.last_price > 0 && !cs.close_basis_missing_warned)
    {
        const bool anchor_missing = !cs.close_basis_anchor_valid;
        const bool preclose_missing = cs.close_basis_anchor_valid && cs.preclose <= 0;
        if (anchor_missing || preclose_missing)
        {
            cs.close_basis_missing_warned = true;
            WTSLogger::warn("Portfolio[{}] close-basis day anchor unavailable (preclose={} pos_bod_valid={}), "
                            "daily_pnl falls back to engine-mirror basis",
                            cs.code,
                            cs.preclose,
                            cs.close_basis_anchor_valid);
        }
    }

    // daily_pnl = unrealized_pnl + realized_pnl (镜像退化口径)
    cs.daily_pnl = cs.unrealized_pnl + cs.realized_pnl;
}

void FutuPortfolio::resetDailyPnl()
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    for (auto& cs : _contracts) {
        // 12-06 U3.1: 昨收基准 — BOD 快照先取样; 注意此处不置 _last_bod_reanchor_tdate,
        // 因为实盘 session_begin 早于 membin 持仓恢复, 真正首次有效锚由 reanchorPosBodAfterSync 完成。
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

// 12-06 U3.1: 昨收盘价缓存入口 —— 幂等, 仅未缓存时写
void FutuPortfolio::seedDayAnchor(const std::string& code, double preclose)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractLocked(code);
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
    reanchorPosBodAfterSync(localWallDateYmd());
}

void FutuPortfolio::reanchorPosBodAfterSync(uint32_t tdate)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty();
    _pos_sync_done = true;
    _pos_restore_pending = false;

    // B4-01: 每个交易日只在首次重锚时改写 pos_bod; 盘中重连二次调用保留原 pos_bod
    // 与累计 day_cashflow 不变, 仅恢复 anchor_valid 并按恒等式重算 daily_pnl。
    const bool first_reanchor_today = (tdate != 0 && _last_bod_reanchor_tdate != tdate);
    for (auto& cs : _contracts) {
        if (first_reanchor_today) {
            cs.pos_bod = cs.position;
            cs.close_basis_missing_warned = false;
        }
        cs.close_basis_anchor_valid = true;
        updateDailyPnLForStateLocked(cs);
        if (first_reanchor_today) {
            WTSLogger::info("Portfolio[{}] pos_bod re-anchored after position sync: pos_bod={} last={} preclose={} daily_pnl={:.2f}",
                            cs.code, cs.pos_bod, cs.last_price, cs.preclose, cs.daily_pnl);
        } else {
            WTSLogger::info("Portfolio[{}] intraday re-sync: keep existing pos_bod={} (idempotent), daily_pnl={:.2f}",
                            cs.code, cs.pos_bod, cs.daily_pnl);
        }
    }
    if (first_reanchor_today)
        _last_bod_reanchor_tdate = tdate;
}

void FutuPortfolio::onPositionUpdate(const char* stdCode, double newPos)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractCStringLocked(stdCode);
    if (!cs)
        return;

    // 记录前一个position用于成交效果日志
    const double prev_pos = cs->position;
    cs->prev_position = prev_pos;
    cs->position = newPos;

    checkOvershootSignFlipLocked(stdCode, cs->prev_position, newPos); // B5

    // B4-01: position 变化同步收缩/重算 unrealized_pnl 并立即刷新 daily_pnl,
    // 不留旧仓规模残值 (引擎下次 setShadowFromEngine 会再以权威 profit 覆盖 unrealized)。
    if (prev_pos != 0.0 && newPos * prev_pos > 0.0)
        cs->unrealized_pnl = cs->unrealized_pnl * (newPos / prev_pos);
    else
        cs->unrealized_pnl = 0.0;
    updateDailyPnLForStateLocked(*cs);
}

void FutuPortfolio::updatePosition(const std::string& code, double position, double avgCost)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractLocked(code);
    if (!cs)
        return;

    double prev = cs->position; // B5: 捕获前值 (本函数不维护 prev_position 字段)
    cs->position = position;

    checkOvershootSignFlipLocked(code.c_str(), prev, position); // B5
}

void FutuPortfolio::onTradeFill(const std::string& code, bool is_long_side, int offset, double vol, double price)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractLocked(code);
    if (!cs || vol <= 0)
        return;

    cs->prev_position = cs->position;

    // 12-06 U3.1: 今日买卖现金流累计 (恒等式法分量, 已含乘数)
    //   is_buy = (is_long_side == isOpen): OPEN_LONG/CLOSE_SHORT=买, CLOSE_LONG/OPEN_SHORT=卖
    const bool isOpen = (offset == 0);
    const bool is_buy = (is_long_side == isOpen);
    cs->day_cashflow += (is_buy ? -1.0 : 1.0) * vol * price * cs->multiplier;

    // 本函数只累计现金流与 prev_position, 净仓与 PnL 由 processTradeFill 的 setShadowFromEngine 镜像收敛。
}

void FutuPortfolio::resyncPosition(const std::string& code, double engine_net)
{
    RecursiveSpinGuard _g(_lock);
    markAggregatesDirty(); // F4
    ContractState* cs = getContractLocked(code);
    if (!cs)
        return;

    cs->prev_position = cs->position;
    cs->position = engine_net;
    checkOvershootSignFlipLocked(code.c_str(), cs->prev_position, cs->position); // B5
    updateDailyPnLForStateLocked(*cs);
    // 引擎再同步意味着本地成本簿出现过偏差，保守标记 stale (仅完整重同步确认后才 resolveShadowStale)。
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
    markAggregatesDirty();
    ContractState* cs = getContractLocked(code);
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
    checkOvershootSignFlipLocked(code.c_str(), prev, engine_net);
    updateDailyPnLForStateLocked(*cs);
}

void FutuPortfolio::markShadowStale(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContractLocked(code);
    if (cs) {
        cs->shadow_stale = true;
        _shadow_stale_total.fetch_add(1, std::memory_order_relaxed); // §20.9 批 4: KPI 计数
    }
}

void FutuPortfolio::resolveShadowStale(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContractLocked(code);
    if (cs)
        cs->shadow_stale = false;
}

void FutuPortfolio::clearShadowStale(const std::string& code)
{
    // 兼容保留旧符号; S Wave 2 把 FutuRuntimeOps.cpp:166 普通成交分支的无条件调用移除,
    // 仅在完整重同步确认处改调 resolveShadowStale。
    resolveShadowStale(code);
}


// F-core C(2026-09-17): realized 滞后事件 —— 只计数。
void FutuPortfolio::noteRealizedLag(const std::string& code)
{
    RecursiveSpinGuard _g(_lock);
    ContractState* cs = getContractLocked(code);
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
    if (_pos_restore_pending || !_pos_sync_done)
        return true; // 启动持仓恢复窗口: pos_bod 尚未按恢复后持仓重锚, 日亏基准不可信
    for (const auto& c : _contracts) {
        // B4-01: 非 pending 下锚显式失效 (!close_basis_anchor_valid) 也保守视为无效;
        // pos_bod 已快照(anchor_valid) 但 preclose<=0 保持 H1c 既有判定。
        if (!c.close_basis_anchor_valid)
            return true;
        if (c.preclose <= 0)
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
    const ContractState* cs = getContractLocked(code);
    return cs ? cs->shadow_net : 0.0;
}

double FutuPortfolio::getShadowRealizedPnl(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    const ContractState* cs = getContractLocked(code);
    return cs ? cs->shadow_realized_pnl : 0.0;
}


void FutuPortfolio::checkOvershootSignFlipLocked(const char* code, double prev, double now)
{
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
    ContractState* cs = getContractLocked(code);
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
