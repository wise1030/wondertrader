/*!
 * \file FutuRuntimeOps.cpp
 * \brief 5A-3 (v7.5): 运行时事件处理外移 — on_trade / on_channel_ready
 *
 * 策略壳瘦身第二波: 成交处理 (组合记账/恢复四道闸/arb复活/毒性/统计)
 * 与通道恢复序列 (持仓同步/风控恢复/AUTO REDUCE) 从 UftFutuMmStrategy 剥离。
 * friend + 引用别名方案: 函数体与原实现逐行一致, 锁在策略壳内持有。
 */
#include "FutuRuntimeOps.h"
#include "TscClock.h" // V10-R7e/WS-F 埋点
#include "UftFutuMmStrategy.h"
#include "../Includes/IUftStraCtx.h"
#include "../WTSTools/WTSLogger.h"
#include "../Share/TimeUtils.hpp"

#include "FutuPortfolio.h"
#include "FutuQuoter.h"
#include "FutuRiskMonitor.h"
#include "UnifiedOrderTracker.h"
#include "PerformanceMonitor.h"
#include "PerformanceAnalyzer.h"
#include "SelfTradeCalibrator.h"
#include "ToxicFlowDetector.h"
#include "SignalAggregator.h"
#include "StrategyCoordinator.h"
#include "OrderRouter.h"  // B6: cancelByPair + IOrderSink upcast
#include "OrderApiGuard.h" // B+ 修复(P1-2): 通道恢复 zombie 清扫的引擎侧全撤
#include "AsyncArbitrageExecutor.h"
#include "RiskLiquidator.h"
#include "RiskResumeHelper.h" // 12-06 U3.3: 恢复公共核
#include "MonitorBridge.h"
#include "../Share/StrUtil.hpp"
#include "TradingState.h"
#include "FutuTime.h"
#include "OrderIdUtils.h"
#include "SessionPhaseManager.h"
#include <ctime>

namespace futu
{

uint64_t FutuRuntimeOps::buildMonitorTradeTime(uint32_t tdate, uint64_t wall_ms)
{
    // 14 位 YYYYMMDDHHMMSS: YYYYMMDD(8位) * 1000000(6个零) + HHMMSS(6位)
    // (旧式 date*10000 + stra_get_time()/100 只输出 12 位且丢秒、stra_get_time 滞后一拍)
    const std::time_t sec = static_cast<std::time_t>(wall_ms / 1000ULL);
    std::tm tmv{};
    uint64_t hhmmss = 0;
    if (localtime_r(&sec, &tmv) != nullptr) {
        hhmmss = static_cast<uint64_t>(tmv.tm_hour * 10000 + tmv.tm_min * 100 + tmv.tm_sec);
    }
    return static_cast<uint64_t>(tdate) * 1000000ULL + hhmmss;
}

void FutuRuntimeOps::processTradeFill(UftFutuMmStrategy& s,
                                      wtp::IUftStraCtx* ctx,
                                      uint32_t localid,
                                      const char* stdCode,
                                      bool isLong,
                                      uint32_t offset,
                                      double vol,
                                      double price)
{
    if (s._startup_aborted.load(std::memory_order_acquire) || s._shutting_down.load(std::memory_order_acquire))
        return;
    if (!ctx || !stdCode || !s._portfolio)
        return;
    // 引用别名: 绑定策略成员, 保持原 on_trade 函数体不变
    auto& _risk_monitor = s._risk_monitor;
    auto& _portfolio = s._portfolio;
    auto& _portfolio_ctx_dirty = s._portfolio_ctx_dirty;
    auto& _arb_bridge = s._arb_bridge;
    auto& _quoters = s._quoters;
    auto& _coordinator = s._coordinator;
    auto& _is_backtest = s._is_backtest;
    auto& _exchange_time_ms = s._exchange_time_ms;
    auto& _config = s._config;
    auto& _order_tracker = s._order_tracker;
    auto& _performance_monitor = s._performance_monitor;
    auto& _perf_analyzer = s._perf_analyzer;
    auto& _signal_aggregators = s._signal_aggregators;
    auto& _self_trade_calibrator = s._self_trade_calibrator;
    auto& _toxicity_detector = s._toxicity_detector;
    auto& _order_error_count = s._order_error_count;
    auto& _contract_infos = s._contract_infos;
    auto& _trading_state = s._trading_state;
    auto& _violations_buf = s._violations_buf;
    auto& _async_arb = s._async_arb;
    auto& _mon_bridge = s._mon_bridge;

    // 方向归一化: 框架 on_trade 的 isLong 表示"多头/空头"仓位方向 (非买/卖方向)。
    //   OPEN_LONG(买)/CLOSE_SHORT(买) => is_buy=true;
    //   CLOSE_LONG(卖)/OPEN_SHORT(卖) => is_buy=false.
    // retreat / 同侧成交熔断 / 绩效统计需要的是买/卖方向, 而非仓位方向。
    const bool isOpen = (offset == 0); // WOT: 0=OPEN, 1=CLOSE, 2=CLOSETODAY
    const bool is_buy = (isLong == isOpen);

    // 成交流水落盘 (原 MonSvr 格式契约, 离线工具消费): 14 位 YYYYMMDDHHMMSS (date*1000000 + 墙钟 HHMMSS)
    {
        uint64_t trade_time = buildMonitorTradeTime(ctx->stra_get_date(), futu::wallNowMs());
        _mon_bridge.appendTrade(stdCode, isLong, isOpen, trade_time, price, vol,
                                StrUtil::printf("%u", localid).c_str());
    }
    // FutuConsole 实时成交事件（无锁有界环形队列，满即丢弃不阻塞）
    if (s._ui_bridge.isEnabled())
        s._ui_bridge.pushTrade(stdCode, isLong, isOpen, price, vol);

    // 更新频率统计
    if (_risk_monitor)
        _risk_monitor->recordTrade();

    // 风控: 同侧连续成交熔断（按合约独立计数, 与报价路径经 PreTradeDecision 联动）。
    // 某合约同侧连续成交达阈值 -> 立即撤该合约全部报价, 暂停期内 refreshQuotes/
    // requoteAfterFill 均不再挂单, 到期自动恢复。CLOSEOUT 阶段豁免
    // （收盘减仓由 CloseoutExecutor 自行限速, 避免暂停循环）。
    // 作用域: 仅暂停 MM 报价（FutuQuoter）。OrderRouter 的 closeout/taker/arb
    // 减仓对冲单不受影响——这些是风控减仓动作，暂停期间仍应允许执行。
    // adds_inventory: 持仓为 pre-fill 值 (onTradeFill 在下方才更新);
    // 持多时卖出/持空时买入 = 减仓, 只打断反侧序列不累计熔断。
    const double pos_prefill = _portfolio ? _portfolio->getPosition(stdCode) : 0.0;
    const bool adds_inventory = (is_buy && pos_prefill >= 0) || (!is_buy && pos_prefill <= 0);
    if (_risk_monitor && !_trading_state.isCloseoutActive() &&
        _risk_monitor->onSideFill(stdCode, is_buy, _exchange_time_ms, adds_inventory, vol)) { // R 交接: 传真实成交手数 vol
        auto qit = _quoters.find(stdCode);
        if (qit != _quoters.end() && qit->second)
            qit->second->cancelAll(ctx);
        WTSLogger::warn("[RISK] {} SIDE_FILL_BREAKER: same-side add-lots breaker triggered (last_fill_qty={:.0f} lots, side={}) -> cancel all + pause quoting",
                        stdCode,
                        vol,
                        is_buy ? "buy" : "sell");
    }

    // 使用策略本地持仓（而不是账户持仓）
    // 注意：一个账户可能有多个策略，每个策略只管理自己的持仓
    // stra_get_local_position 返回的是本策略的净头寸
    double local_net = ctx->stra_get_local_position(stdCode);

    // P0-1/v7.1: 分向成本簿记账 (offset 标志驱动, 替代净额推断)
    // 旧净额推断在 MM+arb 共享同合约净头寸时必然失真:
    //   arb 腿的开平被误判为 MM 加减仓, avg_cost 被污染 → daily_pnl 假阳性日亏
    //   (回测实证: 引擎真账 +34k, 内部账 -3.7M → 日亏 IRREVERSIBLE halt 误杀)
    {
        _portfolio->onTradeFill(stdCode, isLong, static_cast<int>(offset), vol, price);
        _portfolio_ctx_dirty = true;

        ContractState cs_before_sync;
        bool has_before = _portfolio->getContractSnapshot(stdCode, cs_before_sync);

        // UnifiedNetBook 影子簿：从引擎本地 profit 镜像，不参与决策，仅用于对账。
        _portfolio->setShadowFromEngine(stdCode,
                                        local_net,
                                        ctx->stra_get_local_closeprofit(stdCode),
                                        ctx->stra_get_local_posprofit(stdCode));

        double shadow_net = _portfolio->getShadowNet(stdCode);
        double shadow_realized = _portfolio->getShadowRealizedPnl(stdCode);
        if (has_before) {
            // 引擎 on_trade 先更新本地净仓再回调策略，故 local_net 已是成交后值。
            // 真漂移应扣除本笔 delta：expected_pre = post_net - (buy ? +vol : -vol)。
            double expected_pre = local_net - (is_buy ? vol : -vol);
            bool net_drift = std::abs(cs_before_sync.position - expected_pre) > 0.01;
            // 开仓不改变已实现盈亏，只有 OPEN 可做 realized 校验；CLOSE 的实现盈亏引擎内不可预知。
            bool realized_drift =
                isOpen && std::abs(cs_before_sync.realized_pnl - shadow_realized) > 0.01;

            // F-core C(2026-09-17): 拆分两类差异的语义 ——
            //   净仓漂移 = 真漂移 (成本基不可信, 风控应降级) → 维持原处置;
            //   realized 差 = 引擎口径滞后 (上一笔 CLOSE 的 realized 在回报后一拍才进引擎,
            //   而本判定只在 OPEN 时比较, 故必然检出差; 实测 100% 净仓无差) → 仅计数,
            //   引擎值已由 setShadowFromEngine 采用为权威值, 不置 stale、不降级日亏熔断。
            if (net_drift) {
                _portfolio->markShadowStale(stdCode);
                if (_risk_monitor)
                    _risk_monitor->broadcastCostBasisStale(stdCode);
                WTSLogger::warn("UftFutuMmStrategy[{}] shadow-book true divergence: {} pre_book={:.1f} expected_pre={:.1f} "
                                "realized_drift={}",
                                s.id(),
                                stdCode,
                                cs_before_sync.position,
                                expected_pre,
                                realized_drift);
                _portfolio->resyncPosition(stdCode, local_net);
            } else {
                if (realized_drift)
                    _portfolio->noteRealizedLag(stdCode);
                // §shadow_stale 契约: 普通单笔无漂移成交不清 staleness, 仅保留 noteRealizedLag 遥测;
                // shadow_stale 由 onChannelReady 完整持仓重同步核对一致处 resolveShadowStale 清除。
            }
        }
    }

    // 套利单成交处理 (in_flight 递减 + 残腿对冲, 已拆分至 ArbExecutionBridge, C4)
    _arb_bridge.onTradeFill(ctx, localid, stdCode, isLong, vol, price);

    // 更新 Quoter 订单状态
    // R3 v2: onTrade 补时间参数(UFT: stra_get_time=HHMM, stra_get_secs=SSmmm)
    // v7.2 scout: 自由内层成交 → 撤同侧义务层 (scout_filled 时跳过下方通用重挂,
    //   不以旧价立即重挂义务单 — 规避逆向成交正是设计意图; 下一 tick 按新价重挂)
    bool scout_filled = false;
    {
        uint32_t uTime_HHMM = ctx->stra_get_time();
        uint32_t sec_in_min = ctx->stra_get_secs() / 1000;
        for (auto& [code, quoter] : _quoters) {
            if (quoter->isMyOrder(localid)) {
                quoter->onTrade(localid, vol, price, uTime_HHMM, sec_in_min);
                scout_filled = quoter->onScoutFillCancelObligation(ctx, localid);
                break;
            }
        }
    }

    // v7.1: 单边成交侵蚀挂单深度 → 不满足双边做市义务时, 恢复
    // 回测: 条件式撤单 — 仅义务深度被破坏才 cancelAll (仅 stra_cancel, postTask 安全),
    //   深度仍满足则保留 (黏性受益)。不发 stra_buy/sell, 避免回调内迭代 _orders。
    //   重挂由下一 tick processQuoting 完成 (B1 条件式重挂)。
    // 生产: 同步 requoteAfterFill (stra_buy/sell 发往交易所, 无 _orders 迭代问题)
    if (_coordinator && !scout_filled) {
        if (_is_backtest) {
            auto qit = _quoters.find(stdCode);
            if (qit != _quoters.end()) {
                auto snap = qit->second->getValidQuoteSnapshot();
                if (!(snap.has_valid_bid && snap.has_valid_ask))
                    qit->second->cancelAll(ctx);
            }
        } else {
            _coordinator->requoteAfterFill(ctx, stdCode, _exchange_time_ms);
        }
    }

    // 更新 SpreadOptimizer 成交统计 (P0-2.1: Legacy onFill removed)
    if (_config.modules.use_spread_optimizer) {
        // NO-OP
    }

    // 从共享订单跟踪器中移除 — 仅完全成交时才 untrack。
    // 旧代码无条件 untrack: 部分成交后残留活单从真相源消失,
    // 导致自成交检查绕过/在途量低估/sticky 失效.
    const uint64_t qfill_place_steady_ns = _order_tracker ? _order_tracker->getPlaceSteadyNs(localid) : 0;
    if (_order_tracker && _order_tracker->recordOrderFill(localid, vol)) {
        // P-7: quote→fill 用单调时钟 place_steady_ns 差值 (原 replay ms 与墙钟 place_time 混域相减失真)
        if (_performance_monitor && qfill_place_steady_ns > 0) {
            const uint64_t now_ns = futu::steadyNowNs();
            if (now_ns > qfill_place_steady_ns) {
                const uint64_t diff_ns = now_ns - qfill_place_steady_ns;
                if (diff_ns < 300ULL * 1000000000ULL) // 合理范围上限 300s, 防异常脏样本
                    _performance_monitor->recordQuoteToFill(diff_ns);
            }
        }
        _order_tracker->untrackOrder(localid);
    }
    // 记录到绩效分析器
    if (_perf_analyzer) {
        TradeRecord trade;
        trade.code = stdCode;
        trade.is_buy = is_buy;
        trade.qty = vol;
        trade.price = price;
        // V8-R3: 统一 replay 时钟 — 旧 date 合成格式(~2e13) 与 onTickUpdate 的
        // actiontime(~9e7) 双域混用, pending adverse 的 30s 强制过期分支
        // (now > trade_timestamp) 恒假; 且 trading_time_sec 量纲错误。
        trade.timestamp = _exchange_time_ms;
        double mid_at_trade_v = _coordinator ? _coordinator->getLastMid(stdCode) : 0.0;
        if (mid_at_trade_v > 0) {
            trade.mid_at_trade = mid_at_trade_v;
            // 计算价差和穿越状态
            ContractState cs_buf;
            const ContractState* cs = _portfolio->getContractSnapshot(stdCode, cs_buf) ? &cs_buf : nullptr;
            // V8-R7: 硬编码 0.2 兜底会向统计口径掺默认值噪声 (EC tick=0.5)。
            // portfolio 快照缺失时回落到配置解析的 tick_size; 仍未知记 0
            // (TradeRecord::spreadCaptured 有 <=0 守卫, 返回 0 而非伪值)。
            double tick_for_spread = cs ? cs->tick_size : 0.0;
            if (tick_for_spread <= 0) {
                for (const auto& ci : _contract_infos) {
                    if (ci.code == stdCode && ci.tick_size > 0) {
                        tick_for_spread = ci.tick_size;
                        break;
                    }
                }
            }
            trade.spread_at_trade = tick_for_spread > 0 ? tick_for_spread * 2.0 : 0.0;
            // 判断是否穿越价差：买单成交价>=mid 或 卖单成交价<=mid 表示主动穿越
            trade.is_crossing = isLong ? (price >= mid_at_trade_v) : (price <= mid_at_trade_v);
        }
        // 记录成交时的 alpha 信号和波动率（用于 alpha 绩效追踪）
        auto sig_it = _signal_aggregators.find(stdCode);
        if (sig_it != _signal_aggregators.end() && sig_it->second) {
            const SignalContext& sc = sig_it->second->getContext();
            if (sc.alpha.valid)
                trade.alpha_at_trade = sc.alpha.alpha;
            if (sc.volatility.valid)
                trade.volatility = sc.volatility.realized_vol;
        }
        _perf_analyzer->recordTrade(trade);
        _perf_analyzer->updatePosition(stdCode, _portfolio->getPosition(stdCode), 0);
    }

    // 记录到自身成交校准器 (统一管理成交记录，供毒性检测使用)
    if (_self_trade_calibrator) {
        // C2: 统一 replay 时钟 — v7.1 起 coordinator 侧 onTick/getFillRetreat/
        //     decayCalibration 均传 _exchange_time_ms (replay, ~1.75e15), 而此处写入侧
        //     用墙钟 epoch (~1.75e12): pruneHistory 的 cutoff 恒大于 fill_time ->
        //     所有 fill 记录当场被清空; getFillRetreat 的 elapsed 天文数字 ->
        //     retreat 永不激活 (实盘+回测均失效)。改用与读取侧同基准的 _exchange_time_ms。
        uint64_t timestamp = _exchange_time_ms;
        double mid_at_fill = price;
        constexpr double DEFAULT_FILL_SPREAD = 0.2; // 无盘口快照时的默认价差
        double spread_at_fill = DEFAULT_FILL_SPREAD;
        if (_coordinator)
            mid_at_fill = _coordinator->getLastMid(stdCode);
        if (mid_at_fill <= 0)
            mid_at_fill = price;

        // 计算当前价差
        ContractState cs_buf;
        const ContractState* cs = _portfolio->getContractSnapshot(stdCode, cs_buf) ? &cs_buf : nullptr;
        if (cs)
            spread_at_fill = cs->tick_size * 2;

        _self_trade_calibrator->recordFill(stdCode, price, vol, is_buy, mid_at_fill, spread_at_fill, timestamp);

        // 将校准结果传递给毒性检测器
        if (_config.modules.use_toxicity_detector && _toxicity_detector) {
            auto calibration = _self_trade_calibrator->getCalibration(stdCode);
            _toxicity_detector->onSelfTradeCalibration(calibration);
        }
    }

    // 改进日志格式：显示开平方向，更容易理解
    // isLong + OPEN -> 开多, isLong + CLOSE -> 平多
    // !isLong + OPEN -> 开空, !isLong + CLOSE -> 平空
    // 注意: TraderAdapter::on_trade 将 WOT 枚举转换为数值: 0=OPEN, 1=CLOSE, 2=CLOSETODAY
    // 不能用 offset == '0' (ASCII 48)，因为传入的是数值0而非字符'0'
    const char* actionStr = "";
    if (isLong) {
        actionStr = isOpen ? "OPEN_LONG" : "CLOSE_LONG";
    } else {
        actionStr = isOpen ? "OPEN_SHORT" : "CLOSE_SHORT";
    }

    // 基于position变化判断实际效果
    // CTP的isLong+offset组合可能不反映实际持仓变化
    // 例如：ag2612有多仓24手时，OPEN_SHORT实际是平多（position减少）
    // 需要同时显示CTP方向和实际效果，避免日志误导
    const char* effectStr = "";
    ContractState cs_buf;
    if (auto* cs = _portfolio->getContractSnapshot(stdCode, cs_buf) ? &cs_buf : nullptr) {
        // position变化：正=增加多头/减少空头，负=减少多头/增加空头
        double pos_change = cs->position - cs->prev_position; // 需要记录prev_position
        if (pos_change > 0) {
            effectStr = "(+long)";
        } else if (pos_change < 0) {
            effectStr = "(+short)";
        } else {
            effectStr = "(flat)";
        }
    }

    // F13: 实盘成交路径最大单笔开销 — fmt(0.5-1μs)+同步文件写(2-20μs)/笔。
    //   逐笔明细降 debug; info 每 50 笔采样一条保留可观测性。
    // C11: defer per-fill debug log to tick path via SPSC (was biggest per-fill cost: fmt+file 2-20us)
    if (!s._tdspi_log_queue.tryPush(TdSpiLogEvent{
            0, FixedString24(stdCode), FixedString24(actionStr),
            vol, price, _portfolio->getTotalDelta(), FixedString24(effectStr), 0
        }))
        s._tdspi_logs_dropped.fetch_add(1, std::memory_order_relaxed);  // C11: queue full
    constexpr uint64_t TRADE_SAMPLE_INTERVAL = 50; // info 级成交采样间隔
    // 12-06 U2-6: static → 策略成员 (原函数级 static 被 ao/ec 双实例共享,
    // "每 50 笔采样"实为两策略合计口径, 单策略可观测性减半)
    if ((++s._trade_log_count % TRADE_SAMPLE_INTERVAL) == 1) {
        WTSLogger::info("UftFutuMmStrategy[{}] TRADE[sample #{}]: {} {} {}@{} | Delta: {}",
                        s.id(),
                        s._trade_log_count,
                        stdCode,
                        actionStr,
                        vol,
                        price,
                        _portfolio->getTotalDelta());
    }

    // P1-3: 成交后重置报单错误计数(成功成交 = 连续错误中断)
    if (_order_error_count > 0) {
        _order_error_count = 0;
    }

    // ============================================================
    // 成交后检查风控状态，如果没有硬指标违规则恢复交易
    // ============================================================
    if (_trading_state.qphase == QuotingPhase::RISK_HALTED && _risk_monitor) {
        _risk_monitor->checkRiskLimits(_portfolio.get(), _violations_buf);
        auto& violations = _violations_buf;
        bool hasHardBreach = false;
        for (const auto& v : violations) {
            if (v.type == RiskLimitType::POSITION_NET || v.type == RiskLimitType::EXPOSURE ||
                v.type == RiskLimitType::DAILY_LOSS) {
                hasHardBreach = true;
                WTSLogger::debug("UftFutuMmStrategy[{}] Still has hard breach: {} {}", s.id(), v.code, (int)v.type);
                break;
            }
        }

        if (!hasHardBreach && _risk_monitor->getHaltCategory() != RiskCategory::IRREVERSIBLE) {
            // do not auto-resume while closeout flattening is in progress.
            // closeout halt must persist until on_session_begin restores it.
            if (_risk_monitor->isCloseoutFlattening() || _risk_monitor->isCloseoutTriggered() ||
                _trading_state.phase == MmPhase::CLOSEOUT) {
                // skip resume — closeout in progress
            } else {
                // 业务#2: 与 checkRisk 恢复路径统一 — 走 checkAndRecover 四道闸
                // (check_interval 节流 + cooldown 30s + max_recovery_count 熔断 + util/PnL 闸)。
                // 原路径任何一笔成交即 resumeTrading 解锁全部风控, 冷却与熔断被架空;
                // 且不复活 arb -> PAUSE 后 arb 静默停摆至 session 末。
                bool recovered = _risk_monitor->checkAndRecover(_portfolio.get());
                if (recovered && !_risk_monitor->isTradingHalted()) {
                    // 12-06 U3.3: 恢复动作公共核 (守卫保留: checkAndRecover 四道闸)
                    // — 旧实现 RM 块标志靠下一 tick 的 checkRisk 路径补同步 (滞后窗口),
                    // 现收敛为同步完成 (resumeTrading/resumeQuoting/unblock 幂等)
                    if (_coordinator) {
                        s.syncArbManagerWithHaltRecovery();
                        RiskResume::apply(_trading_state, *_risk_monitor, _coordinator->riskWiden(),
                                          _async_arb.get(), "trade", s._spread_arb_manager.get());
                        s.syncArbManagerWithHaltRecovery();
                    }
                } else if (recovered) {
                    // 部分恢复(仅 unblock/resumeQuoting), 仍 halted — 等下一笔成交/下个 tick 再试
                    WTSLogger::debug("UftFutuMmStrategy[{}] Partial recovery after trade, still halted", s.id());
                } else {
                    // checkAndRecover 拒绝 (cooldown/次数/util/IRREVERSIBLE) — 保持 halted
                    WTSLogger::debug(
                        "UftFutuMmStrategy[{}] Recovery gates not passed after trade, keeping halted state", s.id());
                }
            }
        }

        // MonitorBridge: 成交后持仓/盈亏已变, 触发一次节流检查刷新快照
        _mon_bridge.maybeFlush(ctx);
    }
}

void FutuRuntimeOps::onCloseoutTimer(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx)
{
    if (!ctx || s._shutting_down.load(std::memory_order_acquire))
        return;
    // 统一走当前墙钟 epoch ms (~1.79e12) 并委托 StrategyCoordinator::onCloseoutTimer:
    // 先执行 processCancelMaintenance (非报价 1s steady 节拍超时重撤 / Router 守护 / zombie 释放与重探),
    // 再由 coordinator 推进 closeout_orch.onTimer 与消费恢复信号 —— 修复原直接调 _closeout_orch.onTimer
    // 绕过 processCancelMaintenance 导致行情断供 >1s 时撤单维护全停的断链问题。
    const uint64_t wall_now = futu::wallNowMs();
    if (s._coordinator) {
        s._coordinator->onCloseoutTimer(ctx, wall_now);
        return;
    }

    // fallback (仅 coordinator 未装配的单元测试最小夹具)
    s._closeout_orch.onTimer(ctx, wall_now, true);
}

void FutuRuntimeOps::onChannelReady(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx)
{
    if (s._shutting_down.load(std::memory_order_acquire))
        return;
    if (!ctx)
        return;

    auto& _channel_ready = s._channel_ready;
    auto& _price_stale = s._price_stale;
    auto& _async_arb = s._async_arb;
    auto& _contract_infos = s._contract_infos;
    auto& _portfolio = s._portfolio;
    auto& _risk_monitor = s._risk_monitor;
    auto& _trading_state = s._trading_state;
    auto& _coordinator = s._coordinator;
    auto& _liquidator = s._liquidator;
    auto& _quoters = s._quoters;

    _channel_ready = true;
    _price_stale = true; // P1-4: 标记价格过期，直到收到首个 tick

    // CORE-07 / arb 复活窗口: 不在此处无条件 setEnabled(true) (避免后续持仓同步/风控裁定窗口内 arb 已 enabled 发出新单);
    // 统一移到函数尾部最终裁定处一次性按最终 halt/_startup_aborted/配置开关设置。

    // CORE-07 zombie 清扫修正:
    //   原 clearZombies() 会先把仍可能是交易所活单的 zombie 从 tracker untrack, 随后不查 stra_cancel 返回值
    //   又直接 quoter->onOrder(id,true,...) 强清槽 -> 撤不掉时活单既不在 tracker 也不在 quoter 槽, 彻底失控。
    //   现改为:
    //     1) 非破坏性收集 tracker 中仍为 active 的 IS_ZOMBIE 单 (保留 tracker 项, 不 untrack);
    //     2) 对每个 id 调 ctx->stra_cancel(oid):
    //        - 返回 true: 记 risk_monitor->recordCancelRequest(), 保留 quoter 槽与 tracker 项等真实撤成终态回报清理
    //          (onOrderEvent -> quoter->onOrder 内部幂等清槽+untrack);
    //        - 返回 false: 不强清任何槽位, 记入 _channel_cancel_resweep_ids, 由后续 tick 每秒持续补撤直至发出或终态消失。
    //     本路径绝不制造 tracker 与 quoter 双双失联的孤儿活单, 也不泄漏槽位。
    std::vector<uint32_t> zombie_ids;
    if (s._order_tracker) {
        for (const auto& ci : _contract_infos) {
            const auto active_ids = s._order_tracker->getOrderIdsForContract(ci.code);
            for (uint32_t oid : active_ids) {
                UnifiedOrderInfo oi;
                if (s._order_tracker->getOrderInfoCopy(oid, oi) && oi.isActive() && oi.isZombie())
                    zombie_ids.push_back(oid);
            }
        }
    }
    s._channel_cancel_resweep_ids.clear();
    s._last_cancel_resweep_steady_ms =
        s._is_backtest ? s._exchange_time_ms.load(std::memory_order_acquire) : futu::steadyNowMs();
    if (!zombie_ids.empty()) {
        WTSLogger::error("UftFutuMmStrategy[{}] channel ready with {} zombie orders -> per-id stra_cancel (slots/tracker kept until terminal)",
                         s.id(),
                         zombie_ids.size());
        for (uint32_t oid : zombie_ids) {
            const bool ok = orderApiCall([&, oid] { return ctx->stra_cancel(oid); });
            if (_risk_monitor)
                _risk_monitor->recordCancelRequest(); // 请求尝试 (含同步 false) 均计入
            if (!ok)
                s._channel_cancel_resweep_ids.push_back(oid);
        }
    }
    // P0 修复: 不再无条件 clearZombieHalts (原代码把撤不掉的 zombie 活单的停报闩锁清掉, 而 tracker
    // _zombie_escalated 去重使存活 zombie 不会再重新触发 setZombieHalt -> 带活单恢复报价)。
    // 改为按 tracker 当前仍存活的 zombie 合约集合保留闩锁 (无存活 zombie 的合约自然被释放)。
    if (_risk_monitor) {
        std::vector<std::string> alive_zombie_codes;
        if (s._order_tracker) {
            const auto& refs = s._order_tracker->getAliveZombieContracts();
            alive_zombie_codes.assign(refs.begin(), refs.end());
        }
        _risk_monitor->retainZombieHalts(alive_zombie_codes);
    }

    //============================================================
    // 同步持仓和未成交订单 (原有持仓同步语义保留, 不改持仓匹配/归属过滤)
    //============================================================
    WTSLogger::info("UftFutuMmStrategy[{}] syncing positions and pending orders...", s.id());

    bool has_valid_price = false;

    for (const auto& ci : _contract_infos) {
        double local_net = ctx->stra_get_local_position(ci.code.c_str());
        double price = 0;
        double midv = _coordinator ? _coordinator->getLastMid(ci.code) : 0.0;
        if (midv > 0) {
            price = midv;
            has_valid_price = true;
        }

        if (_portfolio) {
            double currentPos = _portfolio->getPosition(ci.code);
            if (std::abs(currentPos - local_net) > 0.01) {
                _portfolio->updatePosition(ci.code, local_net, 0);
                if (price > 0) {
                    _portfolio->markToMarket(ci.code, price);
                }
                WTSLogger::info("UftFutuMmStrategy[{}] Position sync: {} portfolio={} -> source_net={} (source={})",
                                s.id(), ci.code, currentPos, local_net, "local");
            }
            _portfolio->setShadowFromEngine(ci.code,
                                            local_net,
                                            ctx->stra_get_local_closeprofit(ci.code.c_str()),
                                            ctx->stra_get_local_posprofit(ci.code.c_str()));

            // shadow_stale 只在完整持仓重同步核对一致处显式清除
            if (std::abs(_portfolio->getPosition(ci.code) - local_net) <= 0.01)
                _portfolio->resolveShadowStale(ci.code);
        }

        if (price > 0) {
            WTSLogger::info(
                "UftFutuMmStrategy[{}] Contract {} synced: net={}, multiplier={}, tickSize={}, price={:.2f}",
                s.id(), ci.code, local_net, ci.multiplier, ci.tick_size, price);
        } else {
            WTSLogger::warn("UftFutuMmStrategy[{}] Contract {} synced: net={}, NO PRICE (delta will be 0, waiting for first tick)",
                            s.id(), ci.code, local_net);
        }
    }

    // position.membin 持仓已同步入 _portfolio, 按交易日 tdate 幂等重锚 pos_bod 并恢复 anchor_valid。
    // 优先用 on_session_begin 的交易日期 uTDate (_session_tdate): 夜盘跨 00:00 自然日变化时不会误改 pos_bod;
    // 尚无 session 回调时回退 ctx->stra_get_date()。R 内部保证每 tdate 只首次改写 pos_bod。
    if (_portfolio) {
        uint32_t tdate = s._session_tdate.load(std::memory_order_acquire);
        if (tdate == 0)
            tdate = ctx->stra_get_date();
        if (tdate > 0)
            _portfolio->reanchorPosBodAfterSync(tdate);
        else
            _portfolio->reanchorPosBodAfterSync();
    }

    // 同步后检查风控状态
    double totalDelta = _portfolio ? _portfolio->getTotalDelta() : 0.0;
    WTSLogger::info("UftFutuMmStrategy[{}] Total delta after sync: {}", s.id(), totalDelta);

    if (_risk_monitor) {
        if (_risk_monitor->getHaltCategory() != RiskCategory::IRREVERSIBLE) {
            if (!has_valid_price) {
                WTSLogger::info("UftFutuMmStrategy[{}] No price yet, resuming quoting (risk will activate on first tick)", s.id());
            }

            std::vector<RiskViolation> violations;
            _risk_monitor->checkRiskLimits(_portfolio.get(), violations);
            if (violations.empty()) {
                if (_coordinator && !s._startup_aborted.load(std::memory_order_acquire)) {
                    s.syncArbManagerWithHaltRecovery();
                    RiskResume::apply(_trading_state, *_risk_monitor, _coordinator->riskWiden(), _async_arb.get(),
                                      "channel-ready", s._spread_arb_manager.get());
                    s.syncArbManagerWithHaltRecovery();
                    WTSLogger::info("UftFutuMmStrategy[{}] Trading resumed after channel ready (risk normalized)", s.id());
                }
            } else {
                bool has_position_breach = false;
                for (const auto& v : violations) {
                    if (v.type == RiskLimitType::POSITION_NET) {
                        has_position_breach = true;
                        ContractState breached_buf;
                        const ContractState* breached =
                            _portfolio->getPositionBreachedSnapshot(breached_buf) ? &breached_buf : nullptr;
                        if (breached && _portfolio) {
                            double reduction = _portfolio->getPositionReductionToLimit(*breached);
                            if (reduction != 0) {
                                std::string breached_code = breached->code;
                                double qty = _liquidator.reduceContract(ctx,
                                                                        breached_code,
                                                                        std::abs(reduction),
                                                                        1,
                                                                        "AUTO REDUCE position breach (channel ready)");
                                if (qty <= 0) {
                                    WTSLogger::warn("UftFutuMmStrategy[{}] AUTO REDUCE skipped: {} reduction={} (price "
                                                    "invalid or no position)",
                                                    s.id(), breached_code, reduction);
                                }
                            }
                        }
                        break;
                    }
                }

                if (!has_position_breach) {
                    WTSLogger::warn("UftFutuMmStrategy[{}] channel ready but risk still exists, keeping halted state", s.id());
                } else {
                    WTSLogger::info("UftFutuMmStrategy[{}] Auto position reduction triggered, will retry after trade", s.id());
                }

                if (_risk_monitor->isTradingHalted())
                    _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
            }
        } else {
            WTSLogger::warn("UftFutuMmStrategy[{}] channel ready but trading remains halted (IRREVERSIBLE)", s.id());
        }
    } else {
        if (!s._startup_aborted.load(std::memory_order_acquire))
            _trading_state.resumeFromRisk();
    }

    // 19.30-A4 + CORE-07: 恢复评估全部完成后一次性最终裁定 arb enabled (消除开头提前复活的窗口期):
    //   配置未启用 spread_arbitrage / 停机中 / 启动中止 / EMERGENCY 禁用未解除 -> 保持 false; 否则开启。
    if (_async_arb) {
        const bool trading_halted = (_risk_monitor && _risk_monitor->isTradingHalted());
        const bool manager_enabled_ok = (!s._spread_arb_manager || s._spread_arb_manager->isEnabled()) &&
                                        !s._arb_disabled_by_emergency.load(std::memory_order_acquire);
        const bool want_enabled = s._config.modules.use_spread_arbitrage &&
                                  !trading_halted &&
                                  !s._startup_aborted.load(std::memory_order_acquire) &&
                                  !s._shutting_down.load(std::memory_order_acquire) &&
                                  manager_enabled_ok;
        _async_arb->setEnabled(want_enabled);
        if (!want_enabled && trading_halted)
            WTSLogger::error("[ARB] keep disabled on channel ready: trading halt active (EMERGENCY revive blocked)");
    }

    WTSLogger::info("UftFutuMmStrategy[{}] channel ready", s.id());
}

void FutuRuntimeOps::onSessionBegin(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx, uint32_t uTDate)
{
    if (s._shutting_down.load(std::memory_order_acquire))
        return;
    auto& _risk_monitor = s._risk_monitor;
    auto& _portfolio = s._portfolio;
    auto& _trading_state = s._trading_state;
    auto& _order_error_count = s._order_error_count;
    auto& _quoting_paused_since = s._quoting_paused_since;
    auto& _arb_bridge = s._arb_bridge;
    auto& _closeout_orch = s._closeout_orch;
    auto& _async_arb = s._async_arb;
    auto& _config = s._config;
    auto& _stp = s._stp;
    auto& _quoters = s._quoters;

    s._session_tdate.store(uTDate, std::memory_order_release);

    if (_risk_monitor)
        _risk_monitor->resetDaily();
    if (_portfolio) {
        _portfolio->resetDailyPnl();
        // 2026-12-22: 实盘 resetDailyPnl 早于 membin 持仓恢复, 标记恢复窗口 pending, 由 onChannelReady 重锚解除;
        // CORE-14 回测: on_channel_ready 只在启动调一次, 后续每日 on_session_begin 无二次同步清 pending ->
        // 回测不置 restore pending, 并用当前已有持仓直接对齐 pos_bod (preclose 仍由数据源 pre_close 决定, 绝不伪造)。
        if (!s._is_backtest)
            _portfolio->markPositionRestorePending();
        else
            _portfolio->reanchorPosBodAfterSync(uTDate > 0 ? uTDate : (ctx ? ctx->stra_get_date() : 0));
    }
    if (s._perf_analyzer)
        s._perf_analyzer->resetDaily();
    if (_risk_monitor)
        _risk_monitor->resetCloseout(true); // 重置收盘前平仓状态(强制)

    // P1-1: reset() clears phase+qphase+blocks for new session (恢复 onSessionEnd 的 session 暂停相位)
    _trading_state.reset();

    _order_error_count = 0;
    _quoting_paused_since = 0;
    s._error_pause_streak.store(0, std::memory_order_release);
    s._last_order_error_steady_ms.store(0, std::memory_order_release);
    s._rejected_ids_fifo.clear();
    s._rejected_ids_set.clear();
    s._ack_ids_fifo.clear();
    s._ack_ids_set.clear();

    s._backlog_offset_min_ms = std::numeric_limits<int64_t>::max();

    _arb_bridge.resetSession();
    _closeout_orch.resetSession();

    if (s._spread_arb_manager)
        s._spread_arb_manager->reset();
    if (s._coordinator)
        s._coordinator->resetSession();

    // B4-11: onSessionEnd 已改为只 setEnabled(false) 不 stop/join 线程, 线程持续存活;
    // 新 session 此处无需也不能靠反复 start 复活 (start 对存活线程幂等空操作), 直接按风控状态恢复 enabled。
    if (_async_arb) {
        if (_config.modules.use_async_arb_thread && !s._startup_aborted.load(std::memory_order_acquire)) {
            _async_arb->start(); // _running=true 时立即返回 (幂等); 启动失败态不拉起 arb 线程
            WTSLogger::info("AsyncArbitrageExecutor: async mode (arb thread running)");
        } else {
            WTSLogger::info("AsyncArbitrageExecutor: sync mode (arb thread disabled by config)");
        }
        const bool risk_halted = (_risk_monitor && _risk_monitor->isTradingHalted());
        const bool emg_disabled = s._arb_disabled_by_emergency.load(std::memory_order_acquire);
        _async_arb->setEnabled(!s._startup_aborted.load(std::memory_order_acquire) && !risk_halted && !emg_disabled);
        s.syncArbManagerWithHaltRecovery();
    }

    if (_stp) {
        _stp->clear();
    }

    // R3 v2: BilateralStats Per-Quoter session start
    {
        uint32_t uTime_HHMM = ctx ? ctx->stra_get_time() : 0;
        for (auto& [code, quoter] : _quoters) {
            if (!quoter)
                continue;
            auto& stats = quoter->getBilateralStats();
            if (stats.hasSessionInfo())
                stats.onSessionStart(uTime_HHMM);
        }
        if (s._coordinator && ctx) {
            uint32_t now_hhmm = ctx->stra_get_time();
            if (now_hhmm >= 10000)
                now_hhmm /= 100;
            uint32_t seed_tdate = StrategyCoordinator::tradingDateOf(ctx->stra_get_date(), now_hhmm);
            s._coordinator->seedBilateralStatsFromFile(seed_tdate);
        }
    }

    WTSLogger::info("UftFutuMmStrategy[{}] session begin: {}", s.id(), uTDate);
}

void FutuRuntimeOps::onSessionEnd(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx, uint32_t uTDate)
{
    if (s._shutting_down.load(std::memory_order_acquire))
        return;
    auto& _trading_state = s._trading_state;
    auto& _async_arb = s._async_arb;
    auto& _quoters = s._quoters;
    auto& _stp = s._stp;
    auto& _perf_analyzer = s._perf_analyzer;
    auto& _portfolio = s._portfolio;
    auto& _closeout_orch = s._closeout_orch;
    auto& _exchange_time_ms = s._exchange_time_ms;
    auto& _mon_bridge = s._mon_bridge;
    auto& _order_router = s._order_router;

    // 可恢复的 session 暂停清理 (B4-11 / §4.4):
    //   本函数在 _cb_mtx 内执行 —— 原 _async_arb->stop() 内含 join, arb 线程若正等 _cb_mtx 会死锁,
    //   且线程 join 后进程内无人重新 start 永久死亡 (B4-11)。
    //   现只做可恢复停用: setEnabled(false) (不 join 不杀线程), 撤 quoter 挂单与 router ARBITRAGE 在途单;
    //   报价相位进 CLOSEOUT (恢复路径: 下一 onSessionBegin 的 _trading_state.reset() + setEnabled(true),
    //   或 closeout 跨 section 复位 consumeSessionResumeReady -> exitToQuoting)。真正 stop/join 统一在析构函数做。
    _trading_state.enterCloseout();

    if (_async_arb) {
        _async_arb->setEnabled(false);
    }

    // 撤销所有 MM 做市委托
    for (auto& [code, quoter] : _quoters) {
        if (quoter)
            quoter->cancelAll(ctx);
    }
    // 撤 router 非 closeout 的 arb 在途单 (豁免 CLOSEOUT, 不盲清 tracker 活单槽)
    if (_order_router && ctx) {
        _order_router->cancelAllBySource(ctx, Source::ARBITRAGE);
    }

    if (_stp) {
        _stp->clear();
    }

    // R3 v2: BilateralStats Per-Quoter 输出
    {
        uint32_t uTime_HHMM = ctx ? ctx->stra_get_time() : 0;
        uint32_t sec_in_min = ctx ? (ctx->stra_get_secs() / 1000) : 0;
        for (auto& [code, quoter] : _quoters) {
            if (!quoter)
                continue;
            auto& stats = quoter->getBilateralStats();
            if (!stats.hasSessionInfo())
                continue;
            stats.onSessionEnd(uTime_HHMM, sec_in_min);
            WTSLogger::info("[BILATERAL_STATS] {} | {}", code, stats.formatString());
        }
    }

    if (_perf_analyzer) {
        auto metrics = _perf_analyzer->getMetrics();
        WTSLogger::info("[PERF] session={} | pnl={:.2f}(unreal={:.2f}) | vol={} trades={} | "
                        "spread_captured={:.4f} capture_rate={:.2f}% | fill_rate={:.2f}% | "
                        "max_dd={:.2f} sharpe={:.2f} win={:.2f}% | adverse={:.4f} real_adv/vol={:.4f} tox_events={} | "
                        "alpha_acc={:.2f}% alpha_pnl={:.2f} | avg_inv={:.1f} turnover={:.2f}",
                        uTDate,
                        metrics.total_pnl,
                        metrics.unrealized_pnl,
                        metrics.total_volume,
                        metrics.total_trades,
                        metrics.avg_spread_captured,
                        metrics.spread_capture_rate * 100,
                        metrics.fill_rate * 100,
                        metrics.max_drawdown,
                        metrics.sharpe_ratio,
                        metrics.win_rate * 100,
                        metrics.adverse_ratio,
                        metrics.real_adverse_per_vol,
                        metrics.toxicity_events,
                        metrics.alpha_accuracy * 100,
                        metrics.alpha_pnl_per_trade,
                        metrics.avg_inventory,
                        metrics.inventory_turnover);
    }

    WTSLogger::info("UftFutuMmStrategy[{}] session end: {}, Delta: {}", s.id(), uTDate,
                    _portfolio ? _portfolio->getTotalDelta() : 0.0);

    _closeout_orch.finalizeAtSessionEnd(_exchange_time_ms > 0 ? _exchange_time_ms.load(std::memory_order_acquire)
                                                              : TimeUtils::getLocalTimeNow());

    if (ctx)
        _mon_bridge.onSessionEnd(ctx, uTDate);
}

void FutuRuntimeOps::onEntrust(
    UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx, uint32_t localid, bool bSuccess, const char* message)
{
    if (s._shutting_down.load(std::memory_order_acquire))
        return;

    auto& _trading_state = s._trading_state;
    auto& _order_error_count = s._order_error_count;
    auto& _main_ctx = s._main_ctx;
    auto& _quoters = s._quoters;
    auto& _quoting_paused_since = s._quoting_paused_since;
    auto& _config = s._config;
    auto& _exchange_time_ms = s._exchange_time_ms;
    auto& _order_tracker = s._order_tracker;
    auto& _order_router = s._order_router;
    auto& _async_arb = s._async_arb;
    auto& _arb_bridge = s._arb_bridge;
    auto& _performance_monitor = s._performance_monitor;

    // 策略层绝不解析柜台错误码 (ErrCode) 或 message 文本, 拒单伴生识别只用 localid FIFO 集合与 bool bSuccess。
    wtp::IUftStraCtx* eff_ctx = ctx ? ctx : _main_ctx;

    //============================================================
    // 1. 拒单通用登记与来源查询 (必须在 finalizeOrder / router onOrderDone 抹掉来源映射之前!)
    //============================================================
    bool is_closeout_order = false;
    if (!bSuccess) {
        if (futu::isValidLocalId(localid)) {
            s.recordRejectLocalId(localid); // 有界 4096 FIFO 伴生集合
            s._last_order_error_steady_ms.store(
                s._error_decay_replay_clock ? s._exchange_time_ms.load(std::memory_order_acquire) : futu::steadyNowMs(),
                std::memory_order_release);
        }
        is_closeout_order =
            ((_order_router && _order_router->isOrderFromSource(localid, Source::CLOSEOUT)) ||
             (s._closeout_executor && s._closeout_executor->isTrackedOrder(localid)));

        // closeout 拒单通知: 只要 !bSuccess 即调用 (Orchestrator 内部二次确认 belongs_closeout 并立即释放
        // executor inflight; 内部拒单计数 _closeout_entrust_reject_count 也只对 closeout 单递增)。
        s._closeout_orch.notifyEntrustFailed(localid);
    }

    //============================================================
    // 2. 死单通用资源清理前移 (RISK_HALTED / closeout 拒单同样无条件完成)
    //============================================================
    if (!bSuccess) {
        // 2a. 先标 tracker REJECTED pending_cancel: 防 quoter->onOrder 内部 untrack 按非 pending_cancel 计入
        //     orders_filled (fill_rate 虚高 bug); markPendingCancel 对未知 id 幂等 no-op。
        if (_order_tracker)
            _order_tracker->markPendingCancel(localid, CancelReason::REJECTED);

        // 2b. quoter 死 id 槽清理 (原仅 if (_main_ctx) 才清 —— _main_ctx 为空时也清理槽位, uTime=0 跳过统计更新)
        {
            uint32_t uTime = eff_ctx ? eff_ctx->stra_get_time() : 0;
            uint32_t secs = eff_ctx ? (eff_ctx->stra_get_secs() / 1000) : 0;
            for (auto& [code, quoter] : _quoters) {
                if (quoter && quoter->isMyOrder(localid)) {
                    quoter->onOrder(localid, true, 0, uTime, secs);
                    break;
                }
            }
        }

        // 2c. arb pair tag 清理 (即使 RISK_HALTED 也清 tag 防泄漏; 非 RISK_HALTED 保留原撤同 pair + 残腿标记)
        if (_async_arb) {
            std::string pair_id;
            if (_async_arb->consumePairTag(localid, pair_id)) {
                if (_trading_state.qphase != QuotingPhase::RISK_HALTED) {
                    WTSLogger::warn("Arb order REJECTED: localid={}, pair={}, canceling pair orders", localid, pair_id);
                    if (_order_router && eff_ctx)
                        _order_router->cancelByPair(eff_ctx, pair_id);
                    _arb_bridge.markLegRejected(pair_id, 0);
                }
                _async_arb->onOrderFinalized(localid); // 抹掉 localid->pair tag, 迟到 on_order 不再重复处理腿取消
            }
        }

        // 2d. M1/M2 统一幂等 finalize —— 全程只调这一次 (tracker 若已在 quoter 中 untrack 则此处 no-op; router 清活跃表/来源)
        finalizeOrder(s, localid);
    }

    //============================================================
    // 3. RISK_HALTED / 启动中止 / closeout 单: 已完成全部资源清理与 closeout 释放, 直接返回
    //    (不增加 MM _order_error_count, 不切 MM quoter phase)
    //============================================================
    if (_trading_state.qphase == QuotingPhase::RISK_HALTED ||
        s._startup_aborted.load(std::memory_order_acquire) ||
        is_closeout_order) {
        WTSLogger::warn("UftFutuMmStrategy[{}] on_entrust (success={}) cleaned & ignored for MM error state "
                        "(qphase={}, closeout={}, aborted={})",
                        s.id(), bSuccess, static_cast<int>(_trading_state.qphase.load()), is_closeout_order,
                        s._startup_aborted.load());
        return;
    }

    //============================================================
    // 4. bSuccess=true: 实盘框架从不下发 on_entrust(true) (实盘以 on_order 首回报确认, 见 onOrderEvent);
    //    此分支仅兼容回测 mocker。ORDER_TO_ACK 用首 ack 去重集合保证与 onOrderEvent 不会双记。
    //============================================================
    if (bSuccess) {
        // 统一按 localid 首 ack 去重 (回测 mocker 若同时发 on_entrust(true) 和 on_order 也只记一次 ORDER_TO_ACK)
        bool first_ack = false;
        if (s._ack_ids_set.insert(localid).second) {
            s._ack_ids_fifo.push_back(localid);
            static constexpr size_t kAckFifoCap = 8192;
            while (s._ack_ids_fifo.size() > kAckFifoCap) {
                s._ack_ids_set.erase(s._ack_ids_fifo.front());
                s._ack_ids_fifo.pop_front();
            }
            first_ack = true;
        }
        _order_error_count.store(0, std::memory_order_release);
        if (first_ack && _performance_monitor && _order_tracker) {
            const uint64_t place_ns = _order_tracker->getPlaceSteadyNs(localid);
            const uint64_t now_ns = futu::steadyNowNs();
            if (place_ns > 0 && now_ns >= place_ns && (now_ns - place_ns) < 10ULL * 1000000000ULL)
                _performance_monitor->recordOrderToAck(now_ns - place_ns);
        }
        if (eff_ctx) {
            uint32_t uTime = eff_ctx->stra_get_time();
            uint32_t secs = eff_ctx->stra_get_secs() / 1000;
            for (auto& [code, quoter] : _quoters) {
                if (quoter && quoter->isMyOrder(localid)) {
                    quoter->onEntrustAck(localid, uTime, secs);
                    break;
                }
            }
        }
        if (_trading_state.tryResumeFrom(QuotingPhase::ERROR)) {
            _quoting_paused_since = 0;
            WTSLogger::info("UftFutuMmStrategy[{}] Quoting resumed after successful order", s.id());
        }
        return;
    }

    //============================================================
    // 5. 非 RISK_HALTED 的普通 MM/其它拒单: 错误计数 + 首次进入 ERROR 闩锁 (CORE-03-3)
    //============================================================
    const uint32_t cur_err = _order_error_count.fetch_add(1, std::memory_order_acq_rel) + 1;
    const uint32_t threshold = _config.order_control.order_error_threshold > 0
                                   ? _config.order_control.order_error_threshold : 10u;
    const char* errMsg = message ? message : "";

    if (cur_err >= threshold) {
        // 闩锁: 仅 qphase != ERROR 时写 paused_since / set(ERROR) / cancelAll 并累加熔断轮数;
        // 已在 ERROR 期间的新拒单只累加 _order_error_count, 绝不重刷 _quoting_paused_since 顺延退避起点。
        if (_trading_state.qphase != QuotingPhase::ERROR) {
            if (_trading_state.setQuotingPhaseWithErrorOrigin(QuotingPhase::ERROR, TradingState::ERR_ORIGIN_ORDER_REJECT)) {
                const uint32_t streak = s._error_pause_streak.fetch_add(1, std::memory_order_acq_rel) + 1;
                _quoting_paused_since =
                    (s._is_backtest || _exchange_time_ms > 0)
                        ? _exchange_time_ms.load(std::memory_order_acquire)
                        : static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
                WTSLogger::error("UftFutuMmStrategy[{}] Quoting ERROR-PAUSED (count={}/threshold={}, streak={}) "
                                 "localid={} -> exponential-backoff auto-resume",
                                 s.id(), cur_err, threshold, streak, localid);
                if (eff_ctx) {
                    for (auto& [code, quoter] : _quoters)
                        if (quoter)
                            quoter->cancelAll(eff_ctx);
                }
            } else {
                WTSLogger::error("UftFutuMmStrategy[{}] Order FAILED (count={}/threshold={}) localid={} "
                                 "but set(ERROR) rejected by TS guard: error={}",
                                 s.id(), cur_err, threshold, localid, errMsg);
            }
        } else {
            WTSLogger::warn("UftFutuMmStrategy[{}] order error while already in ERROR (count={}, paused_since unchanged)",
                            s.id(), cur_err);
        }
    } else {
        WTSLogger::error("UftFutuMmStrategy[{}] Order FAILED (count={}/{}): localid={}, error={} (below threshold, counting only)",
                         s.id(), cur_err, threshold, localid, errMsg);
    }
}

void FutuRuntimeOps::onOrderEvent(UftFutuMmStrategy& strat,
                                  wtp::IUftStraCtx* ctx,
                                  uint32_t localid,
                                  const char* stdCode,
                                  bool isLong,
                                  uint32_t offset,
                                  double totalQty,
                                  double leftQty,
                                  double price,
                                  bool isCanceled)
{
    if (strat._shutting_down.load(std::memory_order_acquire))
        return;

    auto& _quoters = strat._quoters;
    auto& _stp = strat._stp;
    auto& _closeout_orch = strat._closeout_orch;
    auto& _order_router = strat._order_router;
    auto& _async_arb = strat._async_arb;
    auto& _arb_bridge = strat._arb_bridge;
    auto& _performance_monitor = strat._performance_monitor;
    auto& _order_tracker = strat._order_tracker;

    const uint32_t time_hhmm = ctx ? ctx->stra_get_time() : 0;
    const uint32_t ssmmm = ctx ? ctx->stra_get_secs() : 0;
    const uint32_t s = ssmmm / 1000;
    uint64_t now_ms = strat._exchange_time_ms > 0 ? strat._exchange_time_ms.load(std::memory_order_acquire)
                                                  : TimeUtils::getLocalTimeNow();

    // ---- CORE-03: 在 quoter->onOrder (内部会 untrack tracker) 之前读取归属与单调时间戳 ----
    const bool is_tracked_mm = (_order_tracker && _order_tracker->isTrackedMMOrder(localid));
    uint64_t place_steady_ns = 0;
    uint64_t cancel_steady_ns = 0;
    if (_order_tracker && (is_tracked_mm || isCanceled)) {
        place_steady_ns = _order_tracker->getPlaceSteadyNs(localid);
        cancel_steady_ns = _order_tracker->getCancelSteadyNs(localid);
    }

    // 拒单伴生伪撤单终态识别 (只用 localid FIFO 集合, 绝不解析错误码/文本):
    // 柜台/网关拒单后会补发一条 isCanceled=true 的 on_order; 若不当成正常撤成, 会重复计数撤单/补挂/撤 arb 对腿。
    const bool is_reject_companion = (isCanceled && strat.consumeRejectLocalId(localid));

    // B4-07: 删除原收到 isCanceled 回报时的 _risk_monitor->recordCancel() —— 回报不是发撤请求,
    // 且会把拒单伪撤/FAK 自动撤混入撤单速率; 撤单速率改由 S 实际发撤处 recordCancelRequest() 记录。

    const uint64_t now_steady_ns = futu::steadyNowNs();

    // 撤单终态 CANCEL_TO_ACK: 用 tracker 首次撤单单调时刻 getCancelSteadyNs (重试不刷新),
    // 拒单伴生伪撤 / FAK 自动撤 (cancel_steady_ns==0 非本方发撤) 不计。
    if (isCanceled && !is_reject_companion && _performance_monitor &&
        cancel_steady_ns > 0 && now_steady_ns >= cancel_steady_ns) {
        const uint64_t diff_ns = now_steady_ns - cancel_steady_ns;
        if (diff_ns > 0 && diff_ns < 60ULL * 1000000000ULL)
            _performance_monitor->recordCancelToAck(diff_ns);
    }

    // 正常 MM 单首次合法 on_order 回报: 记一次 ORDER_TO_ACK (单调差 <10s), 非拒单伴生的正常挂单回报清零错误计数。
    // (替代实盘从不调用的 on_entrust(true) 分支 —— 实盘引擎从不下发 bSuccess=true 的 entrust 回调。)
    if (is_tracked_mm && !is_reject_companion) {
        if (strat._ack_ids_set.insert(localid).second) {
            strat._ack_ids_fifo.push_back(localid);
            static constexpr size_t kAckFifoCap = 8192;
            while (strat._ack_ids_fifo.size() > kAckFifoCap) {
                strat._ack_ids_set.erase(strat._ack_ids_fifo.front());
                strat._ack_ids_fifo.pop_front();
            }
            if (_performance_monitor && place_steady_ns > 0 && now_steady_ns >= place_steady_ns) {
                const uint64_t diff_ns = now_steady_ns - place_steady_ns;
                if (diff_ns > 0 && diff_ns < 10ULL * 1000000000ULL)
                    _performance_monitor->recordOrderToAck(diff_ns);
            }
            if (!isCanceled) {
                strat._order_error_count.store(0, std::memory_order_release);
            }
        }
    }

    // 更新 Quoter 订单状态 (内部会从 UnifiedOrderTracker 移除; 拒单伴生单若槽位已在 onEntrust 清掉则此处幂等无操作)
    uint32_t uTime_HHMM = time_hhmm;
    uint32_t sec_in_min = s;
    bool routed = false;
    if (_order_tracker) {
        UnifiedOrderInfo oi;
        if (_order_tracker->getOrderInfoCopy(localid, oi)) {
            auto qit = _quoters.find(oi.code);
            if (qit != _quoters.end() && qit->second && qit->second->isMyOrder(localid)) {
                uint64_t _ow_t0 = futu::TscClock::calibrated() ? futu::TscClock::now() : 0;
                qit->second->onOrder(localid, isCanceled, leftQty, uTime_HHMM, sec_in_min);
                if (_performance_monitor && _ow_t0 > 0)
                    _performance_monitor->recordOrderCbWait(futu::TscClock::toNs(futu::TscClock::now() - _ow_t0));
                routed = true;
            }
        }
    }
    if (!routed) {
        for (auto& [code, quoter] : _quoters) {
            if (quoter && quoter->isMyOrder(localid)) {
                uint64_t _ow_t0 = futu::TscClock::calibrated() ? futu::TscClock::now() : 0;
                quoter->onOrder(localid, isCanceled, leftQty, uTime_HHMM, sec_in_min);
                if (_performance_monitor && _ow_t0 > 0)
                    _performance_monitor->recordOrderCbWait(futu::TscClock::toNs(futu::TscClock::now() - _ow_t0));
                break;
            }
        }
    }

    // 1A② / 复核 B-07 修复: live 撤成终态事件驱动补挂仅限 [本 MM 单 + 非拒单伴生 + 非本策略主动撤]。
    // arb/router/强平减仓撤成、Quoter 主动撤 (含 pause_quoting / 价格保护 / 主动 cancelAll) 一律不在撤成回调补挂,
    // 由各自 owner 或下一拍 processQuoting 负责 —— 杜绝 pause_quoting 撤单被撤成回调补挂回的振荡与非 MM 白算。
    bool is_self_cancel = false;
    if (isCanceled && !is_reject_companion) {
        for (const auto& kv : _quoters) {
            if (kv.second && kv.second->isSelfCancelledId(localid)) {
                is_self_cancel = true;
                break;
            }
        }
    }
    if (isCanceled && is_tracked_mm && !is_reject_companion && !is_self_cancel && !strat._is_backtest &&
        !strat._startup_aborted.load(std::memory_order_acquire) && strat._coordinator) {
        strat._coordinator->requoteAfterFill(ctx, stdCode, now_ms, false /*from_fill*/);
    }

    if ((isCanceled || leftQty == 0) && _stp)
        _stp->untrackOrder(localid);

    // closeout 订单跟踪: 必须在 router onOrderDone 抹来源之前调用 (保持原有调用点, 不重复调 executor)
    _closeout_orch.onOrderEvent(ctx, localid, stdCode, isCanceled, leftQty, now_ms);

    if (!isCanceled && leftQty > 0 && _order_tracker && _order_router &&
        _order_router->isOrderFromSource(localid, Source::ARBITRAGE)) {
        _order_tracker->updateOrderQty(localid, leftQty);
    }

    if ((isCanceled || leftQty == 0) && _order_router)
        _order_router->onOrderDone(localid);

    if ((isCanceled || leftQty == 0) && _async_arb) {
        // 拒单伴生伪撤: 不触发重复 arb 腿取消回调 onLegCancelled (onEntrust(false) 已撤同 pair + markLegRejected);
        // pair tag 仍幂等 onOrderFinalized 清掉防残留。
        if (isCanceled && !is_reject_companion) {
            std::string pair_id;
            if (_async_arb->consumePairTag(localid, pair_id)) {
                _arb_bridge.onLegCancelled(ctx, pair_id);
            }
        }
        _async_arb->onOrderFinalized(localid);
    }
}

void FutuRuntimeOps::onChannelLost(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx)
{
    if (s._shutting_down.load(std::memory_order_acquire))
        return;
    auto& _channel_ready = s._channel_ready;
    auto& _trading_state = s._trading_state;
    auto& _quoting_paused_since = s._quoting_paused_since;
    auto& _exchange_time_ms = s._exchange_time_ms;
    auto& _quoters = s._quoters;
    auto& _risk_monitor = s._risk_monitor;
    auto& _portfolio = s._portfolio;
    auto& _async_arb = s._async_arb;

    _channel_ready = false;
    s._channel_lost_since_ms = TimeUtils::getLocalTimeNow();
    s._last_channel_dark_warn_ms = 0;

    // 1. 立即暂停所有交易和报价
    _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
    _quoting_paused_since =
        (s._is_backtest || _exchange_time_ms > 0)
            ? _exchange_time_ms.load(std::memory_order_acquire)
            : static_cast<uint64_t>(TimeUtils::getLocalTimeNow());

    // 2. 发出 MM 撤单请求 (断连时无法保证立即成交/撤成, 槽位保留至回报或恢复同步)
    size_t mm_order_refs = 0;
    for (auto& [code, quoter] : _quoters) {
        if (quoter) {
            if (s._order_tracker)
                mm_order_refs += s._order_tracker->getOrderIdsForContract(code).size();
            quoter->cancelAll(ctx);
        }
    }

    if (_risk_monitor) {
        _risk_monitor->haltTrading(RiskCategory::REVERSIBLE, _portfolio ? _portfolio->getTotalPnL() : 0);
    }

    if (_async_arb) {
        _async_arb->setEnabled(false);
    }

    if (_portfolio) {
        for (const auto& cs : _portfolio->getAllContractsSnapshot()) {
            WTSLogger::warn(
                "UftFutuMmStrategy[{}] Position snapshot on channel lost: {} pos={:.0f}", s.id(), cs.code, cs.position);
        }
    }

    // 日志如实反映发出了撤单请求而非谎称全部已撤成 (cancelAll 返回 void, 这里如实报告涉及合约与在跟踪委托引用数)
    WTSLogger::error("UftFutuMmStrategy[{}] channel lost: requested MM cancelAll on {} quoter(s) (~{} tracked orders), "
                     "channel_ready=false, trading halted (cancel requests sent, awaiting ack/reconnect)",
                     s.id(), _quoters.size(), mm_order_refs);
}

void FutuRuntimeOps::finalizeOrder(UftFutuMmStrategy& s, uint32_t localid)
{
    auto& _order_tracker = s._order_tracker;
    auto& _order_router = s._order_router;
    auto& _exchange_time_ms = s._exchange_time_ms;

    // M1/M2: 拒单(on_entrust false, 无 on_order 终结回调)的统一清理:
    //   tracker 侧先标 REJECTED 再 untrack — 否则 untrackOrder 按
    //   "非 pending_cancel" 计入 orders_filled -> fill_rate 虚高;
    //   router 侧清活跃表/pair 映射 — 否则 CLOSEOUT 源死单让
    //   CloseoutExecutor 的 inflight 守卫(无超时)永久卡死, 仓位过夜。
    // 两者对不存在 id 均幂等 no-op, quoter 单/router 单统一走此路径。
    if (_order_tracker) {
        _order_tracker->markPendingCancel(localid, CancelReason::REJECTED);
        _order_tracker->untrackOrder(localid, _exchange_time_ms);
    }
    if (_order_router)
        _order_router->onOrderDone(localid);
}

} // namespace futu
