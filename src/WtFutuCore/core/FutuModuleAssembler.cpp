/*!
 * \file FutuModuleAssembler.cpp
 * \brief 5A-3 (v7.5): 业务模块装配器 — initBusinessModules 外移
 *
 * 策略壳瘦身: 模块创建/配置/依赖注入 (~650行) 从 UftFutuMmStrategy 剥离。
 * friend + 引用别名方案: 函数体与原实现逐行一致, 别名绑定到策略成员,
 * 零逻辑改动; id() -> s.id(), setEventNotifier -> s.setEventNotifier。
 */
#include "core/FutuModuleAssembler.h"
#include "core/UftFutuMmStrategy.h"
#include "../../Includes/IUftStraCtx.h"
#include "../../Includes/WTSVariant.hpp"
#include "../../Includes/WTSSessionInfo.hpp"
#include "../../WTSTools/WTSLogger.h"

#include "core/FutuPortfolio.h"
#include "quoting/FutuQuoter.h"
#include "quoting/SpreadOptimizer.h"
#include "order/UnifiedOrderTracker.h"
#include "signals/MarketDataContext.h"
#include "closeout/CloseoutExecutor.h"
#include "risk/FutuRiskMonitor.h"
#include "toxicity/ToxicFlowDetector.h"
#include "monitor/PerformanceAnalyzer.h"
#include "monitor/PerformanceMonitor.h"
#include "monitor/TscClock.h"
#include "arb/SpreadArbitrageManager.h"
#include "core/FutuComponentFactory.h"
#include "infra/HotLogGate.h" // F-core P0-B: 热路径日志闸门
#include "config/FutuConfigAudit.h" // F-core P1-4: 配置读取审计 (coordBool 记账)
#include "config/FutuConfigMap.h"   // F-core P1-4.1b: 策略→协调器 唯一映射点
#include "order/SelfTradePrevention.h"
#include "order/OrderRouter.h"
#include "core/StrategyCoordinator.h"
#include "arb/AsyncArbitrageExecutor.h"
#include "arb/CorrelationManager.h"
#include "toxicity/SelfTradeCalibrator.h"
#include "signals/SignalAggregator.h"
#include "core/TradingState.h"
#include "../../Share/CodeHelper.hpp"
#include "../../Share/TimeUtils.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../WTSUtils/WTSCfgLoader.h"
#include "infra/FutuTime.h"
#include "config/FutuConfig.h"
#include "config/FutuConfigLoader.h"
#include <cmath>

namespace
{

/// fullCode (SHFE.ag2606) -> stdCode (SHFE.ag.2606)
std::string fullCodeToStdCode(const std::string& fullCode)
{
    size_t firstDot = fullCode.find('.');
    if (firstDot == std::string::npos)
        return fullCode;
    std::string exchg = fullCode.substr(0, firstDot);
    std::string code = fullCode.substr(firstDot + 1);
    return CodeHelper::rawMonthCodeToStdCode(code.c_str(), exchg.c_str());
}

} // anonymous namespace

namespace futu
{

void FutuModuleAssembler::assemble(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx)
{
    if (s._shutting_down.load(std::memory_order_acquire)) {
        s._startup_aborted.store(true, std::memory_order_release);
        return;
    }
    bool ok = true;
    std::string fail_reason;

    // 引用别名: 绑定策略成员, 保持原 initBusinessModules 函数体不变
    auto& _config = s._config;
    auto& _coordinator = s._coordinator;
    auto& _contract_infos = s._contract_infos;
    auto& _portfolio = s._portfolio;
    auto& _correlation_manager = s._correlation_manager;
    auto& _quoters = s._quoters;
    auto& _spread_optimizers = s._spread_optimizers;
    auto& _order_tracker = s._order_tracker;
    auto& _session_cache = s._session_cache;
    auto& _market_data = s._market_data;
    auto& _signal_aggregators = s._signal_aggregators;
    auto& _order_router = s._order_router;
    auto& _closeout_executor = s._closeout_executor;
    auto& _risk_monitor = s._risk_monitor;
    auto& _closeout_orch = s._closeout_orch;
    auto& _trading_state = s._trading_state;
    auto& _toxicity_detector = s._toxicity_detector;
    auto& _self_trade_calibrator = s._self_trade_calibrator;
    auto& _perf_analyzer = s._perf_analyzer;
    auto& _performance_monitor = s._performance_monitor;
    auto& _spread_arb_manager = s._spread_arb_manager;
    auto& _stp = s._stp;
    auto& _async_arb = s._async_arb;
    auto& _arb_bridge = s._arb_bridge;
    auto& _event_notifier = s._event_notifier;
    auto& _tick_count = s._tick_count;

    //------------------------------------------------------------
    // 0. 初始化 StrategyCoordinator 获取模块开关及配置
    //------------------------------------------------------------
    _coordinator = std::make_unique<StrategyCoordinator>();

    // Load from coordinator_config
    std::string coord_cfg_path = _config.coordinator_config.empty() ? "coordinator.yaml" : _config.coordinator_config;
    _coordinator->loadConfig(coord_cfg_path);

    // Apply strategy-level settings (final override)
    // F-core P1-4.1b(2026-09-19): 原 11 行内联赋值收敛为 FutuConfigMap 唯一映射点
    //   (新增跨结构字段只改该函数 + test_futu_config_map.cpp, 防"加了键忘了桥")
    {
        CoordinatorConfig coord_cfg = _coordinator->getConfig();
        const size_t mapped = FutuConfigMap::applyStrategyOverrides(coord_cfg, _config);
        // B4-05: coldStartConfidence 不走 applyStrategyOverrides 13 字段计数契约 (test_futu_config_map 断言 13),
        // 直接从 coordinator.yaml raw variant 读取 (根级 coldStartConfidence > cold_start_confidence > pipeline.coldStartConfidence)。
        double cold_start_conf = 0.1;
        if (wtp::WTSVariant* raw0 = coord_cfg._raw_variant) {
            if (raw0->has("coldStartConfidence")) {
                cold_start_conf = FutuConfig::readDouble(raw0, "coldStartConfidence", 0.1);
            } else if (raw0->has("cold_start_confidence")) {
                cold_start_conf = FutuConfig::readDouble(raw0, "cold_start_confidence", 0.1);
            } else if (wtp::WTSVariant* pipe0 = raw0->get("pipeline")) {
                if (pipe0->has("coldStartConfidence"))
                    cold_start_conf = FutuConfig::readDouble(pipe0, "coldStartConfidence", 0.1);
            }
        }
        if (!std::isfinite(cold_start_conf) || cold_start_conf <= 0.0 || cold_start_conf >= 1.0) {
            WTSLogger::warn("FutuModuleAssembler: coldStartConfidence={} out of (0,1), fallback to 0.1", cold_start_conf);
            cold_start_conf = 0.1;
        }
        coord_cfg.cold_start_confidence = cold_start_conf;
        _coordinator->setConfig(coord_cfg);
        if (mapped != 13)
            WTSLogger::warn("FutuConfigMap: {} strategy-override field(s) mapped (expected 13) -- "
                            "映射表变更时请同步补 test_futu_config_map.cpp",
                            mapped);
    }

    // F-core P0-B(2026-09-18): 热路径日志闸门配置注入 (默认 true + 1/10 采样)
    //   仅决定热路径 debug 日志是否落盘, 不改变交易/风控语义。
    HotLogGate::configure(_config.logging.hot_quote_enabled, _config.logging.hot_quote_sample_every);
    WTSLogger::info("HotLogGate: enabled={}, sampleEvery={} (hot path logs: QUOTE/STICKY/REQUOTE/TOXIC/SIGNAL_DECOMP)",
                    _config.logging.hot_quote_enabled,
                    _config.logging.hot_quote_sample_every);

    // V10-R9: 实盘注入 live 墙钟 —— 会话门 (isOrderSubmissionAllowed) 用本地墙钟,
    // 休市期 ctx tick 时间冻结会把整个休市窗口判为可交易; 回测保持 tick 钟复现。
    if (!s._is_backtest)
        _coordinator->setLiveWallclock([] { return futu::wallHhmmNow(); }); // localtime_r HHMM, 消除 localtime /etc/localtime stat

    // 从 Coordinator 获取模块开关（来自 coordinator.yaml）
    const auto& coord_cfg = _coordinator->getConfig();

    // 模块开关（从 coordinator.yaml 读取，而非 config.yaml）
    _config.modules.use_toxicity_detector = coord_cfg.use_toxicity_detector;
    _config.modules.use_spread_optimizer = coord_cfg.use_spread_optimizer;

    //==========================================================================
    // 模块开关统一解析 (单一权威来源):
    //   coordinator.yaml 根级是以下开关的唯一位置, 不再 fallback 到
    //   modules 节点或 config.yaml — 避免多源错配.
    //     useMarketMaking / useSpreadArbitrage: 直接采用 StrategyCoordinator::loadConfigFromVariant
    //       经 FutuConfig::readBool 读入的最终 coord_cfg (消除 coordinator 与 assembler 双源分裂 B-11/C3-01b).
    //     useAsyncArbThread / usePerformanceMonitor / usePerformanceAnalyzer: coordBool 统一走
    //       FutuConfig::readBool (支持 1/on/yes/true, 内部已 ConfigAudit::noteRead, 外层不重复记账).
  //   模块级开关(toxicityDetector/spreadOptimizer) 读 modules.<name>.enabled, 由 loadConfigFromVariant 解析.
    //==========================================================================
    {
        wtp::WTSVariant* raw = coord_cfg._raw_variant;
        auto coordBool = [&](const char* key, bool compile_time_default) -> bool {
            return FutuConfig::readBool(raw, key, compile_time_default);
        };
        _config.modules.use_market_making = coord_cfg.use_market_making;
        _config.modules.use_spread_arbitrage = coord_cfg.use_spread_arbitrage;
        _config.modules.use_async_arb_thread = coordBool("useAsyncArbThread", true);
        _config.modules.use_performance_monitor = coordBool("usePerformanceMonitor", false);
        _config.modules.use_performance_analyzer = coordBool("usePerformanceAnalyzer", false);
        // STP 唯一权威: coordinator.yaml modules.selfTradePrevention
        {
            wtp::WTSVariant* modules = raw ? raw->get("modules") : nullptr;
            wtp::WTSVariant* stp_v = modules ? modules->get("selfTradePrevention") : nullptr;
            StpConfig stp_cfg;
            if (stp_v)
                stp_cfg = StpConfig::fromVariant(stp_v);
            _config.modules.use_self_trade_prevention = stp_cfg.enabled;
            // 批次E: stp_min_price_gap 死链删除 (checkSelfTrade 只读 stp_enabled)
        }
    }

    // B4-03: use_signal_aggregator=false / useSignalAggregator=false 是危险假开关 (legacy 信号架构已删除,
    // false 会暗关 MARKET/TOXICITY 风控相位检查) —— 拒绝加载 fail-closed, 走统一 fail-closed 尾部并回写 _startup_aborted。
    {
        bool use_sig_agg = coord_cfg.use_signal_aggregator;
        wtp::WTSVariant* raw_sw = coord_cfg._raw_variant;
        if (raw_sw) {
            if (raw_sw->has("use_signal_aggregator"))
                use_sig_agg = use_sig_agg && FutuConfig::readBool(raw_sw, "use_signal_aggregator", true);
            if (raw_sw->has("useSignalAggregator"))
                use_sig_agg = use_sig_agg && FutuConfig::readBool(raw_sw, "useSignalAggregator", true);
        }
        if (!use_sig_agg) {
            WTSLogger::fatal("FutuModuleAssembler: use_signal_aggregator/useSignalAggregator=false is FORBIDDEN "
                             "(B4-03 legacy signal path removed; false disables MARKET/TOXICITY phase checks) -> fail-closed");
            ok = false;
            fail_reason = "use_signal_aggregator=false";
        }
    }

    WTSLogger::info("Strategy mode: MM={}, Arb={}",
                    _config.modules.use_market_making ? "ON" : "OFF",
                    _config.modules.use_spread_arbitrage ? "ON" : "OFF");

    //------------------------------------------------------------
    // 1. FutuPortfolio（持仓管理）- 始终需要
    //------------------------------------------------------------
    _portfolio = std::make_unique<FutuPortfolio>();

    PortfolioParams portfolio_params;
    portfolio_params.portfolio_max_delta = _config.portfolio.max_delta;
    portfolio_params.hedge_ratio = _config.portfolio.hedge_ratio;
    portfolio_params.max_exposure = _config.risk.max_exposure;
    // max_loss 语义为正容忍度 (RiskMonitor: pnl < -max_loss 触发)。
    // 配置历史上正负约定混用(默认 -200000, README 示例 50000), 统一取绝对值防御.
    portfolio_params.max_loss = std::abs(_config.risk.max_daily_loss);
    _portfolio->setParams(portfolio_params);
    _portfolio->setAnchorContract(_config.anchor_code);

    WTSLogger::info("FutuPortfolio: maxDelta={} (soft), hedgeRatio={}, maxExposure={}, maxLoss={}",
                    portfolio_params.portfolio_max_delta,
                    portfolio_params.hedge_ratio,
                    portfolio_params.max_exposure,
                    portfolio_params.max_loss);

    // 添加合约到 Portfolio（包含单合约限制）
    for (const auto& ci : _contract_infos) {
        // §4.5-3: maxPosition 未配置/-1 绝不传 0 (portfolio max_position=0 会使硬顶与 side_pause 查询一并被跳过)
        double max_pos = (ci.max_position > 0) ? ci.max_position : 50.0;
        double contract_max_del = (ci.max_delta > 0) ? ci.max_delta : 0;
        _portfolio->addContract(
            ci.code, ci.multiplier, ci.tick_size, 1.0, max_pos, contract_max_del, ci.target_position);
    }

    //------------------------------------------------------------
    // 2. CorrelationManager (相关性与组合极度套利)
    //------------------------------------------------------------
    if (_config.modules.use_market_making || _config.modules.use_spread_arbitrage) {
        _correlation_manager = std::make_unique<CorrelationManager>();

        const auto& mp = coord_cfg.modules;
        wtp::WTSVariant* root = coord_cfg._raw_variant;
        wtp::WTSVariant* modules_v = root ? root->get("modules") : nullptr;

        CorrelationConfig corr_cfg;
        if (modules_v) {
            wtp::WTSVariant* corr_v = modules_v->get("correlationManager");
            if (corr_v)
                corr_cfg = CorrelationConfig::fromVariant(corr_v);
        }
        _correlation_manager->setConfig(corr_cfg);

        for (size_t i = 0; i < _contract_infos.size(); ++i) {
            _correlation_manager->addContract(_contract_infos[i].code, _contract_infos[i].multiplier);
            for (size_t j = i + 1; j < _contract_infos.size(); ++j) {
                _correlation_manager->addRelation(_contract_infos[i].code, _contract_infos[j].code);
            }
        }
        WTSLogger::info("CorrelationManager: initialized with windowSize={}", corr_cfg.window_size);
    }

    //------------------------------------------------------------
    // 2. FutuQuoter（报价引擎）- 每合约一个 (仅做市)
    //------------------------------------------------------------
    if (_config.modules.use_market_making) {
        for (const auto& ci : _contract_infos) {
            auto quoter = std::make_unique<FutuQuoter>();

            QuoterConfig qcfg;
            qcfg.code = ci.code;
            // per-合约显式覆盖优先, 未配置回退全局 (后续热参同步亦遵循同一优先级)
            qcfg.base_spread = ci.base_spread > 0 ? ci.base_spread : _config.quoting.base_spread;
            qcfg.base_qty = ci.base_qty > 0 ? ci.base_qty : _config.quoting.base_qty;
            qcfg.tick_size = ci.tick_size;
            qcfg.max_price_deviation = _config.quoting.max_price_deviation;

            // 价格保护参数
            qcfg.price_protection = _config.quoting.price_protection;
            qcfg.protect_ticks = _config.quoting.protect_ticks;

            // 三主模式与统一深度阈值 (min_valid_qty 沿用 obligationMinQty 作为双边统计有效深度阈值)
            qcfg.quote_mode = _config.quoting.quote_mode;
            qcfg.min_valid_qty = _config.quoting.obligation_min_qty;

            qcfg.obligation_min_qty = _config.quoting.obligation_min_qty;
            qcfg.obligation_max_spread_ticks = _config.quoting.obligation_max_spread_ticks;
            qcfg.scout_qty = _config.quoting.scout_qty;
            qcfg.scout_enabled = _config.quoting.scout_enabled;
            qcfg.scout_offset_ticks = _config.quoting.scout_offset_ticks;
            qcfg.scout_move_cancel_ticks = _config.quoting.scout_move_cancel_ticks;
            qcfg.scout_cancel_budget_ratio = _config.quoting.scout_cancel_budget_ratio;
            qcfg.quote_min_interval_ms = _config.quoting.quote_min_interval_ms;
            qcfg.quote_cancel_retry_ms = _config.quoting.quote_cancel_retry_ms;

            quoter->init(qcfg);
            // Note: UnifiedOrderTracker will be set after it's created (in section 5)
            _quoters[ci.code] = std::move(quoter);
        }

        WTSLogger::info("FutuQuoter: {} quoters initialized (single main pair per contract), baseSpread={}",
                        _quoters.size(),
                        _config.quoting.base_spread);
    } else {
        WTSLogger::info("FutuQuoter: skipped (market making disabled)");
    }

    //------------------------------------------------------------
    // 3. SpreadOptimizer（价差优化器）- 每合约一个 (仅做市)
    //------------------------------------------------------------
    if (_config.modules.use_market_making && _config.modules.use_spread_optimizer) {
        _coordinator->setPortfolioMaxDelta(_config.portfolio.max_delta);
        const CoordinatorConfig& updated_cfg = _coordinator->getConfig();
        const auto& mp = updated_cfg.modules;

        for (const auto& ci : _contract_infos) {
            auto optimizer = FutuComponentFactory::createSpreadOptimizer(
                updated_cfg, ci.code, ci.base_spread > 0 ? ci.base_spread : _config.quoting.base_spread, ci.tick_size);

            _spread_optimizers[ci.code] = std::move(optimizer);
        }

        WTSLogger::info("SpreadOptimizer: {} optimizers, baseSpread={}, maxDelta={} (soft)",
                        _spread_optimizers.size(),
                        _config.quoting.base_spread,
                        _config.portfolio.max_delta);
    }

    //------------------------------------------------------------
    // 4. UnifiedOrderTracker + AutoCancelPolicy（统一订单跟踪）
    //------------------------------------------------------------
    _order_tracker = std::make_unique<UnifiedOrderTracker>();

    {
        const auto& mp = coord_cfg.modules;

        UnifiedTrackerConfig tracker_cfg;
        tracker_cfg.max_orders = _config.order_control.max_orders;
        tracker_cfg.max_age_ms = mp.auto_cancel_max_age_ms;
        // B1: STALE 延寿阈值独立键 (原 sticky_threshold×2 隐式值显式化, 默认 2.0 行为保持)
        tracker_cfg.stale_extension_ticks = mp.stale_extension_ticks;
        // B+: 撤单重试间隔/最大次数 (替代旧"超时强制遗忘"语义)
        tracker_cfg.pending_cancel_timeout_ms = mp.cancel_retry_interval_ms;
        tracker_cfg.cancel_max_retries = mp.cancel_max_retries;
        // STP 唯一权威: coordinator.yaml modules.selfTradePrevention。
        // arb 启用时强制开启, 防止 arb 对手价单打到自己 MM 盘口。
        // Reason: arb sends marketable orders via OrderRouter that can cross own MM quotes.
        // Without STP, arb would self-trade with its own MM book.
        bool stp_effective = _config.modules.use_self_trade_prevention || _config.modules.use_spread_arbitrage;
        if (_config.modules.use_spread_arbitrage && !_config.modules.use_self_trade_prevention) {
            WTSLogger::info("STP forced ON because use_spread_arbitrage=true (prevents arb→MM self-trade)");
        }
        tracker_cfg.stp_enabled = stp_effective;
        _order_tracker->setConfig(tracker_cfg);
    }

    // 为所有 FutuQuoter 设置共享 tracker
    for (auto& [code, quoter] : _quoters) {
        quoter->setOrderTracker(_order_tracker.get());
    }

    // R3 v2: BilateralQuoteStats 已下放到 Per-Quoter 值成员
    //   - 每个 quoter 持值成员，setConfig(min_valid_qty/obligation_max_spread_ticks) 来自 quoter 自身 cfg
    //   - sessInfo 从 _session_cache 取（on_init 中已用三段式查询并缓存）
    //   - 不再重复调 stra_get_comminfo（两段式 code 查不到品种信息）
    uint32_t stats_ok = 0;
    uint32_t stats_fail = 0;
    for (auto& [code, quoter] : _quoters) {
        WTSSessionInfo* sessInfo = nullptr;
        auto scIt = _session_cache.find(code);
        if (scIt != _session_cache.end())
            sessInfo = scIt->second.sessInfo;
        if (quoter->initBilateralStats(sessInfo))
            stats_ok++;
        else
            stats_fail++;
    }
    WTSLogger::info(
        "BilateralQuoteStats: Per-Quoter init done, ok={} fail={} (total={})", stats_ok, stats_fail, _quoters.size());

    WTSLogger::info(
        "UnifiedOrderTracker: initialized (shared by {} FutuQuoters + AutoCancelPolicy + SelfTradePrevention)",
        _quoters.size());

    //------------------------------------------------------------
    // 5.5 注册模块至 StrategyCoordinator
    //------------------------------------------------------------

    // Register modules with coordinator
    StrategyCoordinator::CoordinatorDeps deps;  // B7: consolidated dep injection (replaces 15 setters)
    deps.order_tracker = _order_tracker.get();
    deps.quoters = &_quoters;
    deps.spread_opts = &_spread_optimizers;
    deps.market_data = &_market_data;
    deps.signal_aggregators = &_signal_aggregators;

    // Register modules created before coordinator
    deps.portfolio = _portfolio.get();
    deps.correlation_manager = _correlation_manager.get();

    //------------------------------------------------------------
    // 5.6 OrderRouter（统一下单路由器 — 套利/对冲/平仓）
    //------------------------------------------------------------
    _order_router = std::make_unique<OrderRouter>();
    _order_router->setOrderTracker(_order_tracker.get());
    // B4-08 CANCEL_MM_FIRST hook (3参: ctx, code, isBidSide; isBidSide=true 撤买方 MM 单):
    // 只按值捕获成员 map 指针与停机标志指针 (非栈引用), 析构函数体内提前清空 hook, 绝无悬垂捕获。
    {
        auto* quoters_ptr = &_quoters;
        auto* sd_ptr = &s._shutting_down;
        _order_router->setMmCancelRequestHook(
            [quoters_ptr, sd_ptr](wtp::IUftStraCtx* c, const std::string& code, bool isBidSide) {
                if (!c || !quoters_ptr || (sd_ptr && sd_ptr->load(std::memory_order_acquire)))
                    return;
                auto it = quoters_ptr->find(code);
                if (it != quoters_ptr->end() && it->second) {
                    it->second->cancelSide(c, isBidSide);
                    return;
                }
                for (auto& kv : *quoters_ptr) {
                    if (kv.second && kv.second->config().code == code) {
                        kv.second->cancelSide(c, isBidSide);
                        return;
                    }
                }
                const size_t p1 = code.find('.');
                const size_t p2 = code.rfind('.');
                if (p1 != std::string::npos && p2 != p1) {
                    const std::string two = code.substr(0, p1 + 1) + code.substr(p2 + 1);
                    auto it2 = quoters_ptr->find(two);
                    if (it2 != quoters_ptr->end() && it2->second)
                        it2->second->cancelSide(c, isBidSide);
                }
            });
    }

    // 设置限速：套利/对冲 N 单每秒，平仓不限速（§20.9 批 3: 硬编码→配置键 orderRouter.*，
    //   默认 30/30/0/1000 = 批前行为; 历史注释"对冲10单/秒"系笔误，代码自始 30 —— 2026-11-12 裁决以代码为准）
    const CoordinatorConfig& router_cc = _coordinator->getConfig(); // 本段局部引用 (cc 主引用在 section 6 定义)
    _order_router->setRateLimit(Source::ARBITRAGE, router_cc.router_arb_rate_per_sec, router_cc.router_rate_window_ms);
    _order_router->setRateLimit(Source::HEDGING, router_cc.router_hedge_rate_per_sec, router_cc.router_rate_window_ms);
    _order_router->setRateLimit(Source::CLOSEOUT, router_cc.router_closeout_rate_per_sec, router_cc.router_rate_window_ms); // 0 = 不限速

    deps.order_router = _order_router.get();
    deps.router = _order_router.get();        // 19.33: RiskLiquidator 窄接口别名
    deps.trading_state = &_trading_state;  // 19.33: 提前填充, orchestrator 切片前置消费
    WTSLogger::info("OrderRouter: initialized (arb={}/s, hedge={}/s, closeout={}/s, window={}ms)",
                    router_cc.router_arb_rate_per_sec, router_cc.router_hedge_rate_per_sec,
                    router_cc.router_closeout_rate_per_sec, router_cc.router_rate_window_ms);

    //------------------------------------------------------------
    // 5.7 CloseoutExecutor（渐进式收盘对冲执行器）
    //------------------------------------------------------------
    _closeout_executor = std::make_unique<CloseoutExecutor>();
    _closeout_executor->setOrderRouter(_order_router.get());
    _closeout_executor->setOrderTracker(_order_tracker.get());
    _closeout_executor->setPortfolio(_portfolio.get());
    {
        // 执行参数 = 装配期快照 (权威源 config.yaml closeout.*): closeout 触发后不应被
        // 外部变更影响, 故保持值拷贝, 不走 CoordinatorConfig 链 (2026-09-19③ 批次B)
        CloseoutExecConfig exec_cfg;
        exec_cfg.drain_timeout_ms = _config.closeout.drain_timeout_ms;
        exec_cfg.depth_ratio_passive = _config.closeout.depth_ratio_passive;
        exec_cfg.depth_ratio_mid = _config.closeout.depth_ratio_mid;
        exec_cfg.depth_ratio_aggr = _config.closeout.depth_ratio_aggr;
        exec_cfg.sweep_threshold_ms = _config.closeout.sweep_threshold_ms;
        exec_cfg.sweep_ticks = _config.closeout.sweep_ticks;
        exec_cfg.use_fak = _config.closeout.use_fak;
        exec_cfg.close_only = _config.closeout.close_only; // V10-R7e/P1-2e (仅 hedge_delta_only 路径使用)
        // 可选执行参数: hedgeDeltaOnly 默认必须 false (逐合约真平, 不默认只对冲 delta)
        exec_cfg.hedge_delta_only = _config.closeout.hedge_delta_only;
        exec_cfg.max_batch_size = _config.closeout.max_batch_size > 0 ? _config.closeout.max_batch_size : 20;
        exec_cfg.settle_quiesce_ms = _config.closeout.settle_quiesce_ms;
        exec_cfg.max_slip_ticks = (std::isfinite(_config.closeout.max_slip_ticks) && _config.closeout.max_slip_ticks > 0.0)
                                      ? _config.closeout.max_slip_ticks : 20.0;
        exec_cfg.inflight_timeout_ms = _config.closeout.inflight_timeout_ms > 0 ? _config.closeout.inflight_timeout_ms : 5000;
        exec_cfg.retry_backoff_ms = _config.closeout.retry_backoff_ms;
        _closeout_executor->setConfig(exec_cfg);
    }
    WTSLogger::info("CloseoutExecutor: initialized (drain={}ms, sweep_ticks={}, fak={})",
                    _config.closeout.drain_timeout_ms,
                    _config.closeout.sweep_ticks,
                    _config.closeout.use_fak);

    // 设置交易时段信息（用于休市检查）
    for (const auto& [code, cache] : _session_cache) {
        _coordinator->setSessionInfo(code, cache.sessInfo);
    }

    // Initialize coordinator internal components
    _coordinator->initialize();

    WTSLogger::info("StrategyCoordinator: initialized (modules registered)");

    //------------------------------------------------------------
    // 6. FutuRiskMonitor（风险监控）
    //------------------------------------------------------------
    _risk_monitor = std::make_unique<FutuRiskMonitor>();
    // P0-BT: 回测频控滑窗用回放时钟 (_current_time), 实盘用单调 steadyNowMs (防止 replay 高速跑完导致真实滑窗永不 prune)
    _risk_monitor->setRateWindowReplayClock(s._is_backtest);

    // 频率/速率/仓位/delta 阈值: 单一来源, 直接整体拷贝 (消除逐字段手工搬运)
    RateLimits rate_limits = _config.risk.rate_limits;
    _risk_monitor->setRateLimits(rate_limits);
    _risk_monitor->setMaxPendingPerSide(_config.order_control.max_pending_per_side);

    // 设置恢复配置 — 批次D: RecoveryConfig 已嵌入 FutuMmConfig.risk, 整体拷贝 (仿 rate_limits 模式)
    const CoordinatorConfig& cc = _coordinator->getConfig();
    _risk_monitor->setRecoveryConfig(_config.risk.recovery);

    // 2026-09-19③ 批次B: 单一填充链 — 5 键全部经 FutuConfigMap→CoordinatorConfig
    // (契约测试 test_futu_config_map.cpp 覆盖), 不再直读 _config.closeout。
    // 消除原"路径A(FutuConfigMap)/路径B(assembler直填)"双链: 双链下任一链单独变更会使
    // CloseoutTrigger(读CoordinatorConfig)与RiskMonitor(读自有副本)的收盘窗口判定分叉,
    // 且审计/契约测试均不可见。装配顺序保证: coordinator loadConfig+override 均先于本处。
    CloseoutConfig closeout_cfg;
    closeout_cfg.minutes_before = cc.closeout_minutes_before;
    closeout_cfg.max_retries = cc.closeout_max_retries;
    closeout_cfg.retry_interval_ms = cc.closeout_retry_interval_ms;
    closeout_cfg.night_close_time = cc.night_close_time;
    closeout_cfg.night_minutes_before = cc.night_minutes_before;
    _risk_monitor->setCloseoutConfig(closeout_cfg);
    // 方向软禁单源: RM 的 block/isBlocked 直接读写 _trading_state 原子位
    _risk_monitor->setTradingStateForGate(&s._trading_state);

    // scout 撤单软预算保护的纯只读窗口使用率来源 (RM 晚于 Quoter 创建, 在此统一注入)
    for (auto& kv : s._quoters) {
        if (kv.second) {
            kv.second->setCancelWindowUsageFn([sp = &s]() {
                return sp->_risk_monitor ? sp->_risk_monitor->getCancelWindowUsageRatio() : 0.0;
            });
        }
    }

    // CORE-09: 告警桥 sink 接线 -> FutuUiBridge 推送 risk_alert (type 固定 "risk_alert", code=alertType, text 带 sid 前缀)
    {
        UftFutuMmStrategy* sp = &s;
        _risk_monitor->setAlertBridgeSink([sp](const std::string& alertType, const std::string& detail) {
            if (sp->_shutting_down.load(std::memory_order_acquire))
                return;
            sp->pushRiskAlertToBridge(alertType, detail);
        });
        // CORE-12c/12d: 恢复额外门 —— arb 组合止损告警仍越限 (>0.8*portfolioStopLoss) 时拒绝任何恢复;
        // 其它 halt 若组合当前正处 arb 止损触发区间也保守不恢复 (触发源消除后才允许恢复)。
        _risk_monitor->setRecoveryExtraGate([sp](const FutuPortfolio*) -> bool {
            if (sp->_shutting_down.load(std::memory_order_acquire) ||
                sp->_startup_aborted.load(std::memory_order_acquire))
                return false;
            return !sp->_spread_arb_manager || !sp->_spread_arb_manager->hasActivePortfolioStopLossAlert();
        });
    }

    WTSLogger::info("FutuRiskMonitor: maxOrdersPerSec={}, maxCancelsPerSec={}, cooldownMs={}, recoveryThreshold={}, "
                    "maxDeltaChangePerSec={}",
                    _config.risk.rate_limits.max_orders_per_sec,
                    _config.risk.rate_limits.max_cancels_per_sec,
                    _config.risk.recovery.cooldown_ms,
                    _config.risk.recovery.recovery_threshold,
                    _config.risk.rate_limits.max_delta_change_per_sec);

    // Register with coordinator
    if (_coordinator) {
        deps.risk_monitor = _risk_monitor.get();
    }

    // 19.33: CloseoutOrchestrator 切片改由统一聚合下发 (消灭 orch_deps 第二填充源)。
    // 与 RiskMonitor 同链 (FutuConfigMap→CoordinatorConfig), 消灭最后的直读双链。
    deps.executor = _closeout_executor.get();
    deps.anchor_code = &_config.anchor_code;
    deps.close_time = cc.close_time;
    deps.flatten_position = cc.closeout_flatten_position;
    deps.strategy_id = s.id();
    deps.closeout_orch = &_closeout_orch;
    // 19.34: Orchestrator 的 Deps 延后到 wireDeps 之后经 wiredDeps() 接线
    // (cancel_all_quotes/flush_bilateral_stats 回调由 coordinator 单点填充并存储;
    //  此处提前接线会使回调为空 — 生命周期: assembler 栈对象不可捕获)

    //------------------------------------------------------------
    // 7. MarketDataContext（核心行情上下文）
    // V8-P0-4: 传入合约信息装配 setContract/setLargeTradeThreshold
    // (此前 tick_size 恒为默认 0.2, EC 实际 0.5 -> depth_imbalance 偏差 2.5 倍)
    //------------------------------------------------------------
    for (const auto& ci : _contract_infos) {
        _market_data.emplace(ci.code,
                             FutuComponentFactory::createMarketDataContext(coord_cfg, ci.code, ci.tick_size));
    }
    WTSLogger::info("MarketDataContext: mandatory core enabled");

    //------------------------------------------------------------
    // 7.1 SignalAggregator（信号聚合器）- 新信号架构
    //------------------------------------------------------------
    if (_config.modules.use_market_making && coord_cfg.use_signal_aggregator) {
        SignalAggregatorConfig sig_cfg;
        wtp::WTSVariant* root = coord_cfg._raw_variant;
        wtp::WTSVariant* modules_v = root ? root->get("modules") : nullptr;
        if (modules_v) {
            wtp::WTSVariant* sig_v = modules_v->get("signalAggregator");
            if (sig_v)
                sig_cfg = SignalAggregatorConfig::fromVariant(sig_v);
        }

        // C3-06: model.type 校验失败设 ok=false 并走统一 fail-closed 尾部 (不再裸 return 跳过 wireDeps 却继续跑完 on_init)
        if (!sig_cfg.valid) {
            WTSLogger::fatal("SignalAggregator: config invalid (unsupported model.type) -> ok=false, routing to "
                             "unified fail-closed tail (_startup_aborted)");
            ok = false;
            if (fail_reason.empty())
                fail_reason = "signalAggregator.model.type unsupported";
        } else {
            for (const auto& ci : _contract_infos) {
                auto aggregator = std::make_unique<SignalAggregator>(sig_cfg);

                // Configure LeadLag: anchor contract is the lead for all non-anchor contracts
                if (sig_cfg.use_lead_lag && !_config.anchor_code.empty()) {
                    if (ci.code != _config.anchor_code) {
                        aggregator->addLeadContract(_config.anchor_code, 1.0);
                    }
                }

                _signal_aggregators[ci.code] = std::move(aggregator);
            }

            WTSLogger::info("SignalAggregator: {} aggregators initialized "
                            "(ofi={:.2f}, trade={:.2f}, book={:.2f}, mom={:.2f}, lead_lag={:.2f})",
                            _signal_aggregators.size(),
                            sig_cfg.ofi_weight,
                            sig_cfg.trade_weight,
                            sig_cfg.book_imbalance_weight,
                            sig_cfg.momentum_weight,
                            sig_cfg.lead_lag_weight);
        }
    } else if (_config.modules.use_market_making) {
        WTSLogger::info("SignalAggregator: skipped (use_signal_aggregator=false, using legacy architecture)");
    }

    //------------------------------------------------------------
    // 9. ToxicFlowDetector（毒性流动检测器）(仅做市)
    //------------------------------------------------------------
    if (_config.modules.use_market_making && _config.modules.use_toxicity_detector) {
        _toxicity_detector = FutuComponentFactory::createToxicFlowDetector(coord_cfg);

        // Register with coordinator
        if (_coordinator) {
            deps.toxicity = _toxicity_detector.get();
        }

        WTSLogger::info("ToxicFlowDetector: created");
    } else {
        WTSLogger::info("ToxicFlowDetector: disabled");
    }

    //------------------------------------------------------------
    // 9.5 SelfTradeCalibrator（统一管理自身成交，供毒性检测和综合信号使用）
    //------------------------------------------------------------
    {
        _self_trade_calibrator = FutuComponentFactory::createSelfTradeCalibrator(coord_cfg);
    }

    // 校准器 tick_size 按每个合约注册 (T 交接 setContractTickSize per-code), anchor 另设全局默认回退;
    // ci.code (两段 EXCH.CODE) 与 fullCodeToStdCode(ci.code) (三段 EXCH.pid.CODE) 同时注册同一 tick_size,
    // 保证 recordFill / getCalibration 无论传哪种格式都查到同一 per-code tick_size。
    for (const auto& ci : _contract_infos) {
        if (ci.tick_size > 0 && std::isfinite(ci.tick_size)) {
            _self_trade_calibrator->setContractTickSize(ci.code, ci.tick_size);
            const std::string std3 = fullCodeToStdCode(ci.code);
            if (std3 != ci.code)
                _self_trade_calibrator->setContractTickSize(std3, ci.tick_size);
            if (ci.code == _config.anchor_code)
                _self_trade_calibrator->setTickSize(ci.tick_size);
        }
    }

    // v2.1: retreatTicks / retreatCooldownMs 不再借道 SelfTradeCalibratorConfig 载体, 装配层直接读取
    // modules.selfTradeCalibrator 下该两键注入 Quoter 统一主 retreat 内核 (noteRead 正常记账, 原清洗规则不变)
    double main_retreat_ticks = 2.0;
    uint32_t main_retreat_cooldown_ms = 3000;
    {
        wtp::WTSVariant* coord_root = _coordinator ? _coordinator->getConfig()._raw_variant : nullptr;
        wtp::WTSVariant* modules_node = coord_root ? coord_root->get("modules") : nullptr;
        wtp::WTSVariant* cal_node = modules_node ? modules_node->get("selfTradeCalibrator") : nullptr;
        if (cal_node) {
            main_retreat_ticks = FutuConfig::readDouble(cal_node, "retreatTicks", 2.0);
            main_retreat_cooldown_ms = FutuConfig::readUInt32(cal_node, "retreatCooldownMs", 3000);
        }
        if (!(main_retreat_ticks >= 0.0) || !std::isfinite(main_retreat_ticks))
            main_retreat_ticks = 2.0;
    }
    for (auto& kv : _quoters) {
        if (kv.second)
            kv.second->setMainRetreatParams(main_retreat_ticks, main_retreat_cooldown_ms);
    }

    // 将校准器设置到毒性检测器（统一使用 SelfTradeCalibrator 管理 Fill 记录）
    if (_toxicity_detector) {
        _toxicity_detector->setSelfTradeCalibrator(_self_trade_calibrator.get());
    }

    // Register with coordinator
    if (_coordinator) {
        deps.self_trade_calibrator = _self_trade_calibrator.get();
    }

    {
        WTSLogger::info("SelfTradeCalibrator: created");
    }

    //------------------------------------------------------------
    // 11. PerformanceAnalyzer（绩效分析器）
    //------------------------------------------------------------
    if (_config.modules.use_performance_analyzer) {
        _perf_analyzer = FutuComponentFactory::createPerformanceAnalyzer(coord_cfg);
        WTSLogger::info("PerformanceMonitor: latencyThreshold={}ns", _config.perf.monitor_latency_threshold);
    } else {
        WTSLogger::info("PerformanceAnalyzer: disabled");
    }

    //------------------------------------------------------------
    // 12. PerformanceMonitor（性能监控）
    //------------------------------------------------------------
    if (_config.modules.use_performance_monitor) {
        _performance_monitor = FutuComponentFactory::createPerformanceMonitor(coord_cfg);
        if (_performance_monitor)
            _performance_monitor->setStrategyTag(s.id()); // [PERF] kpi 行尾带 sid=<tag> 区分 MA/EC

        // 接线到 Coordinator — 旧代码漏接, 协调器内 recordTickToQuote 因空指针永不执行
        deps.perf_monitor = _performance_monitor.get();
        TscClock::calibrate(); // P0: rdtsc→ns 系数一次性校准 (10ms)
        // 19.28: PERF 吞吐计数接线 — quotes/orders/cancels/fills 计数器自初版起
        // 从未被喂养 (PERF 面板恒 0)。FutuQuoter 与 OrderRouter 均 optional 持有。
        for (auto& kv : _quoters)
            kv.second->setPerformanceMonitor(_performance_monitor.get());
        if (_order_router)
            _order_router->setPerformanceMonitor(_performance_monitor.get());
        WTSLogger::info("PerformanceMonitor: latencyThreshold={}ns", _config.perf.monitor_latency_threshold);
    } else {
        WTSLogger::info("PerformanceMonitor: disabled");
    }

    // B4-07: Quoter/Router 内部实际发出的撤单请求成功时计入 RM 撤单请求滑窗 (不再依赖撤成回报误计)。
    // 生命周期: RM 在策略成员声明序中先于 router/quoters 析构 (后声明者先析构), router/quoters 析构不触发 hook, 安全。
    if (_risk_monitor) {
        FutuRiskMonitor* rm_raw = _risk_monitor.get();
        auto cancel_cnt_fn = [rm_raw]() { if (rm_raw) rm_raw->recordCancelRequest(); };
        if (_order_router)
            _order_router->setCancelRequestHook(cancel_cnt_fn);
        for (auto& kv : _quoters) {
            if (kv.second)
                kv.second->setCancelRequestHook(cancel_cnt_fn);
        }
    }

    //------------------------------------------------------------
    // 14. SpreadArbitrageManager（跨期价差套利管理器）
    // 独立配置文件: 从 config 中读取 spread_arbitrage_config
    //------------------------------------------------------------
    if (_config.modules.use_spread_arbitrage) {
        _spread_arb_manager = std::make_unique<SpreadArbitrageManager>();

        // 加载独立配置文件
        std::string arb_cfg_path =
            _config.spread_arbitrage_config.empty() ? "spread_arbitrage.yaml" : _config.spread_arbitrage_config;

        // B-1 / D1-02b: 解析前归一腿码 + 唯一 loadConfigVariant 解析主体 (不再 remove+手工重填+add 重建 pair)
        const bool mgr_loaded = loadNormalizedArbConfig(*_spread_arb_manager, arb_cfg_path);

        if (mgr_loaded) {
            WTSLogger::info("SpreadArbitrageManager: loaded config from {} (legs normalized pre-parse)", arb_cfg_path);
        } else {
            // C3-06①: loadConfig 失败或腿码非法 -> 兜底 enabled=false (绝不文件损坏默认开套利!), 打 FATAL 日志
            SpreadArbitrageConfig arb_cfg;
            arb_cfg.enabled = false;
            arb_cfg.enhance_market_making = false;
            arb_cfg.max_total_position = arb_cfg.fallback_max_total_position;
            _spread_arb_manager->setConfig(arb_cfg);

            WTSLogger::fatal("SpreadArbitrageManager: loadConfig FAILED from {} -> fallback arb_cfg.enabled=false "
                             "(fail-closed, NEVER default-enable arbitrage on corrupt file)", arb_cfg_path);
        }

        _spread_arb_manager->setPortfolio(_portfolio.get());
        const uint32_t in_flight_timeout_ms = _spread_arb_manager->getConfig().in_flight_timeout_ms;
        _spread_arb_manager->setInFlightTimeoutMs(in_flight_timeout_ms);
        WTSLogger::info("SpreadArbitrageManager: B-3 gate enabled (Portfolio SSOT, in_flight_timeout={}ms, mgr_enabled={})",
                        in_flight_timeout_ms, _spread_arb_manager->isEnabled());
    } else {
        WTSLogger::info("SpreadArbitrageManager: disabled");
    }
    //------------------------------------------------------------
    // 15. SelfTradePrevention（自成交防护模块）
    //------------------------------------------------------------
    if (_config.modules.use_self_trade_prevention || _config.modules.use_spread_arbitrage) {
        _stp = FutuComponentFactory::createSelfTradePrevention(coord_cfg, _order_tracker.get());
        WTSLogger::info("SelfTradePrevention: enabled, strategy=CANCEL_MM, using UnifiedOrderTracker");
    }

    //------------------------------------------------------------
    // 16. AsyncArbitrageExecutor（异步套利执行器）
    //------------------------------------------------------------
    if (_config.modules.use_spread_arbitrage) {
        _async_arb = FutuComponentFactory::createAsyncArbitrageExecutor(coord_cfg);
        // F-core P1-4 阶段 2(2026-09-19): asyncExecutor 配置来自 spread_arbitrage.yaml
        //   (此前只有编译期默认 = "已知无入口键"); 缺省时与 AsyncArbConfig 默认逐字一致。
        _async_arb->setConfig(_spread_arb_manager->asyncExecutorConfig());
        _async_arb->setArbitrageManager(_spread_arb_manager.get());
        _async_arb->setSelfTradePrevention(_stp.get());
        // A10: 接线利润门槛 (此前 setMinProfitThreshold 无调用者, 价格调整成本检查恒放行)
        _async_arb->setMinProfitThreshold(_spread_arb_manager->getConfig().min_profit_threshold_ticks);
        deps.async_arb = _async_arb.get();   // 19.33: Bridge 成员别名同源填充 (不依赖 coordinator)
        if (_coordinator) {
            deps.arb_executor = _async_arb.get();
            deps.arb_manager = _spread_arb_manager.get(); // B2: 平仓 intent 查询通道
        }
        // B5: 过冲保险丝 — Portfolio sign-flip → arb_manager->onOvershootDetected
        if (_portfolio) {
            _portfolio->setArbManager(_spread_arb_manager.get());
        }

        // 设置每个合约的 tick size（用于套利订单价格调整）
        for (const auto& ci : _contract_infos) {
            if (ci.tick_size > 0) {
                _async_arb->updateTickSize(ci.code, ci.tick_size);
            }
        }

        WTSLogger::info("AsyncArbitrageExecutor: enabled, signalInterval=5000us, ticksPerSignal=5");

        // 19.33: ArbExecutionBridge 切片改由统一聚合下发 (消灭 bridge_deps 第三填充源)
        deps.stp = _stp.get();
        deps.contract_infos = &_contract_infos;
        deps.use_spread_arbitrage = _config.modules.use_spread_arbitrage;
        // B-1: 开仓交易时段/小节休市硬门（纯只读时段判定；纯平仓与对冲逃生不受本门拦截）
        deps.arb_order_session_allowed = [sp = &s](wtp::IUftStraCtx* c, const std::string& code) -> bool {
            return sp->_coordinator && !sp->_coordinator->isSectionBreakActive() &&
                   sp->_coordinator->isOrderSubmissionAllowed(c, code.c_str());
        };
        _arb_bridge.setDeps(deps);
    } else {
        WTSLogger::info("AsyncArbitrageExecutor: disabled");
    }

    // B7: trading_state must be set before wireDeps (was setTradingState call)
    // 19.33: 已上移至 deps 核心填充区 (orchestrator 切片提前消费)
    // CORE-12c: ApplicationDeps::arb_emergency_handler 接线到策略命令队列 (投递到 _cb_mtx 域执行, 不在调用方线程裸写状态)
    deps.arb_emergency_handler = [sp = &s](wtp::IUftStraCtx* /*c*/, const std::string& reason) {
        if (sp->_shutting_down.load(std::memory_order_acquire))
            return;
        sp->postCommand(UftFutuMmStrategy::PendingCommand::Type::ArbEmergency, 0, 0.0,
                        reason.empty() ? std::string("ApplicationDeps.arb_emergency_handler") : reason);
    };
    if (!deps.validate("FutuModuleAssembler")) {
        ok = false;
        if (fail_reason.empty())
            fail_reason = "ApplicationDeps::validate returned false";
    }

    if (_coordinator) {
        // V10-R8-a: 风暴护栏恢复挂钩 (须先于 wireDeps, RiskCoordinator::Deps 聚合初始化消费)
        _coordinator->setResumeStateHooks(&s._quoting_paused_since, &s._order_error_count);
        _coordinator->wireDeps(deps);      // B7: consolidated dep wiring (replaces 15 setters + setTradingState)
        _coordinator->validateDeps();      // B7: fail-fast validation
        // 19.33: RiskLiquidator 单点接线 (原 RuntimeOps/RiskCoordinator 两处按次 setDeps 收编)
        s._liquidator.setDeps(deps);
        // 19.34: CloseoutOrchestrator 自 coordinator wiredDeps() 接线 (回调单填充源)
        _closeout_orch.setDeps(_coordinator->wiredDeps());
    }

    // 报告遗留一-4 (2026-12-25 用户授权): 回测模式统一只读注入回放时钟源, 消除撤单维护/槽位收敛/补挂节流/
    // closeout 执行与重试退避对真实 steady/wall 时钟推进的依赖; 单测显式 set*ClockForTest 钩子仍最高优先。
    // 实盘 _is_backtest=false 不进入本块, 保持原 steady/wall 时钟路径零变化。
    if (s._is_backtest) {
        auto replayNowFn = [sp = &s]() -> uint64_t {
            return sp->_exchange_time_ms.load(std::memory_order_acquire);
        };
        if (_coordinator) {
            _coordinator->setReplayClockMode(true);
            _coordinator->setRiskCoordReplayClockSource(replayNowFn); // IRREVERSIBLE 持续强平 500ms 节流改走回放时钟
        }
        for (auto& kv : _quoters) {
            if (kv.second)
                kv.second->setReplayClockMode(true, replayNowFn);
        }
        if (_closeout_executor)
            _closeout_executor->setReplayClockSource(replayNowFn);
        if (_risk_monitor)
            _risk_monitor->setCloseoutReplayClock(true);
        _closeout_orch.setReplayClockMode(true);
        s._error_decay_replay_clock = true; // 30s 无错衰减写读统一回放时钟域
    }

    // R1: 如果 WtUftRunner 在 init 之前已注入 _event_notifier,
    // 此时所有下游(_risk_monitor / _spread_arb_manager)均已创建, 完成注入
    if (_event_notifier) {
        s.setEventNotifier(_event_notifier);
    }

    //------------------------------------------------------------
    // 初始化计数器
    //------------------------------------------------------------
    _tick_count = 0;
    // _param_update_interval 从配置读取

    // 从配置更新下单错误处理参数
    // order_error_threshold used directly from _config.order_control

    //------------------------------------------------------------
    // v7.7 A3: 依赖完备性校验 (启动期 fail-fast)
    //   20+ 裸指针 setter 注入, 生命周期靠口头约定; 此处收口断言
    //   核心依赖非空, 把运行期空指针崩溃前移为启动期明确报错。
    //------------------------------------------------------------
    {
        uint32_t dep_errors = 0;
        auto require = [&](const void* p, const char* name) {
            if (!p) {
                WTSLogger::error("[ASSEMBLY] REQUIRED dependency missing: {}", name);
                dep_errors++;
            }
        };
        require(_coordinator.get(), "coordinator");
        require(_portfolio.get(), "portfolio");
        require(_order_tracker.get(), "order_tracker");
        require(_order_router.get(), "order_router");
        require(_risk_monitor.get(), "risk_monitor");
        require(_closeout_executor.get(), "closeout_executor");
        // 最终生效 MM 开关: _config.modules 已与 coord_cfg 同源同步, OR coordinator 终值防任何后续漂移
        const bool mm_effective = _config.modules.use_market_making ||
                                  (_coordinator && _coordinator->getConfig().use_market_making);
        if (mm_effective) {
            if (_quoters.empty()) {
                WTSLogger::error("[ASSEMBLY] REQUIRED: quoters empty (MM enabled)");
                dep_errors++;
            }
            if (_config.modules.use_spread_optimizer && _spread_optimizers.empty()) {
                WTSLogger::error("[ASSEMBLY] REQUIRED: spread_optimizers empty (MM enabled, spread_optimizer enabled)");
                dep_errors++;
            }
            require(_correlation_manager.get(), "correlation_manager (MM enabled)");
        }
        if (_config.modules.use_spread_arbitrage) {
            require(_spread_arb_manager.get(), "spread_arb_manager (arb enabled)");
            require(_async_arb.get(), "async_arb (arb enabled)");
            require(_stp.get(), "stp (arb enabled)");
        }
        if (dep_errors > 0) {
            WTSLogger::error(
                "[ASSEMBLY] {} required dependencies MISSING - strategy will misbehave, review assembly order!",
                dep_errors);
            ok = false;
            if (fail_reason.empty())
                fail_reason = std::to_string(dep_errors) + " required dependencies missing";
        } else {
            WTSLogger::info("[ASSEMBLY] dependency completeness check passed (0 missing)");
        }
    }

    // 统一 fail-closed 尾部: ok=false / 关键依赖缺失 -> 回写 _startup_aborted=true 并硬停报价/风控/arb,
    // on_init 在 initBusinessModules 后立即检查 _startup_aborted 中止后续 timer/arb 启动/订阅/报价。
    if (!ok) {
        s._startup_aborted.store(true, std::memory_order_release);
        _trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED);
        if (_risk_monitor)
            _risk_monitor->haltTrading(RiskCategory::IRREVERSIBLE);
        if (_async_arb)
            _async_arb->setEnabled(false);
        if (_spread_arb_manager)
            _spread_arb_manager->disable();
        WTSLogger::fatal("FutuModuleAssembler: assembly FAIL-CLOSED, s._startup_aborted=true, reason={}", fail_reason);
    }
}

bool FutuModuleAssembler::loadNormalizedArbConfig(SpreadArbitrageManager& mgr, const std::string& arb_cfg_path)
{
    // B-1 / D1-02b: 腿码归一必须在解析 pair 参数与 pair_id 之前完成。
    // pnode->append(key, str) 底层 map->add 替换旧值并 release, 随后 loadConfigVariant 走唯一解析主体。
    wtp::WTSVariant* arb_yaml_root = WTSCfgLoader::load_from_file(arb_cfg_path.c_str());
    if (!arb_yaml_root)
        return false;

    bool arb_load_ok = true;
    wtp::WTSVariant* arb_sec = arb_yaml_root->get("spread_arbitrage");
    wtp::WTSVariant* pairs_v = arb_sec ? arb_sec->get("pairs") : nullptr;
    if (pairs_v && pairs_v->isArray()) {
        for (uint32_t pi = 0; pi < pairs_v->size(); ++pi) {
            wtp::WTSVariant* pnode = pairs_v->get(pi);
            if (!pnode || pnode->type() != wtp::WTSVariant::VT_Object)
                continue;
            const std::string pid = FutuConfig::readString(pnode, "id", "");
            const std::string raw_l1 = FutuConfig::readString(pnode, "leg1", "");
            const std::string raw_l2 = FutuConfig::readString(pnode, "leg2", "");
            std::string n1, n2;
            const bool ok1 = FutuConfigLoader::normalizeTwoSegCode(raw_l1, n1);
            const bool ok2 = FutuConfigLoader::normalizeTwoSegCode(raw_l2, n2);
            if (!ok1 || !ok2) {
                WTSLogger::fatal("FutuModuleAssembler: invalid arb leg code in pair '{}' (leg1='{}', leg2='{}') -> "
                                 "disable spread arbitrage fail-closed",
                                 pid, raw_l1, raw_l2);
                arb_load_ok = false;
                break;
            }
            if (n1 != raw_l1)
                pnode->append("leg1", n1.c_str());
            if (n2 != raw_l2)
                pnode->append("leg2", n2.c_str());
        }
    }

    const bool mgr_loaded = arb_load_ok ? mgr.loadConfigVariant(arb_yaml_root, arb_cfg_path) : false;
    arb_yaml_root->release();
    return mgr_loaded;
}

//---------------- P0 装配守卫单测受控通道实现 (仅测试调用, 生产零调用) ----------------

void FutuModuleAssembler::testSetupForAssemble(UftFutuMmStrategy& s, const std::string& coord_path,
                                               const std::string& arb_path,
                                               const std::vector<std::string>& codes)
{
    s._startup_aborted.store(false, std::memory_order_release);
    s._is_backtest = true;
    s._config.is_backtest = true;
    s._config.coordinator_config = coord_path;
    s._config.spread_arbitrage_config = arb_path;
    s._config.anchor_code = codes.empty() ? std::string() : codes.front();
    s._contract_infos.clear();
    for (const auto& code : codes) {
        ContractInfo ci{};
        ci.code = code;
        ci.raw_code = code;
        ci.multiplier = 15.0;
        ci.tick_size = 1.0;
        ci.max_position = 50.0;
        ci.max_delta = 30.0;
        ci.close_time = 150000;
        s._contract_infos.push_back(ci);
    }
}

bool FutuModuleAssembler::testStartupAborted(const UftFutuMmStrategy& s)
{
    return s._startup_aborted.load(std::memory_order_acquire);
}

bool FutuModuleAssembler::testModuleMarketMaking(const UftFutuMmStrategy& s)
{
    return s._config.modules.use_market_making;
}

bool FutuModuleAssembler::testModuleSpreadArb(const UftFutuMmStrategy& s)
{
    return s._config.modules.use_spread_arbitrage;
}

size_t FutuModuleAssembler::testQuoterCount(const UftFutuMmStrategy& s)
{
    return s._quoters.size();
}

size_t FutuModuleAssembler::testSpreadOptimizerCount(const UftFutuMmStrategy& s)
{
    return s._spread_optimizers.size();
}

StrategyCoordinator* FutuModuleAssembler::testCoordinator(UftFutuMmStrategy& s)
{
    return s._coordinator.get();
}

SpreadArbitrageManager* FutuModuleAssembler::testArbManager(UftFutuMmStrategy& s)
{
    return s._spread_arb_manager.get();
}

void FutuModuleAssembler::loadContractInfos(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx)
{
    auto& _contract_infos = s._contract_infos;
    auto& _session_cache = s._session_cache;
    auto& _config = s._config;

    // V8-R4: 策略壳 _last_mid 预填已删 -- Coordinator initLastMid 为唯一属主

    for (auto& ci : _contract_infos) {
        std::string stdCode = fullCodeToStdCode(ci.code);
        WTSCommodityInfo* commInfo = ctx->stra_get_comminfo(stdCode.c_str());

        if (commInfo) {
            _session_cache[ci.code] = {commInfo, commInfo->getSessionInfo()};
            WTSLogger::debug("UftFutuMmStrategy[{}] Session cache added: {} -> sessInfo={}",
                             s.id(),
                             ci.code,
                             (void*)commInfo->getSessionInfo());

            if (ci.multiplier <= 0)
                ci.multiplier = commInfo->getVolScale();
            if (ci.tick_size <= 0)
                ci.tick_size = commInfo->getPriceTick();

            if (commInfo->getSessionInfo()) {
                const auto& sections = commInfo->getSessionInfo()->getTradingSections();
                uint32_t dayCloseTime = 150000;
                uint32_t dayEndMaxHhmm = 0; // 非夜盘 section 的最大 end_raw (HHMM), 保证白盘 closeTime 稳定不取数组末项
                uint32_t nightCloseTime = 0; // 0 = 无夜盘

                for (const auto& section : sections) {
                    uint32_t startTime = section.first_raw;
                    uint32_t endTime = section.second_raw;

                    // §4.5-3 白盘收盘: 只统计非夜盘 section (start 落在 [06:00, 18:00) 且 end 在 (06:00, 18:00] 内,
                    // 排除 start>=2000 的夜盘段、凌晨 <=600 跨日段与不跨日夜盘 21xx-23xx 段), 取最大 end_raw。
                    if (startTime >= 600 && startTime < 1800 && endTime > 600 && endTime <= 1800) {
                        if (endTime > dayEndMaxHhmm) {
                            dayEndMaxHhmm = endTime;
                            dayCloseTime = endTime * 100; // HHMM -> HHMMSS (如 1500 -> 150000)
                        }
                    }

                    // 夜盘收盘: endTime <= 600 (凌晨，如 100=01:00, 230=02:30)
                    //           或 startTime >= 2100 且 endTime <= 2359 (不跨日，如 2300, 2330)
                    if (endTime <= 600 && endTime > 0) {
                        // 跨日品种: 夜盘收盘在凌晨 (01:00, 02:30)
                        nightCloseTime = endTime; // 保持HHMM格式 (如 230)
                    } else if (startTime >= 2100 && endTime <= 2359 && endTime > 600) {
                        // 不跨日品种: 夜盘收盘在当晚 (23:00, 23:30)
                        nightCloseTime = endTime; // 保持HHMM格式 (如 2300)
                    }
                }

                ci.close_time = dayCloseTime;
                ci.night_close_time = nightCloseTime;
            } else {
                ci.close_time = 150000;
            }

            if (ci.code == _config.anchor_code) {
                _config.closeout.close_time = ci.close_time;
                _config.closeout.night_close_time = ci.night_close_time;
            }

            WTSLogger::info("UftFutuMmStrategy[{}] contract {} from base: multiplier={}, tickSize={}, closeTime={}, "
                            "nightCloseTime={}",
                            s.id(),
                            ci.code,
                            ci.multiplier,
                            ci.tick_size,
                            ci.close_time,
                            ci.night_close_time);
        } else {
            if (ci.multiplier <= 0)
                ci.multiplier = 1.0;
            if (ci.tick_size <= 0)
                ci.tick_size = 0.2;
            ci.close_time = 150000;
            WTSLogger::warn(
                "UftFutuMmStrategy[{}] contract {} not found in base data, using defaults", s.id(), ci.code);
        }
    }

}

} // namespace futu
