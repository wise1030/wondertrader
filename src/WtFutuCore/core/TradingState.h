/*!
 * \file TradingState.h
 * \brief Unified Trading State — Hierarchical State Machine (HSM)
 *
 * P1-1 重构 (2026-06): 两层分层状态机，替代旧扁平 bool 标志位
 *
 * 业务语义分层:
 *   顶层 MmPhase — 做市报价 vs 收盘平仓对冲（两个业务阶段）
 *   QUOTING 子状态 — 毒性/市场/错误/风控暂停
 *   CLOSEOUT 子状态 — 由 RiskMonitor 的 CloseoutSub 管理（TradingState 不跟踪细节）
 *   方向级软禁 long_blocked/short_blocked — 正交于两个阶段
 *
 *==========================================================================
 * THREADING CONTRACT (P1-7, 2026-06-18; v7.4 修正, 2026-08-03; v7.6 原子化):
 *==========================================================================
 *   实盘线程真相 (框架源码核实): WT UFT 引擎【不】串行调度回调 —
 *     - on_tick/on_transaction/on_order_*: CTP MdSpi 线程
 *     - on_trade/on_order/on_entrust/on_channel_*: CTP TdSpi 线程
 *     - on_session_end(盘中分钟触发): RtTicker 定时线程
 *
 *   v7.6 (并发精细化阶段1): 全字段 std::atomic, 状态转移用 CAS:
 *     - tryResumeFrom → compare_exchange (天然"仅从 expected 退出"语义)
 *     - setQuotingPhase → read-check-CAS 循环 (canTransition 校验不丢失)
 *     - 读侧 (canQuote/isActive/...) 隐式 load, 零锁
 *   多字段复合操作 (reset/exitToQuoting) 是逐字段 store, 存在 ns 级
 *   混合视图窗口 — 仅在 session begin/end 安静期调用, 可接受。
 *
 *   策略层 _cb_mtx 大锁为永久基线 (V8-R4: 细粒度开关已删),
 *   本类的原子化保证大锁移除后单字段读写/转移依然安全。
 *
 *   原子化后单写者 tid 断言已废弃移除; 复合一致性由策略层 _cb_mtx 保证。
 *==========================================================================
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include <cstdint>
#include <atomic>

namespace futu
{

//==========================================================================
// 顶层：业务阶段
//==========================================================================
enum class MmPhase : uint8_t
{
    QUOTING,  ///< 做市报价阶段
    CLOSEOUT, ///< 收盘平仓对冲阶段
};

//==========================================================================
// QUOTING 子状态
//==========================================================================
enum class QuotingPhase : uint8_t
{
    NORMAL,      ///< 正常报价
    TOXICITY,    ///< 毒性流暂停（VPIN/OFI 等信号触发，定时恢复）
    MARKET,      ///< 极端波动暂停（vol tier EXTREME）
    ERROR,       ///< 下单错误暂停（指数退避恢复）
    RISK_HALTED, ///< 风控硬触发（持仓超限/Delta爆炸），需显式 resumeFromRisk
};

//==========================================================================
// 统一交易状态 — Single Source of Truth
//==========================================================================
//
// 设计要点:
//   - MmPhase 只有两个值：做市 vs 收盘平仓。转移只发生在 closeout 触发/完成。
//   - QuotingPhase 是 QUOTING 内的子状态。互相可抢占（高优先级覆盖）。
//   - RISK_HALTED → NORMAL 只能通过 resumeFromRisk()（带转移校验）。
//   - 非 H 子态的恢复统一走 tryResumeFrom(expected) (P1-6/U1, 2026-06-18):
//       * 必须显式声明"我在从哪个状态退出",避免高优先级期间被低优先级
//         else 分支误翻 NORMAL.
//       * 例如 HALT 期间 MARKET 退出分支不应该把 H 翻 N.
//   - CLOSEOUT 子状态由 RiskMonitor 的 CloseoutSub 管理，TradingState 不跟踪细节。
//   - long_blocked/short_blocked 是方向级软禁，与 phase/qphase 正交。
//   - 不再需要 syncFromRiskMonitor：各模块管自己的域，strategy 是编排者。
//
struct TradingState
{
    // v7.6: 全字段原子 (MdSpi/TdSpi 双线程读写, 见文件头 THREADING CONTRACT)
    std::atomic<MmPhase> phase{MmPhase::QUOTING};
    std::atomic<QuotingPhase> qphase{QuotingPhase::NORMAL};
    // P0-ERROR-ORIGIN: QuotingPhase::ERROR 触发源标记 (0=非ERROR/未标, 1=拒单错误 ORDER_REJECT, 2=频控 ORDER_RATE)
    // 与 qphase 分离原子变量: 读取用于恢复分流; 写入在相位 CAS 成功后立即更新。
    std::atomic<int> _error_origin{0};

    // 方向级软禁（正交，两阶段都适用）
    std::atomic<bool> long_blocked{false};
    std::atomic<bool> short_blocked{false};

    //==========================================================================
    // 查询接口
    //==========================================================================

    /// 相位粗态是否可报价（仅 phase==QUOTING && qphase==NORMAL，非下单最终许可；
    /// 最终 MM 报价许可看 StrategyCoordinator::evaluateQuoteGate）
    bool canQuote() const
    {
        return phase.load(std::memory_order_acquire) == MmPhase::QUOTING &&
               qphase.load(std::memory_order_acquire) == QuotingPhase::NORMAL;
    }

    /// 能否买入
    bool canBuy() const { return canQuote() && !long_blocked.load(std::memory_order_acquire); }

    /// 能否卖出
    bool canSell() const { return canQuote() && !short_blocked.load(std::memory_order_acquire); }

    /// 是否活跃（做市阶段 且 非风控暂停）
    /// 语义映射旧 isActive(): NORMAL 或 TOXICITY 时为 true
    bool isActive() const
    {
        QuotingPhase q = qphase.load(std::memory_order_acquire);
        return phase.load(std::memory_order_acquire) == MmPhase::QUOTING && q != QuotingPhase::RISK_HALTED &&
               q != QuotingPhase::ERROR && q != QuotingPhase::MARKET;
    }

    /// 收盘平仓阶段是否激活
    bool isCloseoutActive() const { return phase.load(std::memory_order_acquire) == MmPhase::CLOSEOUT; }

    //==========================================================================
    // 顶层转移
    //==========================================================================

    /// 进入收盘平仓阶段
    void enterCloseout()
    {
        phase.store(MmPhase::CLOSEOUT, std::memory_order_release);
    }

    /// 退出到做市报价阶段（夜盘平仓完成 / session reset）
    void exitToQuoting()
    {
        phase.store(MmPhase::QUOTING, std::memory_order_release);
        qphase.store(QuotingPhase::NORMAL, std::memory_order_release);
        _error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release);
    }

    //==========================================================================
    // QUOTING 子状态转移
    //==========================================================================

    /// QuotingPhase 转移校验谓词 (注释与实际白名单对齐, 不改代码行为)
    /// 实际白名单: RISK_HALTED -> NORMAL 谓词允许 (正式风控恢复仍须走 resumeFromRisk()/RiskResume 受控序列,
    /// 调用方不得用裸 setQuotingPhase(NORMAL) 绕过恢复预算); ERROR -> NORMAL/RISK_HALTED/ERROR; 其余自由抢占
    static constexpr int ERR_ORIGIN_NONE = 0;
    static constexpr int ERR_ORIGIN_ORDER_REJECT = 1;
    static constexpr int ERR_ORIGIN_ORDER_RATE = 2;

    int errorOrigin() const { return _error_origin.load(std::memory_order_acquire); }

    bool canTransitionQuoting(QuotingPhase next) const
    {
        const QuotingPhase cur = qphase.load(std::memory_order_acquire);
        if (cur == QuotingPhase::RISK_HALTED)
            return next == QuotingPhase::NORMAL;
        // P0: ERROR 退避态只允许回 NORMAL (经 tryResumeFrom / 受控恢复) 或升级 RISK_HALTED,
        // 不允许被 TOXICITY/MARKET 静默抢占覆盖留下脏退避起点或提前逃逸退避。
        if (cur == QuotingPhase::ERROR)
            return next == QuotingPhase::NORMAL || next == QuotingPhase::RISK_HALTED || next == QuotingPhase::ERROR;
        return true;
    }

    /// 设置 QUOTING 子状态（抢占式，自动校验）
    /// v7.6: read-check-CAS 循环 — canTransition 校验与写入原子化,
    ///       并发 setQuotingPhase 不会绕过 RISK_HALTED 守卫。
    /// @return true=转移成功(含同态幂等) false=被校验拒绝（RISK_HALTED 不可直接抢占）
    bool setQuotingPhase(QuotingPhase q)
    {
        return setQuotingPhaseWithErrorOrigin(q, q == QuotingPhase::ERROR ? ERR_ORIGIN_ORDER_REJECT : ERR_ORIGIN_NONE);
    }

    /// 带 ERROR 来源的相位写入 (R8-a ORDER_RATE 用 ERR_ORIGIN_ORDER_RATE, 拒单用 ERR_ORIGIN_ORDER_REJECT)。
    /// 同源或非 ERROR 目标幂等时不覆盖已存在的非零来源, 防止 ORDER_RATE 被普通调用覆盖为拒单来源。
    bool setQuotingPhaseWithErrorOrigin(QuotingPhase q, int origin)
    {
        QuotingPhase cur = qphase.load(std::memory_order_acquire);
        for (;;) {
            if (cur == q) {
                if (q == QuotingPhase::ERROR) {
                    int expected_o = ERR_ORIGIN_NONE;
                    if (origin != ERR_ORIGIN_NONE)
                        _error_origin.compare_exchange_strong(expected_o, origin, std::memory_order_acq_rel);
                } else {
                    _error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release);
                }
                return true; // idempotent
            }
            // 复用 canTransitionQuoting (单一校验逻辑, 防两处漂移; 覆盖 RISK_HALTED 与 ERROR 守卫)
            if (!canTransitionQuoting(q))
                return false;
            if (qphase.compare_exchange_weak(cur, q, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                _error_origin.store(q == QuotingPhase::ERROR ? origin : ERR_ORIGIN_NONE, std::memory_order_release);
                return true;
            }
        }
    }

    /// P1-6/U1: 从指定子态恢复到 NORMAL — 仅当 expected 与当前 qphase 匹配时生效
    ///
    /// 用途: 非 H 子态 (TOXICITY/MARKET/ERROR) 的退出统一入口.
    /// 防止"高优先级期间被低优先级 else 分支误翻 NORMAL"的跨态闪烁问题.
    /// 例如 HALT 期间 MARKET 的 shouldPause=false 分支不应将 qphase 翻 N.
    ///
    /// @param expected 期望的当前子态. qphase != expected 时 no-op 并返回 false.
    /// @return true=恢复成功(qphase 已变 NORMAL) false=当前态不匹配,跳过
    ///
    /// 注: H 退出仍走 resumeFromRisk(). 不要用 tryResumeFrom(RISK_HALTED).
    bool tryResumeFrom(QuotingPhase expected)
    {
        // P-3: 稳态恢复检查 (如 NORMAL 下反复 tryResumeFrom(TOXICITY/MARKET)) 先只读预退,
        // 避免每拍 1~2 次必败的 lock cmpxchg; 仅当前值==expected 才进入原 CAS 语义。
        QuotingPhase cur = qphase.load(std::memory_order_acquire);
        if (cur != expected)
            return false;
        if (cur == QuotingPhase::NORMAL) {
            return true; // 幂等 NORMAL->NORMAL
        }
        for (;;) {
            if (qphase.compare_exchange_weak(cur, QuotingPhase::NORMAL, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                _error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release);
                return true;
            }
            if (cur != expected)
                return false; // 并发下已被其它线程改离 expected, 与原 strong CAS 失败语义一致
        }
    }

    /// 风控恢复（RISK_HALTED → NORMAL 的唯一合法路径）
    void resumeFromRisk()
    {
        qphase.store(QuotingPhase::NORMAL, std::memory_order_release);
        _error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release);
    }

    //==========================================================================
    // 全量重置（session begin / 日切）
    //==========================================================================

    void reset()
    {
        phase.store(MmPhase::QUOTING, std::memory_order_release);
        qphase.store(QuotingPhase::NORMAL, std::memory_order_release);
        _error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release);
        long_blocked.store(false, std::memory_order_release);
        short_blocked.store(false, std::memory_order_release);
    }

    //==========================================================================
    // 方向级软禁 (单源存储; FutuRiskMonitor 注入本类后与其共享同一状态)
    //==========================================================================

    void blockLong() { long_blocked.store(true, std::memory_order_release); }
    void unblockLong() { long_blocked.store(false, std::memory_order_release); }
    void blockShort() { short_blocked.store(true, std::memory_order_release); }
    void unblockShort() { short_blocked.store(false, std::memory_order_release); }
};

} // namespace futu
