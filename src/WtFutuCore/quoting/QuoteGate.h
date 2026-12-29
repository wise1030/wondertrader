/*!
 * \file QuoteGate.h
 * \brief 单一 MM 报价门禁结果/原因枚举与纯函数求值核 (单一纯只读门禁, 无模式开关与影子位图)
 *
 * 设计原则 (AGENTS.md V3 终稿执行规范):
 *   - 无状态纯函数: 输入为纯值 POD 快照, 输出为纯 POD QuoteGateResult;
 *   - 零堆分配、零日志、零计数修改、零时钟读取, 绝不调用 checkPreTradePosition/checkRateLimits
 *     (后两者带 log_soft 软告警预算与 ORDER_RATE 告警节流副作用, 由各调用点在原有位置自行执行);
 *   - 不含 closeout / section break / rate limit (调用点外层已有原行原位守卫, 且需保留各自不撤单语义);
 *   - 不含 SpreadOptimizer pause_quoting (由 processQuoting 内 runFreshQuoteCore 逐拍重算消费,
 *     不放进入口 gate, 避免入口早退跳过重算导致自锁永久停报; v2.1 事件补挂 requoteAfterFill 已退役);
 *   - 不含方向软禁 long_blocked/short_blocked (单边软禁只影响该侧 allow_bid/allow_ask, 不整轮停报价,
 *     防止单边禁买误停健康卖侧); 方向锁单源存于 TradingState, 由 PolicyChain 前原位置读取。
 */
#pragma once

#include <cstdint>

namespace futu
{

enum class QuoteBlockReason : uint32_t
{
    None = 0,
    RiskHalt,          ///< RM isTradingHalted()、qphase==RISK_HALTED 或 phase!=QUOTING
    ErrorBackoff,      ///< qphase==ERROR (下单拒单退避 / ORDER_RATE R8-a 退避)
    ZombieHalt,        ///< 本合约 isZombieHalted(code) 闩锁 (撤单类: cancel_mm=true)
    MarketPause,       ///< 本合约 market pause (集合内, 或空集合时 qphase==MARKET 全局兜底)
    ToxicPause,        ///< 本合约 toxic pause (同上)
    QuotingPaused,     ///< RM isQuotingPaused()
    InternalFailSafe   ///< _trading_state 为空 (fail-closed, cancel_mm=true)
};

inline const char* quoteBlockReasonName(QuoteBlockReason r)
{
    switch (r) {
    case QuoteBlockReason::None: return "NONE";
    case QuoteBlockReason::RiskHalt: return "RISK_HALT";
    case QuoteBlockReason::ErrorBackoff: return "ERROR_BACKOFF";
    case QuoteBlockReason::ZombieHalt: return "ZOMBIE_HALT";
    case QuoteBlockReason::MarketPause: return "MARKET_PAUSE";
    case QuoteBlockReason::ToxicPause: return "TOXIC_PAUSE";
    case QuoteBlockReason::QuotingPaused: return "QUOTING_PAUSED";
    case QuoteBlockReason::InternalFailSafe: return "INTERNAL_FAILSAFE";
    }
    return "UNKNOWN";
}

struct QuoteGateResult
{
    bool can_quote = false;                        ///< false=调用方立即跳过本轮 MM 报价计算
    bool cancel_mm = false;                        ///< 早退时是否应立即对该合约 quoter 执行 cancelAll(ctx)
    QuoteBlockReason reason = QuoteBlockReason::None;
};

/// 纯值输入快照 (无指针, 便于单测与零副作用推理)
struct QuoteGateInputs
{
    bool has_trading_state = false;
    bool phase_is_quoting = false;
    bool q_risk_halted = false;
    bool q_error = false;
    bool q_market = false;
    bool q_toxicity = false;
    bool rm_trading_halted = false;
    bool zombie_halted = false;
    bool market_paused = false;
    bool toxic_paused = false;
    bool rm_quoting_paused = false;
};

/// 唯一门禁纯函数 (判定顺序固定, 见 AGENTS.md V3 §3.2)
inline QuoteGateResult evaluateQuoteGateState(const QuoteGateInputs& in)
{
    if (!in.has_trading_state)
        return {false, true, QuoteBlockReason::InternalFailSafe};
    if (in.rm_trading_halted)
        return {false, false, QuoteBlockReason::RiskHalt};
    if (!in.phase_is_quoting)
        return {false, false, QuoteBlockReason::RiskHalt};
    if (in.q_risk_halted)
        return {false, false, QuoteBlockReason::RiskHalt};
    if (in.q_error)
        return {false, false, QuoteBlockReason::ErrorBackoff};
    if (in.zombie_halted)
        return {false, true, QuoteBlockReason::ZombieHalt};
    if (in.market_paused)
        return {false, false, QuoteBlockReason::MarketPause};
    if (in.toxic_paused)
        return {false, false, QuoteBlockReason::ToxicPause};
    if (in.rm_quoting_paused)
        return {false, false, QuoteBlockReason::QuotingPaused};
    return {true, false, QuoteBlockReason::None};
}

} // namespace futu
