/*!
 * \file RiskResumeHelper.h
 * \brief RISK_HALTED 恢复动作序列单一入口 (2026-12-06 U3.3)
 *
 * 审计报告 §3.3: 同一套恢复序列存在三份平行实现 (tick 驱动 checkRisk /
 * 成交驱动 processTradeFill / 通道恢复 onChannelReady), 守卫与副作用各自漂移
 * (历史 arb 复活遗漏 / spread_mult 残留 / RM 块标志不同步均源于此)。
 * 本助手收敛"恢复动作序列"为公共核; 各调用点的**守卫条件**保留原位:
 *   - tick 驱动: delta_cleared + (!hard_violation || canRecover) 四道闸
 *   - 成交驱动: checkAndRecover 四道闸 (统一恢复预算)
 *   - 通道恢复: 同步后 violations.empty (无任何违例)
 * 动作核 (全部幂等): TradingState 复位 + RiskMonitor 四件套
 * (resumeTrading/resumeQuoting/unblock×2, 消除成交路径曾靠下一 tick 补同步的
 * 滞后) + riskWiden 归一 + arb executor 复活 (halt 仍在时由调用方各自的
 * EMERGENCY 裁定门再禁)。
 */
#pragma once

#include "TradingState.h"
#include "FutuRiskMonitor.h"
#include "QuotePolicyChain.h"
#include "arb/AsyncArbitrageExecutor.h"
#include "../WTSTools/WTSLogger.h"

namespace futu
{

struct RiskResume
{
    /// RISK_HALTED 恢复公共核 (幂等; 守卫由调用点负责)
    /// @param trigger 触发源标签 ("tick"/"trade"/"channel-ready", 仅日志)
    static void apply(TradingState& ts,
                      FutuRiskMonitor& rm,
                      RiskWidenPolicy& risk_widen,
                      AsyncArbitrageExecutor* arb,
                      const char* trigger)
    {
        // TradingState: 相位/方向软禁复位
        ts.resumeFromRisk();
        ts.unblockLong();
        ts.unblockShort();

        // RiskMonitor: 原子状态同步 (单一事实来源; P-11 fix 的公共核化)
        rm.resumeTrading();
        rm.resumeQuoting();
        rm.unblockLong();
        rm.unblockShort();

        // A1: 软风控倍数归一 (riskWiden 残留会永久放大报价宽度)
        risk_widen.reset();

        // arb executor 复活 (halt 仍在的窗口由调用方 EMERGENCY 裁定门再禁)
        if (arb) {
            AsyncArbConfig arbCfg = arb->getConfig();
            arbCfg.enabled.store(true);
            arb->setConfig(arbCfg);
        }

        WTSLogger::info("[RISK-RESUME] recovered from RISK_HALTED (trigger={})", trigger);
    }
};

} // namespace futu
