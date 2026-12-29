/*!
 * \file ArbExecutionBridge.cpp
 * \brief 套利执行桥实现 (自 UftFutuMmStrategy 搬移, 逻辑零修改)
 */
#include "arb/ArbExecutionBridge.h"
#include "core/UftFutuMmStrategy.h" // ContractInfo
#include "arb/AsyncArbitrageExecutor.h"
#include "arb/SpreadArbitrageManager.h"
#include "order/OrderRouter.h"
#include "order/OrderIdUtils.h"
#include "order/UnifiedOrderTracker.h"
#include "order/SelfTradePrevention.h"
#include "core/FutuPortfolio.h"
#include "core/TradingState.h"
#include "infra/FutuTime.h"
#include "risk/FutuRiskMonitor.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../Includes/WTSDataDef.hpp"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/TimeUtils.hpp"

namespace futu
{

void ArbExecutionBridge::onTick(wtp::IUftStraCtx* ctx, const char* stdCode, wtp::WTSTickData* tick,
                                                uint64_t now_ms)
{
    RecursiveSpinGuard _g(_lock);
    // v7.1: replay 时钟注入 (stale 对冲清理/时间戳统一基准, 回测可复现)
    // V10-P2-11: relaxed store —— TdSpi 读者经 nowMs() 原子读
    {
        _now_ms.store(now_ms, std::memory_order_relaxed);  // 19.35: 经参数下发, 不再重复转换
    }

    if (!_deps.async_arb)
        return;

    // closeout 活跃平仓期暂停套利 — 新开仓会让 closeout drain (getOrderCount>0) 永不完成,
    // 且 arb 单会被强平单反向成交.
    // V8-A12: 仅在活跃平仓状态 (DRAINING/ASSESSING/EXECUTING) 暂停孤儿腿/推送;
    // COMPLETED/FAILED 后恢复孤儿腿对冲保护残余敞口。
    // B-1: 早退前必须先清排异步订单队列并释放 in_flight（开仓一律丢弃，closeout flattening 期平仓请求也丢弃交 closeout 统一处理），
    // 杜绝原早退 return 导致队列冻结积压、窗口结束后一次性重放陈旧请求。
    const bool closing_flatten = (_deps.risk_monitor && _deps.risk_monitor->isCloseoutFlattening());
    if (!_deps.use_spread_arbitrage || closing_flatten) {
        drainOrdersUnlocked(ctx, now_ms, /*allow_open=*/false, /*allow_close=*/!closing_flatten,
                            /*session_gate_enabled=*/false);
        return;
    }

    // ============================================================
    // 主线程：快速推送 tick 数据到异步队列（~50ns，非阻塞）
    // ============================================================
        // 墙钟注入: tick 自身携带 HHMMSSmmm/yyyymmdd（action_time/action_date）——
    // 实盘=真实时刻, 回测=回放时刻, 双场景正确; 不依赖 ctx->stra_get_time()
    // (生产实测返回 0, 10-14 下午 shadow 时间列全 0 实证)
    _deps.async_arb->pushTick(stdCode, tick->price(), tick->actiontime(), tick->bidprice(0), tick->askprice(0),
                              tick->actiontime() / 1000, tick->actiondate());

    // 从 Portfolio(SSOT) 回填套利 pair 仓位 — 使策略退出/止损分支与
    // 风控仓位检查读到真实仓位.
    if (_deps.arb_manager)
        _deps.arb_manager->refreshPositionsFromPortfolio();

    // B5 fix: cleanup stale hedge entries (opposite leg partially filled then cancelled)
    // 超时条件兜底: original_qty>0 的条目 30s 过期, original_qty==0 的条目 2s 过期
    // (撤单无量标记, 对齐"毫秒~秒级"窗口语义). 不能用 hedged_qty < original_qty:
    // original_qty=0 的条目 erase 要求 original_qty>0 永不满足, 会永久泄漏.
    // B1 根治: 新信号订单提交时 (processPendingOrders) 主动清除 original_qty==0 条目,
    // 消除 2s 窗口内新信号成交被错误对冲的风险.
    // 19.30-A1: 完成判据改 filled_hedged(成交核验); 簿记与 _hedge_fill_index 同生命周期,
    // onTick(Md) 与 onTradeFill(Td) 并发访问 → 收编 _lock (原实现无锁裸奔).
    {
        RecursiveSpinGuard _g(_lock);
        uint64_t now_ms = nowMs() > 0 ? nowMs() : TimeUtils::getLocalTimeNow();
        for (auto it = _arb_hedge_on_fill.begin(); it != _arb_hedge_on_fill.end();) {
            const uint64_t timeout_ms = (it->second.original_qty > 0) ? 30000 : 2000;
            if (it->second.created_time_ms > 0 && now_ms - it->second.created_time_ms > timeout_ms) {
                // 19.30-A1: 到期仍有未成交对冲余量 → 残腿不再有人追单,
                // 由 Portfolio 权威 + MM 库存/skew 统一吸收 (与外部仓同语义), 此处仅留证.
                if (it->second.original_qty > 0 &&
                    it->second.filled_hedged + 1e-9 < it->second.original_qty) {
                    WTSLogger::error("ArbBridge: stale hedge entry EXPIRED with unfilled remainder, pair={}, "
                                     "filled={}/{} submitted={} — residual absorbed by MM inventory",
                                     it->first,
                                     it->second.filled_hedged,
                                     it->second.original_qty,
                                     it->second.hedged_qty);
                } else {
                    WTSLogger::warn("ArbBridge: stale hedge entry expired, pair={}, "
                                    "hedged={}/{}",
                                    it->first,
                                    it->second.hedged_qty,
                                    it->second.original_qty);
                }
                cleanupHedgeTrackingLocked(it->first);
                it = _arb_hedge_on_fill.erase(it);
            } else {
                ++it;
            }
        }
    }

    // ============================================================
    // 主线程：更新 MM 订单状态到异步执行器（用于自成交检测）
    // 世代号门控: 订单集(track/untrack)未变化时跳过快照深拷贝.
    // ============================================================
    if (_deps.stp && _deps.order_tracker) {
        uint64_t gen = _deps.order_tracker->getGeneration();
        if (gen != _last_mm_generation) {
            _last_mm_generation = gen;
            _deps.async_arb->updateMMOrders(
                stdCode, _deps.stp->getMMBuyOrders(stdCode), _deps.stp->getMMSellOrders(stdCode));
        }
    }

    // ============================================================
    // 主线程：处理异步执行器返回的订单请求（执行订单）
    // ============================================================
    // B-1: 开仓受 enabled + phase(QUOTING)/qphase(NORMAL) + 严格交易时段 + 队列驻留年龄硬门；
    // 非 flattening 下纯平仓 (is_close) 不受风控相位与年龄门禁卡死（逃生红线）。
    const bool allow_open =
        _deps.async_arb->isEnabled() && _deps.trading_state &&
        _deps.trading_state->phase.load(std::memory_order_acquire) == MmPhase::QUOTING &&
        _deps.trading_state->qphase.load(std::memory_order_acquire) == QuotingPhase::NORMAL;
    drainOrdersUnlocked(ctx, now_ms, allow_open, /*allow_close=*/true, /*session_gate_enabled=*/true);

    // ============================================================
    // 主线程：处理orphan leg自动对冲
    // ============================================================
    _deps.async_arb->processOrphanLegs(
        // V8-A2: 返回受理状态供 executor 有限重试; 定价只取 leg2 盘口快照
        // (旧 fallback 用 leg1 成交价下 leg2 单, 价格口径错误)
        // 19.30-A1: 受理成功后登记进成交核验簿记 — 受理≠成交,
        // 完成判据 = 对冲单实际成交量累计 (onTradeFill 经 _hedge_fill_index 核验)
        [this, ctx](const std::string& pair_id, const std::string& code, bool is_buy, double qty, bool urgent) -> bool {
            RecursiveSpinGuard _g(_lock); // 簿记与 onTradeFill(TdSpi) 共享, 收编 _lock
            // 从Portfolio获取对手价（对冲方向用对手价确保成交）
            double hedge_price = 0;
            if (_deps.portfolio) {
                ContractState cs_buf;
                const ContractState* cs = _deps.portfolio->getContractSnapshot(code, cs_buf) ? &cs_buf : nullptr;
                if (cs) {
                    // 对冲方向: is_buy → 用ask1买入, !is_buy → 用bid1卖出
                    if (is_buy && cs->ask1 > 0)
                        hedge_price = cs->ask1;
                    else if (!is_buy && cs->bid1 > 0)
                        hedge_price = cs->bid1;
                }
            }

            // urgent时加1个tick确保成交（模拟市价）
            if (urgent) {
                double tick = 0;
                for (const auto& ci : *_deps.contract_infos) {
                    if (ci.code == code) {
                        tick = ci.tick_size;
                        break;
                    }
                }
                if (tick > 0) {
                    hedge_price = is_buy ? hedge_price + tick : hedge_price - tick;
                }
            }

            // 价格保护: hedge_price必须>0
            if (hedge_price <= 0) {
                WTSLogger::warn("OrphanLeg hedge DEFER: {} no valid quote yet, will retry", code);
                return false;
            }

            // 通过OrderRouter下单（Source::HEDGING）
            if (_deps.order_router) {
                OrderSubmitResult result;
                if (is_buy) {
                    result = _deps.order_router->submitBuy(ctx, code.c_str(), hedge_price, qty, Source::HEDGING);
                } else {
                    result = _deps.order_router->submitSell(ctx, code.c_str(), hedge_price, qty, Source::HEDGING);
                }

                if (!result.localids.empty()) {
                    WTSLogger::info("OrphanLeg HEDGE {} {} {}@{} via OrderRouter{}",
                                    is_buy ? "BUY" : "SELL",
                                    code,
                                    qty,
                                    hedge_price,
                                    urgent ? " [URGENT]" : "");
                }
                if (result.rejected) {
                    WTSLogger::warn("OrphanLeg hedge rejected - invalid price: {}", code);
                }
                if (result.rate_limited) {
                    WTSLogger::warn("OrphanLeg hedge rate limited: {}", code);
                }
                if (result.self_trade_blocked) {
                    WTSLogger::warn("OrphanLeg hedge self-trade blocked: {}", code);
                }
                // V8-A2: 拒绝/限流/自成交拦截/未受理 → false 触发 executor 重试
                if (result.rejected || result.rate_limited || result.self_trade_blocked || result.localids.empty())
                    return false;

                // 19.30-A1: 受理成功 → 登记成交核验簿记 (完成判据=实际成交,
                // 残余由 30s stale 兜底 + MM 库存吸收)
                {
                    auto& st = _arb_hedge_on_fill[pair_id];
                    if (st.original_qty <= 0 || qty > st.original_qty)
                        st.original_qty = qty;
                    st.hedged_qty += qty;
                    if (st.created_time_ms == 0)
                        st.created_time_ms = nowMs() > 0 ? nowMs() : TimeUtils::getLocalTimeNow();
                    noteHedgeOrderLocked(pair_id, result.localids);
                }
            } else {
                // V8-R6/P2-5: 删除 ctx 直调 fallback —— 该分支产生完全绕过
                // Router/Tracker 的裸单(无来源标记/无在途统计/无自成交检查),
                // 且 validateDeps 已保证 order_router 非空, 此分支不可达。
                // 保留即地雷: 未来依赖变更后产生账本外订单。fail-fast + 触发重试。
                WTSLogger::error("OrphanLeg hedge DROPPED: order_router null (unreachable, "
                                 "deps validation guarantees non-null) — code={} qty={}",
                                 code,
                                 qty);
                return false;
            }

            // 记录到风险监控
            if (_deps.risk_monitor) {
                _deps.risk_monitor->recordOrder();
            }
            return true;
        },
        // 传入当前组合delta_ratio，用于动态调整对冲超时
        [this]() -> double {
            if (!_deps.portfolio)
                return 0.0;
            return _deps.portfolio->getRawPortfolioDeltaUtilization(); // abs(total_delta)/max_delta (原始口径, 单一定义)
        }());

    // ============================================================
    // in_flight timeout 清理: 撤掉超时 pair 的未成交套利挂单
    // 防止: leg1 成交 + leg2 挂单超时 → in_flight 清零 → 新信号发出
    //       但 leg2 仍在场上 → 可能重复建仓
    // ============================================================
    if (_deps.arb_manager && _deps.order_router) {
        // V10-P2-10: timed_out 携带通道标记, cancelByPair 按通道过滤 ——
        // open 超时清理不再误撤同 pair 在飞的 close 止损单 (双通道并发场景)
        std::vector<std::pair<std::string, bool>> timed_out;
        if (_deps.arb_manager->popTimedOutPairs(timed_out)) {
            for (const auto& [pair_id, is_close] : timed_out) {
                WTSLogger::warn("Arb in_flight timeout cleanup: pair={}, channel={}, canceling pending arb orders",
                                pair_id,
                                is_close ? "close" : "open");
                _deps.order_router->cancelByPair(ctx, pair_id, is_close ? 2 : 1); // A7 + V10-P2-10
            }
        }

        // B5: 过冲 pair 撤单 (sign-flip 触发, 与超时清理同模式轮询; 恒为 close 通道)
        std::vector<std::string> overshoot;
        if (_deps.arb_manager->popOvershootPairs(overshoot)) {
            for (const auto& pair_id : overshoot) {
                WTSLogger::error("Arb OVERSHOOT cleanup: pair={}, canceling pending arb orders", pair_id);
                _deps.order_router->cancelByPair(ctx, pair_id, 2); // V10-P2-10: close 通道
            }
        }
    }
}

void ArbExecutionBridge::drainQueueOnly(wtp::IUftStraCtx* ctx, uint64_t now_ms)
{
    RecursiveSpinGuard _g(_lock);
    _now_ms.store(now_ms, std::memory_order_relaxed);
    if (!_deps.async_arb)
        return;
    // 外层 closeout/小节休市/启动中止/开关关闭跳过窗口：开仓与平仓 arb 请求均不入交易所（由对应主流程接管），
    // 全部弹空并释放 in_flight，杜绝恢复后重放。
    drainOrdersUnlocked(ctx, now_ms, /*allow_open=*/false, /*allow_close=*/false, /*session_gate_enabled=*/false);
}

void ArbExecutionBridge::drainOrdersUnlocked(wtp::IUftStraCtx* ctx, uint64_t now_ms, bool allow_open, bool allow_close,
                                             bool session_gate_enabled)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.async_arb)
        return;

    _deps.async_arb->processPendingOrders(
        [this, ctx, allow_open, allow_close, session_gate_enabled](const ArbOrderRequest& order) {
            const std::string code_str(order.code.c_str());
            const std::string pair_str(order.pair_id.c_str());
            bool pass = true;
            const char* drop_reason = "";
            uint64_t age_ms = 0;

            if (order.is_close) {
                // 纯平仓逃生：仅在 allow_close=false（活跃 closeout flattening 或外层跳过窗口）时清队丢弃
                if (!allow_close) {
                    pass = false;
                    drop_reason = "close_suppressed_in_flatten_window";
                }
            } else {
                if (!allow_open) {
                    pass = false;
                    drop_reason = "open_blocked_by_phase_or_disabled";
                } else if (session_gate_enabled && _deps.arb_order_session_allowed &&
                           !_deps.arb_order_session_allowed(ctx, code_str)) {
                    pass = false;
                    drop_reason = "non_trading_session";
                } else {
                    const uint64_t now_age_ms = _deps.async_arb->orderAgeNowMs();
                    const uint64_t max_age = _max_order_age_ms.load(std::memory_order_relaxed);
                    if (now_age_ms >= order.enqueue_ms) {
                        age_ms = now_age_ms - order.enqueue_ms;
                    } else {
                        // 时钟异常回拨：开仓 fail-closed 拦截
                        pass = false;
                        drop_reason = "order_age_clock_regressed";
                    }
                    if (pass && max_age > 0 && age_ms > max_age) {
                        pass = false;
                        drop_reason = "stale_queue_residency_age";
                    }
                }
            }

            if (!pass) {
                _gate_dropped_orders.fetch_add(1, std::memory_order_relaxed);
                // 释放 B-3 in_flight（幂等，按 open/close 通道精确释放，防恢复后通道被永久占死）
                if (_deps.arb_manager && !pair_str.empty())
                    _deps.arb_manager->onArbSignalDropped(pair_str, order.is_close);

                // 防裸腿：若同 pair 对侧开仓腿已在 Router 在途（例如两腿分拍到达或仅一腿时段受限），
                // 撤掉该 pair 的 open 通道在途单并挂残腿防护（只碰 Source::ARBITRAGE open 族，绝不碰 MM/closeout）。
                if (!order.is_close && _deps.order_router && !pair_str.empty()) {
                    const size_t n_cancelled_open = _deps.order_router->cancelByPair(ctx, pair_str, 1);
                    if (n_cancelled_open > 0)
                        markLegRejected(pair_str, order.qty, code_str);
                }

                const uint64_t st_now = steadyNowMs();
                uint64_t last_log = _last_gate_drop_log_steady_ms.load(std::memory_order_relaxed);
                if (st_now >= last_log && st_now - last_log >= 1000 &&
                    _last_gate_drop_log_steady_ms.compare_exchange_weak(last_log, st_now, std::memory_order_relaxed)) {
                    WTSLogger::warn("AsyncArb queue GATE DROP (reason={}): pair={} code={} is_close={} price={} qty={} age_ms={} "
                                    "(total_dropped={})",
                                    drop_reason, pair_str, code_str, order.is_close, order.price, order.qty, age_ms,
                                    _gate_dropped_orders.load(std::memory_order_relaxed));
                }
                return;
            }

            executeOrderRequestUnlocked(ctx, order);
        });
}

void ArbExecutionBridge::executeOrderRequestUnlocked(wtp::IUftStraCtx* ctx, const ArbOrderRequest& order)
{
        // ==========================================================
        // 【核心风控与防死循环】 检查是否有挂单，并防止同价位无限撤单替换
        // ==========================================================
        // D1-06: 删除 ctx->stra_get_undone(order.code) 判 arb 在途 —— 账户级 undone 无买卖正负且包含 MM 常驻挂单,
        // MM 挂单使其恒正污染 arb 同价去重。只查 OrderRouter 中 Source::ARBITRAGE 的有效活跃单 (排除 pending_cancel),
        // mock/无 router 时安全回退为 0 (不崩溃也不误抑制新信号)。
        double arb_pending_qty = 0.0;
        bool arb_same_price_pending = false;
        if (_deps.order_router) {
            for (const auto& o : _deps.order_router->getActiveOrders(Source::ARBITRAGE)) {
                if (!futu::isValidLocalId(o.localid) || o.code != order.code.c_str() || o.qty <= 0)
                    continue;
                arb_pending_qty += o.qty;
                if (std::abs(o.price - order.price) < 1e-6)
                    arb_same_price_pending = true;
            }
        }
        if (arb_pending_qty > 0.0 && arb_same_price_pending) {
            WTSLogger::debug("AsyncArb skipped: {} already has {} arb pending at identical price {}",
                             order.code, arb_pending_qty, order.price);
            if (_deps.arb_manager)
                _deps.arb_manager->onArbSignalDropped(order.pair_id, order.is_close);
            return;
        }

        _arb_last_order_price[order.code] = order.price;

        // 执行订单（通过 OrderRouter）
        if (!_deps.order_router) {
            WTSLogger::error("AsyncArb callback invoked with order_router==nullptr; "
                             "OrderRouter must be initialized before arb is enabled. Dropping order.");
            return;
        }

        //----------------------------------------------------------------------
        // B3 第二层 (主线程精判): 平仓单下单前读 Portfolio SSOT 实时校验.
        //   1) 事前过冲预估: 成交会导致 sign-flip → clamp 到恰好平仓 (B5 前置)
        //   2) 零残留: 仓位已被 MM 消耗完 → 丢弃
        //   3) FAK 平仓单用对手价替换 (executor 无盘口; 止损场景确保立即成交)
        //----------------------------------------------------------------------
        double exe_qty = order.qty;
        double exe_price = order.price;
        if (order.is_close && _deps.portfolio) {
            double live_pos = _deps.portfolio->getPosition(order.code);
            double signed_qty = order.is_buy ? exe_qty : -exe_qty;
            double predicted = live_pos + signed_qty;
            // C3: 平仓方向与实际仓位同号(含 live_pos==0: MM 已消耗完 / 符号已翻转)时,
            //     "平仓"实为开仓 -> 直接丢弃。原 live_pos*predicted<0 判定不含此情形,
            //     exe_qty<0.5 也不拦 -> 止损/超时平仓单变 5 手裸开仓。
            if (live_pos * signed_qty >= 0) {
                WTSLogger::info("[ARB_CLOSE] {} skip: close dir mismatches live_pos={:.1f} (signed_qty={:.1f}), "
                                "consumed/flipped by MM",
                                order.code,
                                live_pos,
                                signed_qty);
                // V8-A10: skip 路径必须释放 B-3 in_flight (此前直接 return,
                // 止损重试在 5s 内被 B4 防双发抑制, 真实敞口窗口)
                if (!order.pair_id.empty() && _deps.arb_manager)
                    _deps.arb_manager->onArbSignalDropped(order.pair_id, order.is_close); // V8-A3: 按通道
                return;
            }
            if (live_pos * predicted < 0) {
                double clamped = std::abs(live_pos);
                WTSLogger::warn("[ARB_CLOSE] {} clamp qty {:.1f}->{:.1f} avoid overshoot (live_pos={:.1f})",
                                order.code,
                                exe_qty,
                                clamped,
                                live_pos);
                exe_qty = clamped;
            }
            if (exe_qty < 0.5) {
                WTSLogger::info("[ARB_CLOSE] {} skip: live_pos={:.1f} already consumed by MM", order.code, live_pos);
                // V8-A10: 同上, skip 释放 in_flight
                if (!order.pair_id.empty() && _deps.arb_manager)
                    _deps.arb_manager->onArbSignalDropped(order.pair_id, order.is_close); // V8-A3: 按通道
                return;
            }
            if (order.order_flag == 1) // FAK → 对手价
            {
                ContractState cs_buf;
                const ContractState* cs = _deps.portfolio->getContractSnapshot(order.code, cs_buf) ? &cs_buf : nullptr;
                if (cs) {
                    if (order.is_buy && cs->ask1 > 0)
                        exe_price = cs->ask1;
                    else if (!order.is_buy && cs->bid1 > 0)
                        exe_price = cs->bid1;
                }
            }
        }

        OrderSubmitResult router_result;
        if (order.is_buy) {
            router_result = _deps.order_router->submitBuy(
                ctx, order.code.c_str(), exe_price, exe_qty, Source::ARBITRAGE, order.order_flag);
            if (router_result.rejected)
                WTSLogger::warn("AsyncArb BUY {} rejected - invalid price={}", order.code, exe_price);
            else if (futu::countValidDistinctLocalIds(router_result.localids) > 0)
                WTSLogger::debug("AsyncArb BUY {} {}@{} via OrderRouter", order.code, exe_qty, exe_price);
        } else {
            router_result = _deps.order_router->submitSell(
                ctx, order.code.c_str(), exe_price, exe_qty, Source::ARBITRAGE, order.order_flag);
            if (router_result.rejected)
                WTSLogger::warn("AsyncArb SELL {} rejected - invalid price={}", order.code, exe_price);
            else if (futu::countValidDistinctLocalIds(router_result.localids) > 0)
                WTSLogger::debug("AsyncArb SELL {} {}@{} via OrderRouter", order.code, exe_qty, exe_price);
        }

        std::vector<uint32_t> valid_localids;
        valid_localids.reserve(router_result.localids.size());
        for (uint32_t lid : router_result.localids) {
            if (futu::isValidLocalId(lid))
                valid_localids.push_back(lid);
        }

        // M3: 腿失败兜底 — rejected(价格非法) 或无有效 localids(0/UINT_MAX 不算成功腿!)
        //     price<=0 被 OrderRouter 拒) 与 rate_limited/self_trade_blocked 同为单腿失败:
        //     必须撤对侧 + 标记残腿, 否则已推出的另一条腿裸奔至 in_flight 超时 (60-120s)。
        if ((router_result.rejected || valid_localids.empty()) && !router_result.rate_limited &&
            !router_result.self_trade_blocked) {
            if (!order.pair_id.empty()) {
                WTSLogger::warn("AsyncArb leg FAILED for pair={} (rejected={}, no_valid_ids={}), canceling opposite leg",
                                order.pair_id,
                                router_result.rejected,
                                valid_localids.empty());
                _deps.order_router->cancelByPair(ctx, order.pair_id); // A7
                markLegRejected(order.pair_id, order.qty, order.code);
            }
            return;
        }

        // Scheme B-3: tag each returned localid with the pair_id so on_trade can
        // route fills to SpreadArbMgr::onArbOrderFilled (in-flight tracking).
        if (!valid_localids.empty() && !order.pair_id.empty() && !router_result.rate_limited && !router_result.self_trade_blocked) {
            // B1 根治: 新信号订单提交成功 = 旧孤儿腿 hedge-on-fill 条目 (original_qty==0)
            // 已过期. 不清除则 2s 窗口内新 leg1 成交会被 onTradeFill 错误对冲 (旧条目
            // 按全 vol 对冲, 无视这是新信号的开仓而非旧孤儿腿的残余成交).
            // 开仓/平仓均需清除: 平仓信号的新成交也不应触发旧孤儿腿对冲.
            {
                auto hit = _arb_hedge_on_fill.find(order.pair_id);
                if (hit != _arb_hedge_on_fill.end() && hit->second.original_qty <= 0) {
                    WTSLogger::debug("ArbBridge: clearing stale original_qty==0 hedge entry for pair={} "
                                     "(new signal submitted, hedged={})",
                                     order.pair_id,
                                     hit->second.hedged_qty);
                    cleanupHedgeTrackingLocked(order.pair_id); // 19.30-A1: 同步清成交核验索引
                    _arb_hedge_on_fill.erase(hit);
                }
            }
            for (uint32_t lid : valid_localids) {
                _deps.async_arb->tagOrderPair(lid, order.pair_id);
                _deps.order_router->registerPairOrder(lid, order.pair_id, order.is_close); // A7 + V10-P2-10 通道标记
                // A8: 录入 UnifiedOrderTracker (此前 trackArbOrder 全项目无调用者,
                // arb 单不在 tracker → 自成交检查/在途量统计/sticky 对 arb 单全部失效).
                // 录入后现有 recordOrderFill/untrack 链路自动生效 (on_trade/on_order 无条件调用).
                if (_deps.order_tracker) {
                    _deps.order_tracker->trackArbOrder(lid,
                                                       order.code,
                                                       exe_price,
                                                       exe_qty,
                                                       exe_price /*placeMid 近似*/,
                                                       nowMs() > 0 ? nowMs() : TimeUtils::getLocalTimeNow(),
                                                       order.is_buy);
                }
            }
        }

        if (router_result.rate_limited) {
            WTSLogger::warn("AsyncArb order rate limited: {} {}", order.code, order.is_buy ? "BUY" : "SELL");

            // 套利单腿提交失败(流控阻断),撤同 pair_id 已提交的单, 防止裸腿风险
            if (!order.pair_id.empty()) {
                WTSLogger::warn("AsyncArb leg FAILED for pair={}, canceling opposite leg", order.pair_id);
                _deps.order_router->cancelByPair(ctx, order.pair_id); // A7: 原 cancelAllBySource 误撤其它 pair
                // 残腿防护: 若对侧腿已在途成交, 撤单无法挽回 → 标记, onTradeFill 时反向平仓
                markLegRejected(order.pair_id, order.qty, order.code);
            }
            return;
        }
        if (router_result.self_trade_blocked) {
            WTSLogger::warn("AsyncArb order self-trade blocked: {} {}", order.code, order.is_buy ? "BUY" : "SELL");

            // STP 阻断 = 单腿失败,撤同 pair_id 已提交的单
            if (!order.pair_id.empty()) {
                WTSLogger::warn("AsyncArb leg STP-BLOCKED for pair={}, canceling opposite leg", order.pair_id);
                _deps.order_router->cancelByPair(ctx, order.pair_id); // A7
                // 残腿防护: 同上
                markLegRejected(order.pair_id, order.qty, order.code);
            }
            return;
        }

        // 记录到风险监控
        if (_deps.risk_monitor) {
            _deps.risk_monitor->recordOrder();
        }
}

void ArbExecutionBridge::onTradeFill(
    wtp::IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isLong, double vol, double price)
{
    RecursiveSpinGuard _g(_lock);
    if (!_deps.async_arb || !_deps.arb_manager)
        return;

    // 19.30-A1: 对冲单成交核验 — 残腿对冲单无 pair tag(不经 consumePairTag),
    // 先查成交核验索引; 命中即消费, 按实际成交量累计完成度.
    if (onHedgeFillLocked(localid, vol))
        return;

    // Scheme B-3: if this fill is from an arb order, decrement its in_flight tracking.
    std::string arb_pair_id;
    if (_deps.async_arb->consumePairTag(localid, arb_pair_id)) {
        _deps.arb_manager->onArbOrderFilled(arb_pair_id, vol);

        // A3: 残腿对冲 — 分笔成交安全: 按 min(本次vol, 剩余未对冲量) 对冲,
        // 累计覆盖 original_qty 后才 erase (旧实现首笔即 erase, 后续分笔成裸腿).
        // 19.30-A1: 剩余量与完成判据改用 filled_hedged (成交核验), 不再以
        // "提交受理"计"已对冲" — FAK 零成交/部分成交曾致 hedged 虚高、
        // 条目提前删除、残腿永久漂移 (与 09-24 closeout FAK 十连败同源).
        auto hedge_it = _arb_hedge_on_fill.find(arb_pair_id);
        if (hedge_it != _arb_hedge_on_fill.end() && _deps.order_router) {
            double remaining = hedge_it->second.original_qty > 0
                                   ? hedge_it->second.original_qty - hedge_it->second.filled_hedged
                                   : vol; // 上限未知(拒单/撤单时无量): 全额对冲本次成交
            double hedge_qty = std::min(vol, remaining);
            if (hedge_qty > 0) {
                ContractState cs_buf;
                const ContractState* cs =
                    (_deps.portfolio && _deps.portfolio->getContractSnapshot(stdCode, cs_buf)) ? &cs_buf : nullptr;
                double hedge_price =
                    isLong ? (cs && cs->bid1 > 0 ? cs->bid1 : price) : (cs && cs->ask1 > 0 ? cs->ask1 : price);
                bool accepted = false;
                wtp::OrderIDs hedge_ids;
                if (isLong) {
                    // V8-A9: 残腿对冲单此前冒用 Source::CLOSEOUT -- 污染 closeout
                    // 订单统计且意外享受 Fix4 的 REVERSIBLE halt 豁免 (orphan 队列
                    // 路径已正确用 HEDGING, 见 orphan 回调)
                    auto rr = _deps.order_router->submitSell(ctx, stdCode, hedge_price, hedge_qty, Source::HEDGING, 1);
                    if (rr.rejected)
                        WTSLogger::warn("ORPHAN LEG HEDGE SELL {} rejected - invalid price={}", stdCode, hedge_price);
                    // V10-P2-6: 受理判定与 V8-A2 异步孤儿腿路径对齐 ——
                    // rejected/rate_limited/self_trade_blocked/空 localids 不得记成"已对冲"
                    accepted = !rr.rejected && !rr.rate_limited && !rr.self_trade_blocked && !rr.localids.empty();
                    hedge_ids = rr.localids;
                } else {
                    auto rr = _deps.order_router->submitBuy(ctx, stdCode, hedge_price, hedge_qty, Source::HEDGING, 1);
                    if (rr.rejected)
                        WTSLogger::warn("ORPHAN LEG HEDGE BUY {} rejected - invalid price={}", stdCode, hedge_price);
                    accepted = !rr.rejected && !rr.rate_limited && !rr.self_trade_blocked && !rr.localids.empty();
                    hedge_ids = rr.localids;
                }
                if (accepted) {
                    // 19.30-A1: 仅登记 localids 待成交核验; 完成判据 = filled_hedged
                    hedge_it->second.hedged_qty += hedge_qty;
                    noteHedgeOrderLocked(arb_pair_id, hedge_ids);
                    if (_deps.risk_monitor)
                        _deps.risk_monitor->recordOrder();
                    WTSLogger::warn("UftFutuMmStrategy[{}] ORPHAN LEG HEDGE: pair={} {} {} x {} @ {} "
                                    "(submitted {}/{}, filled {})",
                                    _deps.strategy_id,
                                    arb_pair_id,
                                    isLong ? "SELL" : "BUY",
                                    stdCode,
                                    hedge_qty,
                                    hedge_price,
                                    hedge_it->second.hedged_qty,
                                    hedge_it->second.original_qty,
                                    hedge_it->second.filled_hedged);
                } else {
                    // V10-P2-6: 不累加 hedged_qty, 条目保留 —— 下一笔成交回报会以
                    // 含本次量的 remaining 重试对冲; 若再无成交回报, 30s stale
                    // 清理兜底 (对冲通道失败与拒单同源: 流控/STP 是 08-26 实证常态)
                    WTSLogger::error("ORPHAN LEG HEDGE DEFERRED: pair={} {} x{} @{} not accepted "
                                     "(rate_limited/stp/engine-fail), will retry on next fill (cum {}/{})",
                                     arb_pair_id,
                                     isLong ? "SELL" : "BUY",
                                     hedge_qty,
                                     hedge_price,
                                     hedge_it->second.hedged_qty,
                                     hedge_it->second.original_qty);
                }
            }
        }
    }
}

void ArbExecutionBridge::noteHedgeOrderLocked(const std::string& pair_id, const std::vector<uint32_t>& localids)
{
    for (uint32_t id : localids) {
        if (!futu::isValidLocalId(id))
            continue;
        if (id != 0)
            _hedge_fill_index[id] = pair_id;
    }
}

bool ArbExecutionBridge::onHedgeFillLocked(uint32_t localid, double vol)
{
    auto idx = _hedge_fill_index.find(localid);
    if (idx == _hedge_fill_index.end())
        return false;
    const std::string pair = idx->second;
    auto it = _arb_hedge_on_fill.find(pair);
    if (it == _arb_hedge_on_fill.end()) {
        // 条目已被 stale 清理/完成清除 — 孤儿索引一并清 (簿记权威在 Portfolio)
        _hedge_fill_index.erase(idx);
        return true;
    }
    it->second.filled_hedged += vol;
    WTSLogger::warn("ORPHAN LEG HEDGE FILL: pair={} localid={} vol={:.1f} (filled {}/{})",
                    pair,
                    localid,
                    vol,
                    it->second.filled_hedged,
                    it->second.original_qty);
    if (it->second.original_qty > 0 && it->second.filled_hedged >= it->second.original_qty - 1e-9) {
        cleanupHedgeTrackingLocked(pair);
        _arb_hedge_on_fill.erase(it);
    }
    return true;
}

void ArbExecutionBridge::cleanupHedgeTrackingLocked(const std::string& pair_id)
{
    for (auto it = _hedge_fill_index.begin(); it != _hedge_fill_index.end();) {
        if (it->second == pair_id)
            it = _hedge_fill_index.erase(it);
        else
            ++it;
    }
}

void ArbExecutionBridge::markLegRejected(const std::string& pair_id, double order_qty, const std::string& leg_code)
{
    RecursiveSpinGuard _g(_lock);
    // V10-P2-6: 失败腿手数 → 对侧腿计划对冲手数换算 (ratio 折算);
    // 未知 pair/腿或换算失败时保持 order_qty 原值 (与旧实现兼容)
    double cap = order_qty;
    if (!leg_code.empty() && _deps.arb_manager) {
        double converted = 0;
        if (_deps.arb_manager->convertLegQtyToOpposite(pair_id, leg_code, order_qty, converted))
            cap = converted;
    }
    auto& st = _arb_hedge_on_fill[pair_id];
    // 多次拒单/撤单: 取最大预期上限; 0(未知) 不覆盖已知上限
    if (st.original_qty <= 0 || cap > st.original_qty)
        st.original_qty = cap;
    if (st.created_time_ms == 0)
        st.created_time_ms = nowMs() > 0 ? nowMs() : TimeUtils::getLocalTimeNow();
}

void ArbExecutionBridge::onLegCancelled(wtp::IUftStraCtx* ctx, const std::string& pair_id)
{
    RecursiveSpinGuard _g(_lock);
    // A4: 套利腿被撤(超时清理/交易所撤单) = 单腿失败, 与 rate_limited/STP 同语义:
    // 撤对侧在途单(防继续成交扩大裸腿) + 标记残腿防护 + 释放 in_flight.
    // 注意: 撤单时刻已存在的裸腿(对侧已成交部分)无法由本机制回补,
    // 依赖 in_flight timeout 清理与 portfolio 层面对账 (Phase D1 状态机彻底解决).
    WTSLogger::warn("Arb leg CANCELLED for pair={}, cancel opposite + mark hedge-on-fill", pair_id);
    if (_deps.order_router)
        _deps.order_router->cancelByPair(ctx, pair_id); // A7
    markLegRejected(pair_id, 0);
    if (_deps.arb_manager)
        _deps.arb_manager->onArbLegCancelled(pair_id); // V8-A3: 只释放在途通道
}

void ArbExecutionBridge::resetSession()
{
    RecursiveSpinGuard _g(_lock);
    _arb_hedge_on_fill.clear();
    _hedge_fill_index.clear(); // 19.30-A1: 与簿记同生命周期
    // _arb_last_order_price / _last_mm_generation 有意跨 session 保留:
    // 订单世代号单调递增, 价格去重随新挂单自然覆盖
}

} // namespace futu
