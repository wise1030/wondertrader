/*!
 * \file QuotePolicyChain.h
 * \brief 5A-2 (v7.5): 报价决策链模块化
 *
 * processQuoting 内联的 8 个决策阶段中, GLFT 之后的 6 个调整阶段抽为
 * 策略对象链 (执行顺序与旧实现严格一致):
 *
 *   GLFT → RiskWiden → ArbCloseSync → Toxicity → LimitPrice → ColdStart
 *        → FillRetreat → 缓存+发布
 *
 * A4(2026-08-24②) 边界声明:
 *   - 本链混合了【风控响应】(RiskWiden/Toxicity/LimitPrice) 与【业务调整】
 *     (ArbCloseSync/ColdStart/FillRetreat), 边界由 chain.run 的固定顺序维护,
 *     非类型系统强制 —— 新增策略对象必须评估对既有顺序依赖的影响。
 *   - 已知同 tick 覆盖顺序依赖: RiskWiden.tickSoft 无条件重算会覆盖本 tick
 *     更早写入的 hard 闩锁; 因 hard 闩锁(onHardWiden, 由 RiskCoordinator 在
 *     tickSoft 之后调用)总是后写, 旧语义得以保留 —— run() 不得重排前两阶段。
 *
 * 等价性关键:
 *   - RiskWidenPolicy._mult 保留旧 _risk_spread_mult 全部写入语义
 *     (soft 每 tick 无条件覆盖 / hard max 闩锁 / 恢复清零);
 *   - V10-R10: ToxicityPolicy 已删除 — 毒性响应统一为"检测即双边暂停"
 *     (StrategyCoordinator TOXICITY 相位单点属主, 见 AGENTS.md 该方案条目);
 *   - 阈值/舍入 (L1×1.2 L2×1.5, 涨跌停 20/10/0.5 ticks, floor/ceil
 *     tick 对齐) 逐行搬迁。
 */
#pragma once

#include <string>
#include <cstdint>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <unordered_map>
#include "../WTSTools/WTSLogger.h"
#include "SpreadOptimizer.h"
#include "ToxicFlowDetector.h"
#include "SpreadArbitrageManager.h"
#include "SelfTradeCalibrator.h"

namespace futu
{

/// 链上传递的可变报价决策
struct QuoteState
{
    double skew = 0.0;
    double spread_mult = 1.0;
    double l0_bid = 0.0;
    double l0_ask = 0.0;
    bool allow_bid = true;
    bool allow_ask = true;
};

/// 决策输入 (processQuoting 每 tick 构建)
struct QuotePolicyContext
{
    std::string code;
    double mid = 0.0;
    double tick_size = 0.0;
    double upper_limit = 0.0;
    double lower_limit = 0.0;
    double last_price = 0.0; ///< 最新成交价 (L0 触板判定, 0=无成交)
    uint64_t timestamp = 0;
    bool cold_start = false;

    // 服务依赖 (可空)
    const SpreadOptimizer* spread_opt = nullptr; ///< ColdStart 取参数
    SpreadArbitrageManager* arb_manager = nullptr;
    SelfTradeCalibrator* calibrator = nullptr;
};

class IQuotePolicy
{
public:
    virtual ~IQuotePolicy() = default;
    virtual void apply(const QuotePolicyContext& ctx, QuoteState& st) = 0;
};

//==============================================================================
// 1. RiskWidenPolicy — 软风控 WIDEN_SPREAD 倍数
//    写入语义与旧 _risk_spread_mult 完全一致:
//      tickSoft:   qphase != RISK_HALTED 时每 tick 重算并【覆盖】(无状态化,
//                  util 回落即回 1.0; 注意会覆盖同 tick 之前的 hard 闩锁,
//                  但 hard 闩锁在 soft 之后写入, 旧语义得以保留)
//      onHardWiden: violations WIDEN_SPREAD 分支, max 闩锁
//      reset:      恢复路径 (canRecover 恢复 / onExternalResumeFromRisk)
//==============================================================================
class RiskWidenPolicy : public IQuotePolicy
{
public:
    // v7.6: _mult 原子化 — tickSoft/onHardWiden 在 MdSpi (checkRisk),
    //       reset 在 TdSpi (onExternalResumeFromRisk), apply 读在 MdSpi
    void tickSoft(double cur_util, double l1, double l2, bool risk_halted)
    {
        if (risk_halted)
            return;
        double target = (cur_util >= l2) ? 1.5 : (cur_util >= l1) ? 1.2 : 1.0;
        double old = _mult.load(std::memory_order_acquire);
        if (target != old) {
            WTSLogger::debug(
                "[RISK] soft WIDEN_SPREAD stateless: spread_mult {:.1f}->{:.1f} (util={:.2f})", old, target, cur_util);
            _mult.store(target, std::memory_order_release);
        }
    }

    void onHardWiden(double cur_util, double l2)
    {
        double target_mult = (cur_util >= l2) ? 1.5 : 1.2; // R2.5: L2→×1.5, L1→×1.2
        // max 闩锁的 CAS 形式 (并发 reset 下不丢失"至少 target"语义)
        double old = _mult.load(std::memory_order_acquire);
        while (target_mult > old &&
               !_mult.compare_exchange_weak(old, target_mult, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        WTSLogger::warn("[RISK] WIDEN_SPREAD: spread_mult={:.1f} (util={:.2f}, L{})",
                        _mult.load(std::memory_order_acquire),
                        cur_util,
                        cur_util >= l2 ? 2 : 1);
    }

    void reset() { _mult.store(1.0, std::memory_order_release); }
    double multiplier() const { return _mult.load(std::memory_order_acquire); }

    void apply(const QuotePolicyContext& ctx, QuoteState& st) override
    {
        double mult = _mult.load(std::memory_order_acquire);
        st.spread_mult *= mult;

        // v7.8 链路修复: FutuQuoter::computeQuotePrices 不消费 spread_mult
        // (见 FutuQuoter.cpp "(void)spread_mult" — spread 由上游 l0_bid/l0_ask 承载),
        // 仅写 st.spread_mult 是死写, WIDEN_SPREAD 从未真正生效.
        // 在此绕 l0 中心对称拉宽: 中心已含 fair_value(alpha)+skew 偏移,
        // 拉宽只扩大宽度, 不改变 skew 方向语义.
        if (mult > 1.0 && ctx.tick_size > 0 && st.l0_ask > st.l0_bid) {
            double center = (st.l0_bid + st.l0_ask) * 0.5;
            double half_width = (st.l0_ask - st.l0_bid) * 0.5 * mult;
            st.l0_bid = std::floor((center - half_width) / ctx.tick_size) * ctx.tick_size;
            st.l0_ask = std::ceil((center + half_width) / ctx.tick_size) * ctx.tick_size;
        }
    }

private:
    std::atomic<double> _mult{1.0};
};

//==============================================================================
// 2. ArbCloseSyncPolicy — B2: ARB 平仓协同抑制
//    arb 卖 leg → 抑制 MM bid; arb 买 leg → 抑制 MM ask。
//    含 B6 MarketMakingEnhancer 观测模式 (|agg_z|>0.1 时 debug 日志, 不注入)。
//==============================================================================
class ArbCloseSyncPolicy : public IQuotePolicy
{
public:
    /// v7.7 性能#3: B6 观测模式开关 (默认 false; 观测期置 true)
    static inline std::atomic<bool> s_observe_enhancer{false};

    void apply(const QuotePolicyContext& ctx, QuoteState& st) override
    {
        if (!ctx.arb_manager)
            return;

        int arb_close_dir = ctx.arb_manager->getArbCloseDirection(ctx.code);
        // P-8 日志边沿: 持续非零方向只在值变化边沿打一次 (成员 per-code 记录, 不用函数 static 防跨策略/
        // 跨合约串扰; 每次更新 lastDir 保证 1→0→1 再次进入时重新报边沿)。allow_* 抑制赋值完全不变。
        int& lastDir = _last_arb_close_dir_by_code[ctx.code];
        const bool dirEdge = (arb_close_dir != lastDir);
        lastDir = arb_close_dir;

        if (arb_close_dir == SpreadArbitrageManager::kArbCloseConflict) {
            // V8-A13: 1:N 场景多个活跃 intent 方向冲突 — 单侧抑制依据不可靠, 双侧抑制
            st.allow_bid = false;
            st.allow_ask = false;
            if (dirEdge)
                WTSLogger::debug("[ARB-SYNC] {} conflicting arb close intents (1:N), suppress MM both sides", ctx.code);
        } else if (arb_close_dir > 0) {
            st.allow_ask = false;
            if (dirEdge)
                WTSLogger::debug("[ARB-SYNC] {} arb buying leg, suppress MM ask", ctx.code);
        } else if (arb_close_dir < 0) {
            st.allow_bid = false;
            if (dirEdge)
                WTSLogger::debug("[ARB-SYNC] {} arb selling leg, suppress MM bid", ctx.code);
        }

        // B6: MarketMakingEnhancer 观测模式 — 计算 adjustment 但暂不注入 skew.
        // v7.7 性能#3: 运行期开关 (默认关) — 开启前每 tick 无条件算
        //   agg_z+adjustment 仅打 debug, 纯浪费 CPU。
        if (!s_observe_enhancer.load(std::memory_order_relaxed))
            return;
        double agg_z = ctx.arb_manager->getAggregateZscore(ctx.code);
        if (std::abs(agg_z) > 0.1) {
            auto adj = ctx.arb_manager->getQuotingAdjustmentForLeg(ctx.code, ctx.timestamp);
            if (adj.confidence > 0.0) {
                WTSLogger::debug(
                    "[ARB-ENH] {} agg_z={:.2f} adj[bid={:.3f},ask={:.3f},mult={:.2f},supB={},supA={}] (observe-only)",
                    ctx.code,
                    agg_z,
                    adj.bid_skew_adjustment,
                    adj.ask_skew_adjustment,
                    adj.spread_multiplier,
                    adj.suppress_bid,
                    adj.suppress_ask);
            }
        }
    }

private:
    // 每个 QuotePolicyChain 实例自持的 per-code 上次方向 (抑制日志跳变用, 不影响报价数值)
    std::unordered_map<std::string, int> _last_arb_close_dir_by_code;
};

//==============================================================================
// 3. (V10-R10 已删除) ToxicityPolicy — 毒性响应统一为"检测即双边暂停"
//    由 StrategyCoordinator 的 TOXICITY 相位承担 (canQuote()=false + 边沿 cancelAll),
//    单边抑制/方向判定/链内冷却全部移除, 恢复保持期由协调器 resume-hold 承担。
//==============================================================================

//==============================================================================
// 4. LimitPricePolicy — 涨跌停保护 (P0-2)
//    L0: 交易价触板 → 全停 (义务报价豁免, 含 force_obligation)
//    L1: 距涨跌停 <= 20 ticks → 加宽 spread 2x
//    L2: 距涨跌停 <= 10 ticks → block 加仓侧
//    L3: 锁板(mid ≈ 涨跌停) → 双边暂停
//==============================================================================
class LimitPricePolicy : public IQuotePolicy
{
public:
    void apply(const QuotePolicyContext& ctx, QuoteState& st) override
    {
        if (!(ctx.upper_limit > 0 && ctx.lower_limit > 0 && ctx.tick_size > 0))
            return;

        // 每合约一个紧凑 flags struct: 替代 4 个 unordered_set 的 insert/erase 哈希与结点分配。
        // 布尔读写与 set insert().second / erase()>0 的触发条件逐分支完全等价 (含早退路径不清 L2/L3 标志),
        // 仅用于日志去重, 绝不参与 allow_*/spread_mult 赋值。
        LimitEdgeFlags& flags = _edge_flags[ctx.code];

        // L0: 交易价触板 → 全停 (交易所义务豁免口径: 最新价触板即豁免, 不等锁板)
        if (ctx.last_price > 0 && std::isfinite(ctx.last_price)) {
            if (ctx.last_price >= ctx.upper_limit) {
                st.allow_bid = false;
                st.allow_ask = false;
                if (!flags.touch) {
                    flags.touch = true;
                    WTSLogger::error("[LIMIT-TOUCH] {} last={} touches UPPER {}, STOP all quotes",
                                     ctx.code, ctx.last_price, ctx.upper_limit);
                }
                return;
            }
            if (ctx.last_price <= ctx.lower_limit) {
                st.allow_bid = false;
                st.allow_ask = false;
                if (!flags.touch) {
                    flags.touch = true;
                    WTSLogger::error("[LIMIT-TOUCH] {} last={} touches LOWER {}, STOP all quotes",
                                     ctx.code, ctx.last_price, ctx.lower_limit);
                }
                return;
            }
        }
        if (flags.touch) {
            flags.touch = false;
            WTSLogger::info("[LIMIT-TOUCH] {} last={} off limit, resume quoting", ctx.code, ctx.last_price);
        }

        // 12-06 U2-5: mid<=0 (空盘口/脏 tick) 守卫 —— 注意在 L2/L3 之前早退, 不清 L2/L3 标志 (与原一致)
        if (!(ctx.mid > 0))
            return;

        double dist_upper = (ctx.upper_limit - ctx.mid) / ctx.tick_size;
        double dist_lower = (ctx.mid - ctx.lower_limit) / ctx.tick_size;

        // L1: 距涨跌停 <= 20 ticks, 加宽 spread
        if (dist_upper <= 20.0 || dist_lower <= 20.0) {
            st.spread_mult *= 2.0;

            // v7.8 链路修复 (与 RiskWidenPolicy 同类): spread_mult 死写 -> l0 实际拉宽
            if (ctx.tick_size > 0 && st.l0_ask > st.l0_bid) {
                double center = (st.l0_bid + st.l0_ask) * 0.5;
                double half_width = (st.l0_ask - st.l0_bid); // * 0.5 * 2.0
                st.l0_bid = std::floor((center - half_width) / ctx.tick_size) * ctx.tick_size;
                st.l0_ask = std::ceil((center + half_width) / ctx.tick_size) * ctx.tick_size;
            }
        }

        // L2: 距涨停 <= 10 ticks → block 买单(避免吃到涨停)
        if (dist_upper <= 10.0) {
            st.allow_bid = false;
            if (!flags.l2_bid) {
                flags.l2_bid = true;
                WTSLogger::warn("[LIMIT] {} near UPPER ({} ticks), block bid", ctx.code, (int)dist_upper);
            }
        } else if (flags.l2_bid) {
            flags.l2_bid = false;
            WTSLogger::info("[LIMIT] {} off UPPER proximity, resume bid", ctx.code);
        }
        // L2: 距跌停 <= 10 ticks → block 卖单
        if (dist_lower <= 10.0) {
            st.allow_ask = false;
            if (!flags.l2_ask) {
                flags.l2_ask = true;
                WTSLogger::warn("[LIMIT] {} near LOWER ({} ticks), block ask", ctx.code, (int)dist_lower);
            }
        } else if (flags.l2_ask) {
            flags.l2_ask = false;
            WTSLogger::info("[LIMIT] {} off LOWER proximity, resume ask", ctx.code);
        }

        // L3: 锁板 → 双边暂停
        if (dist_upper <= 0.5 || dist_lower <= 0.5) {
            st.allow_bid = false;
            st.allow_ask = false;
            if (!flags.l3) {
                flags.l3 = true;
                WTSLogger::error("[LIMIT] {} LOCKED at limit, PAUSE all quotes", ctx.code);
            }
        } else if (flags.l3) {
            flags.l3 = false;
            WTSLogger::info("[LIMIT] {} off LOCKED state, resume quoting", ctx.code);
        }
    }

private:
    struct LimitEdgeFlags
    {
        bool touch = false;
        bool l2_bid = false;
        bool l2_ask = false;
        bool l3 = false;
    };
    std::unordered_map<std::string, LimitEdgeFlags> _edge_flags;
};

//==============================================================================
// 5. ColdStartPolicy — 冷启动保护: 信号源未热身时 maxSpreadMult 保守报价
//==============================================================================
class ColdStartPolicy : public IQuotePolicy
{
public:
    void apply(const QuotePolicyContext& ctx, QuoteState& st) override
    {
        if (!ctx.cold_start || !ctx.spread_opt || !(ctx.tick_size > 0.0) || !std::isfinite(ctx.tick_size))
            return;

        const GLFTParams params = ctx.spread_opt->getParams();
        const double max_mult = params.max_spread_mult;
        if (!(max_mult > 0.0) || !std::isfinite(max_mult))
            return;

        // B4-05: 不再用 ctx.mid 重算 l0 覆盖前序 RiskWiden/LimitPrice 拉宽与 l0 中已含的 alpha 偏移。
        // 保留 spread_mult 提升至 max_mult 的原字段语义; 价格上在当前 l0_bid/l0_ask 基础上只向外拉宽:
        //   最小目标全宽 = max(2*tick, 原冷启动全宽参数 base_spread*max_mult*tick), 中心取当前 (l0_bid+l0_ask)/2。
        if (st.spread_mult < max_mult)
            st.spread_mult = max_mult;

        const double paramWidth = (params.base_spread > 0.0 && std::isfinite(params.base_spread))
                                      ? params.base_spread * max_mult * ctx.tick_size
                                      : 0.0;
        const double minWidth = std::max(2.0 * ctx.tick_size, paramWidth);

        const bool curValid = std::isfinite(st.l0_bid) && std::isfinite(st.l0_ask) &&
                              st.l0_bid > 0.0 && st.l0_ask > st.l0_bid;
        const double curWidth = curValid ? (st.l0_ask - st.l0_bid) : 0.0;
        if (curValid && curWidth >= minWidth)
            return; // 当前已更宽 (如前序加宽链产物): 绝不收窄, 原样保留

        // 正常路径中心 = 当前报价中心 (保留 alpha/skew 偏移); 仅未初始化默认 0/0 槽位回退 ctx.mid + skew*tick
        double center = 0.0;
        if (curValid)
            center = (st.l0_bid + st.l0_ask) * 0.5;
        else if (std::isfinite(ctx.mid) && ctx.mid > 0.0)
            center = ctx.mid + (std::isfinite(st.skew) ? st.skew : 0.0) * ctx.tick_size;

        const double half = minWidth * 0.5;
        const double newBid = std::floor((center - half) / ctx.tick_size) * ctx.tick_size;
        const double newAsk = std::ceil((center + half) / ctx.tick_size) * ctx.tick_size;

        if (curValid) {
            st.l0_bid = std::min(st.l0_bid, newBid); // bid 只降不升
            st.l0_ask = std::max(st.l0_ask, newAsk); // ask 只升不降
        } else {
            st.l0_bid = newBid;
            st.l0_ask = newAsk;
        }
        if (!(st.l0_bid < st.l0_ask)) {
            // 极端舍入防御 (minWidth>=2*tick 正常必不触发)
            st.l0_ask = st.l0_bid + ctx.tick_size;
        }
    }
};

//==============================================================================
// 6. FillRetreatPolicy — 成交后退机制 (Fill Retreat)
//    买单成交 → bid 不得高于 (成交价 - retreat_ticks)
//    卖单成交 → ask 不得低于 (成交价 + retreat_ticks)
//==============================================================================
class FillRetreatPolicy : public IQuotePolicy
{
public:
    void apply(const QuotePolicyContext& ctx, QuoteState& st) override
    {
        if (!ctx.calibrator)
            return;
        // 12-06 U3-6: tick_size 守卫 —— 六策略中唯一不守卫的除法
        // (floor/ceil(retreat_price / tick_size) × tick_size), tick_size=0 → inf/NaN 报价
        if (!(ctx.tick_size > 0))
            return;

        FillRetreat retreat = ctx.calibrator->getFillRetreat(ctx.code, ctx.timestamp);
        if (retreat.bid_retreat_active && st.l0_bid > retreat.bid_retreat_price) {
            st.l0_bid = std::floor(retreat.bid_retreat_price / ctx.tick_size) * ctx.tick_size;
        }
        if (retreat.ask_retreat_active && st.l0_ask < retreat.ask_retreat_price) {
            st.l0_ask = std::ceil(retreat.ask_retreat_price / ctx.tick_size) * ctx.tick_size;
        }
    }
};

//==============================================================================
// QuotePolicyChain — 固定顺序执行 (与旧 processQuoting 内联顺序一致)
//==============================================================================
class QuotePolicyChain
{
public:
    RiskWidenPolicy& riskWiden() { return _risk_widen; }

    /// GLFT 之后依次执行: RiskWiden → ArbCloseSync → LimitPrice
    /// → ColdStart → FillRetreat (V10-R10: ToxicityPolicy 移除)
    void run(const QuotePolicyContext& ctx, QuoteState& st)
    {
        _risk_widen.apply(ctx, st);
        _arb_sync.apply(ctx, st);
        _limit_price.apply(ctx, st);
        _cold_start.apply(ctx, st);
        _fill_retreat.apply(ctx, st);
    }

private:
    RiskWidenPolicy _risk_widen;
    ArbCloseSyncPolicy _arb_sync;
    LimitPricePolicy _limit_price;
    ColdStartPolicy _cold_start;
    FillRetreatPolicy _fill_retreat;
};

} // namespace futu
