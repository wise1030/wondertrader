/*!
 * \file SignalAggregator.h
 * \brief Aggregates multiple signal sources into a unified SignalContext
 */
#pragma once

#include "infra/HotLogGate.h" // F-core P0-B: 热路径日志闸门
#include <string>
#include <vector>
#include <deque>
#include <memory>
#include <array>
#include <unordered_map>
#include "config/FutuConfig.h"
#include "signals/ISignalSource.h"
#include "signals/MarketDataContext.h"
#include "signals/VolatilitySignalSource.h"
#include "signals/OFISignalSource.h"
#include "signals/TradeFlowSignalSource.h"
#include "signals/BookImbalanceSignalSource.h"
#include "signals/MomentumSignalSource.h"
#include "signals/LeadLagSignalSource.h"
#include "signals/ICWeightTracker.h"
#include "infra/FutuTime.h"
#include "../../WTSTools/WTSLogger.h"

namespace futu
{

struct SignalAggregatorConfig
{
    // 信号源开关 (由 fromVariant 根据 signals.* presence 自动设置)
    bool use_volatility = true; // 辅助信号, 始终启用
    bool use_ofi = false;
    bool use_trade_flow = false;
    bool use_book_imbalance = false;
    bool use_momentum = false;
    bool use_lead_lag = false;

    // 配置有效性标志 (model.type 校验失败时置 false)
    bool valid = true;

    // 信号源参数
    uint32_t volatility_window = 100;
    uint32_t ofi_window = 50;
    uint32_t trade_flow_window = 100;
    uint32_t momentum_window = 50;
    uint32_t lead_lag_window = 50;

    // 阈值参数 (V8-S10: 默认值同步 _ec_5d 实测标定 p95/p99.5, 旧 0.002/0.004
    // 对 EC 不可达)
    double vol_elevated = 0.0005; // should_widen + vol_tier -> ELEVATED (统一阈值)
    double vol_extreme = 0.0017;  // vol_tier -> EXTREME (should_pause)
    uint32_t vol_stats_log_interval = 0; // V8-S10: vol 分布统计埋点间隔 (0=关闭, 标定用)

    // Alpha 权重配置
    double ofi_weight = 0.35;
    double trade_weight = 0.25;
    double book_imbalance_weight = 0.20;
    double momentum_weight = 0.15;
    double lead_lag_weight = 0.05;
    double strong_threshold = 0.7;

    // 交易流/订单簿/动量/领先滞后子参数
    double large_trade_threshold = 50.0;
    double book_imbalance_threshold = 0.2;
    double momentum_ema_alpha = 0.1;

    // B3(2026-08-24②): 归一化/IC 簿记节律可配 (原编译期常量)
    uint32_t rolling_window = 500;    ///< p95 幅度归一化滚动窗口
    uint32_t rolling_interval = 20;   ///< p95 重算间隔 (tick)
    uint32_t ic_update_interval = 50; ///< IC 更新间隔 (tick)

    // B5(2026-08-24②) / Wave1-T: alpha 时效老化 (仅作用于持久化 last-value 的 LEAD_LAG 通道;
    // 安全默认 3000ms；配置 0 也由 LeadLagSignalSource 回落安全默认 3000ms，不再永不超时)
    uint32_t lead_lag_max_age_ms = 3000;

    uint32_t warmup_ticks = 50;

    static SignalAggregatorConfig fromVariant(wtp::WTSVariant* v)
    {
        SignalAggregatorConfig c;
        // 默认所有 alpha 信号禁用, volatility 始终启用 (已在构造函数中设置)

        //------------------------------------------------------------
        // 1. 解析 signals.* (数据层): presence = enabled
        //------------------------------------------------------------
        wtp::WTSVariant* signals = v->get("signals");
        if (signals) {
            // OFI
            wtp::WTSVariant* ofi = signals->get("ofi");
            if (ofi) {
                c.use_ofi = true;
                c.ofi_window = FutuConfig::readUInt32(ofi, "window", 50);
            }
            // TradeFlow
            wtp::WTSVariant* tf = signals->get("trade_flow");
            if (tf) {
                c.use_trade_flow = true;
                c.trade_flow_window = FutuConfig::readUInt32(tf, "window", 100);
                c.large_trade_threshold = FutuConfig::readDouble(tf, "largeTradeThreshold", 50.0);
            }
            // BookImbalance
            wtp::WTSVariant* bi = signals->get("book_imbalance");
            if (bi) {
                c.use_book_imbalance = true;
                c.book_imbalance_threshold = FutuConfig::readDouble(bi, "threshold", 0.2);
            }
            // Momentum
            wtp::WTSVariant* mom = signals->get("momentum");
            if (mom) {
                c.use_momentum = true;
                c.momentum_window = FutuConfig::readUInt32(mom, "window", 50);
                c.momentum_ema_alpha = FutuConfig::readDouble(mom, "emaAlpha", 0.1);
            }
            // LeadLag
            wtp::WTSVariant* ll = signals->get("lead_lag");
            if (ll) {
                c.use_lead_lag = true;
                c.lead_lag_window = FutuConfig::readUInt32(ll, "window", 50);
                c.lead_lag_max_age_ms = FutuConfig::readUInt32(ll, "maxAgeMs", 3000); // 0 运行时回落 3000ms
            }
        }

        //------------------------------------------------------------
        // 2. 解析 model.* (模型层): type 校验 + 权重
        //------------------------------------------------------------
        wtp::WTSVariant* model = v->get("model");
        if (model) {
            // type 严格校验
            std::string mtype = FutuConfig::readString(model, "type", "linear");
            // v2.2: combiner 实际融合在 computeAlpha 内联完成，仅支持 linear；直接字符串校验 (等价原内置单模型注册表 has 检查)
            if (mtype != "linear") {
                WTSLogger::error("SignalAggregator: unsupported model type: {} (registered: linear)", mtype);
                c.valid = false;
                return c;
            }
            // 权重
            wtp::WTSVariant* weights = model->get("weights");
            if (weights) {
                c.ofi_weight = FutuConfig::readDouble(weights, "ofi", 0.35);
                c.trade_weight = FutuConfig::readDouble(weights, "trade_flow", 0.25);
                c.book_imbalance_weight = FutuConfig::readDouble(weights, "book_imbalance", 0.20);
                c.momentum_weight = FutuConfig::readDouble(weights, "momentum", 0.15);
                c.lead_lag_weight = FutuConfig::readDouble(weights, "lead_lag", 0.05);
            } else {
                WTSLogger::warn("SignalAggregator: model.weights not configured, using default weights");
            }
            // B3: 归一化/IC 簿记节律 (缺省=原编译期常量)
            c.rolling_window = FutuConfig::readUInt32(model, "rollingWindow", 500);
            c.rolling_interval = FutuConfig::readUInt32(model, "rollingInterval", 20);
            c.ic_update_interval = FutuConfig::readUInt32(model, "icUpdateInterval", 50);
            c.strong_threshold = FutuConfig::readDouble(model, "strongThreshold", 0.7);
        } else {
            WTSLogger::warn("SignalAggregator: model section missing, using default linear weights");
        }

        //------------------------------------------------------------
        // 3. 交叉校验: weight 配了但 signal 未启用 -> warn
        //------------------------------------------------------------
        if (!c.use_ofi && c.ofi_weight > 0.0)
            WTSLogger::warn("SignalAggregator: orphan weight for ofi (signal not configured)");
        if (!c.use_trade_flow && c.trade_weight > 0.0)
            WTSLogger::warn("SignalAggregator: orphan weight for trade_flow (signal not configured)");
        if (!c.use_book_imbalance && c.book_imbalance_weight > 0.0)
            WTSLogger::warn("SignalAggregator: orphan weight for book_imbalance (signal not configured)");
        if (!c.use_momentum && c.momentum_weight > 0.0)
            WTSLogger::warn("SignalAggregator: orphan weight for momentum (signal not configured)");
        if (!c.use_lead_lag && c.lead_lag_weight > 0.0)
            WTSLogger::warn("SignalAggregator: orphan weight for lead_lag (signal not configured)");

        //------------------------------------------------------------
        // 4. 解析 volatility (辅助信号, 始终启用, 缺省=默认值)
        //------------------------------------------------------------
        wtp::WTSVariant* vol = v->get("volatility");
        if (vol) {
            c.volatility_window = FutuConfig::readUInt32(vol, "window", 100);
            c.vol_elevated = FutuConfig::readDouble(vol, "elevatedThreshold", 0.0005);
            c.vol_extreme = FutuConfig::readDouble(vol, "extremeThreshold", 0.0017);
            c.vol_stats_log_interval = FutuConfig::readUInt32(vol, "statsLogInterval", 0);
        }

        //------------------------------------------------------------
        // 5. 公共参数
        //------------------------------------------------------------
        c.warmup_ticks = FutuConfig::readUInt32(v, "warmupTicks", 50);

        // C3-02: 节律模数加载期收敛为非零默认，杜绝运行时 % 0 SIGFPE
        if (c.rolling_interval == 0) {
            WTSLogger::warn("SignalAggregator: rollingInterval=0 invalid, fallback 20");
            c.rolling_interval = 20;
        }
        if (c.ic_update_interval == 0) {
            WTSLogger::warn("SignalAggregator: icUpdateInterval=0 invalid, fallback 50");
            c.ic_update_interval = 50;
        }

        return c;
    }
};

class SignalAggregator
{
public:
    SignalAggregator() = default;

    // 支持配置的构造函数，匹配 make_unique(sig_cfg)
    explicit SignalAggregator(const SignalAggregatorConfig& cfg) { setConfig(cfg); }

    ~SignalAggregator() = default;

    void setConfig(const SignalAggregatorConfig& cfg)
    {
        _cfg = cfg;
        if (_cfg.rolling_interval == 0)
            _cfg.rolling_interval = 20;
        if (_cfg.ic_update_interval == 0)
            _cfg.ic_update_interval = 50;
        _warmup_ticks = cfg.warmup_ticks;
        _scale_trackers_initialized = false;
        initializeSignalSources();
        // Initialize adaptive weight framework
        AdaptiveWeightFramework::Config wcfg;
        wcfg.base_ofi = _cfg.ofi_weight;
        wcfg.base_trade = _cfg.trade_weight;
        wcfg.base_book = _cfg.book_imbalance_weight;
        wcfg.base_mom = _cfg.momentum_weight;
        wcfg.base_ll = _cfg.lead_lag_weight;
        wcfg.ic_update_interval = _cfg.ic_update_interval; // B3: 节律可配 (已收敛非零)
        _weight_framework = std::make_unique<AdaptiveWeightFramework>(wcfg);
    }

    void updateWeights(const SignalAggregatorConfig& cfg)
    {
        _cfg.ofi_weight = cfg.ofi_weight;
        _cfg.trade_weight = cfg.trade_weight;
        _cfg.book_imbalance_weight = cfg.book_imbalance_weight;
        _cfg.momentum_weight = cfg.momentum_weight;
        _cfg.lead_lag_weight = cfg.lead_lag_weight;
        _cfg.strong_threshold = cfg.strong_threshold;
        // 穿透到权重框架的 Layer1 base 权重 — 否则热更新对实际 alpha 计算无效
        if (_weight_framework) {
            _weight_framework->updateBaseWeights(
                cfg.ofi_weight, cfg.trade_weight, cfg.book_imbalance_weight, cfg.momentum_weight, cfg.lead_lag_weight);
        }
    }

    const SignalAggregatorConfig& getConfig() const { return _cfg; }

    const SignalContext& update(const MarketDataContext& book)
    {
        _tick_count++;

        _ctx.code = book.getCode();
        _ctx.timestamp = book.getTimestamp();
        _ctx.mid_price = book.getMidPrice();
        _ctx.spread = book.getSpread();
        _ctx.spread_ticks = book.getSpreadTicks();
        _ctx.tick_size = book.getTickSize();

        // 修正方法名：match MarketDataContext.h
        _ctx.bid_price = book.getBidPrice();
        _ctx.ask_price = book.getAskPrice();
        _ctx.bid_vol = book.getBidVol();
        _ctx.ask_vol = book.getAskVol();

        _ctx.imbalance = book.getImbalance();
        _ctx.depth_imbalance = book.getDepthImbalance();
        _ctx.bid_depth = book.getBidDepth();
        _ctx.ask_depth = book.getAskDepth();
        _ctx.liquidity_score = book.estimateLiquidity();

        // Update all sources (预构建定序裸指针列表，消除每拍 unordered_map 遍历开销)
        for (ISignalSource* src : _source_list) {
            if (src)
                src->update(book);
        }

        // Extract results from signal sources
        extractSignalResults();

        // Compute alpha integration
        computeAlpha();

        // Update secondary market state
        computeMarketState();

        return _ctx;
    }

    const SignalContext& getContext() const { return _ctx; }

    //==========================================================================
    // Lead-Lag Cross-Contract Data Feed
    //==========================================================================

    /// Update lead contract price data for the LeadLag signal source.
    /// Called when a lead/anchor contract tick arrives, feeding its mid price
    /// to this aggregator's LeadLagSignalSource so it can compute cross-contract
    /// predictive signals.
    /// @param ts_ms 当日线性毫秒 (调用方若持 tick->actiontime() HHMMSSmmm 须先经 linearMsOfDay 转换)
    void updateLeadContract(const std::string& code, double mid, uint64_t ts_ms)
    {
        // A1: use cached pointer (was per-anchor-tick find+dynamic_cast)
        if (_ll_source) {
            _ll_source->updateLeadContract(code, mid, ts_ms);
        }
    }

    /// 显式接收 HHMMSSmmm actiontime 的 Lead 更新便利入口 (内部转线性 ms)
    void updateLeadContractActionTime(const std::string& code, double mid, uint32_t actiontime)
    {
        if (_ll_source) {
            _ll_source->updateLeadContract(code, mid, futu::linearMsOfDay(actiontime));
        }
    }

    /// Add a lead contract to the LeadLag signal source.
    /// Must be called before ticks arrive (during initialization).
    void addLeadContract(const std::string& code, double correlation = 1.0)
    {
        // A1: use cached pointer (was per-init find+dynamic_cast)
        if (_ll_source) {
            _ll_source->addLeadContract(code, correlation);
        }
    }

    bool is_ready() const { return _tick_count >= _warmup_ticks; }

    void reset()
    {
        _tick_count = 0;
        _ctx.reset();
        for (auto& pair : _sources)
            pair.second->reset();
        _prev_alpha = 0.0;
        if (_weight_framework)
            _weight_framework->reset(); // B4-02: 完整 reset (含 IC pending/history + tick 簿记)，不只 resetTickState
        _dynamic_weights.fill(0.0);
        _weights_valid = false;
        _scale_trackers_initialized = false;
    }

private:
    uint32_t _tick_count = 0;
    uint32_t _warmup_ticks = 50; // default warm-up period

    void initializeSignalSources()
    {
        _sources.clear();
        _signal_slots.clear();
        _source_list.clear();
        _vol_source = nullptr;
        _ll_source = nullptr;
        _ofi_source = nullptr;
        _flow_source = nullptr;
        _imb_source = nullptr;

        // Volatility signal source (always enabled, 辅助信号不参与加权)
        if (_cfg.use_volatility) {
            auto vol = std::make_unique<RealizedVolSignalSource>();
            vol->setWindowSize(_cfg.volatility_window);
            vol->setVolThresholds(_cfg.vol_elevated, _cfg.vol_extreme);
            vol->setStatsLogInterval(_cfg.vol_stats_log_interval);
            _vol_source = vol.get();
            _source_list.push_back(vol.get());
            _sources[SignalType::VOLATILITY] = std::move(vol);
        }

        // OFI signal source
        if (_cfg.use_ofi) {
            OFISignalSource::Config ofi_cfg;
            ofi_cfg.window = _cfg.ofi_window;
            auto src = std::make_unique<OFISignalSource>(ofi_cfg);
            _ofi_source = src.get();
            _source_list.push_back(src.get());
            registerSlot(
                SignalType::OFI,
                WeightedSignalType::OFI,
                src.get(),
                &SignalAggregatorConfig::ofi_weight,
                true,
                [](const SignalContext& ctx, const ISignalSource*, bool& ok) {
                    ok = ctx.ofi.valid;
                    return ok ? ctx.ofi.ofi : 0.0;
                },
                [](SignalContext& ctx, double v) { ctx.alpha.ofi_component = v; });
            _sources[SignalType::OFI] = std::move(src);
        }

        // Trade flow signal source
        if (_cfg.use_trade_flow) {
            TradeFlowSignalSource::Config flow_cfg;
            flow_cfg.window = _cfg.trade_flow_window;
            flow_cfg.large_trade_threshold = _cfg.large_trade_threshold;
            auto src = std::make_unique<TradeFlowSignalSource>(flow_cfg);
            _flow_source = src.get();
            _source_list.push_back(src.get());
            registerSlot(
                SignalType::TRADE_FLOW,
                WeightedSignalType::TRADE_FLOW,
                src.get(),
                &SignalAggregatorConfig::trade_weight,
                true,
                [](const SignalContext& ctx, const ISignalSource*, bool& ok) {
                    ok = ctx.trade_flow.valid;
                    return ok ? ctx.trade_flow.net_flow_normalized : 0.0;
                },
                [](SignalContext& ctx, double v) { ctx.alpha.trade_component = v; });
            _sources[SignalType::TRADE_FLOW] = std::move(src);
        }

        // Book imbalance signal source
        if (_cfg.use_book_imbalance) {
            BookImbalanceSignalSource::Config imb_cfg;
            imb_cfg.dominant_threshold = _cfg.book_imbalance_threshold;
            auto src = std::make_unique<BookImbalanceSignalSource>(imb_cfg);
            _imb_source = src.get();
            _source_list.push_back(src.get());
            registerSlot(
                SignalType::BOOK_IMBALANCE,
                WeightedSignalType::BOOK_IMBALANCE,
                src.get(),
                &SignalAggregatorConfig::book_imbalance_weight,
                true,
                [](const SignalContext& ctx, const ISignalSource*, bool& ok) {
                    ok = ctx.book_imbalance.valid;
                    return ok ? ctx.book_imbalance.simple_imbalance : 0.0;
                },
                [](SignalContext& ctx, double v) { ctx.alpha.book_imbalance_component = v; });
            _sources[SignalType::BOOK_IMBALANCE] = std::move(src);
        }

        // Momentum signal source
        if (_cfg.use_momentum) {
            MomentumSignalSource::Config mom_cfg;
            mom_cfg.window = _cfg.momentum_window;
            mom_cfg.ema_alpha = _cfg.momentum_ema_alpha;
            auto src = std::make_unique<MomentumSignalSource>(mom_cfg);
            _source_list.push_back(src.get());
            registerSlot(
                SignalType::MOMENTUM,
                WeightedSignalType::MOMENTUM,
                src.get(),
                &SignalAggregatorConfig::momentum_weight,
                true,
                [](const SignalContext&, const ISignalSource* s, bool& ok) {
                    ok = s->result().valid;
                    return ok ? s->getAlphaValue() : 0.0;
                },
                [](SignalContext& ctx, double v) { ctx.alpha.momentum_component = v; });
            _sources[SignalType::MOMENTUM] = std::move(src);
        }

        if (_cfg.use_lead_lag) {
            LeadLagSignalSource::Config ll_cfg;
            ll_cfg.window = _cfg.lead_lag_window;
            ll_cfg.max_age_ms = _cfg.lead_lag_max_age_ms; // 时效老化 (0 运行时回落 3000ms)
            auto src = std::make_unique<LeadLagSignalSource>(ll_cfg);
            _source_list.push_back(src.get());
            // LL 不做幅度归一化 — LL 信号特性与其他信号不同:
            // 大部分 tick 是重复值(anchor tick 频率低), p95 归一化会爆炸.
            // LL 的 IC 虽然最高(0.09)但绝对值仍小, 放大幅度=放大噪声.
            registerSlot(
                SignalType::LEAD_LAG,
                WeightedSignalType::LEAD_LAG,
                src.get(),
                &SignalAggregatorConfig::lead_lag_weight,
                false,
                [](const SignalContext&, const ISignalSource* s, bool& ok) {
                    ok = s->result().valid;
                    return ok ? s->getAlphaValue() : 0.0;
                },
                [](SignalContext& ctx, double v) { ctx.alpha.lead_lag_component = v; });
            _sources[SignalType::LEAD_LAG] = std::move(src);
        }

        // A1: Cache LeadLag pointer to eliminate per-anchor-tick dynamic_cast
        for (ISignalSource* src : _source_list) {
            if (src && src->type() == SignalType::LEAD_LAG) {
                _ll_source = dynamic_cast<LeadLagSignalSource*>(src);
                break;
            }
        }

        // V8-A5: 信号装配掩码 (供权重归一化排除未启用信号)
        _wtype_enabled.fill(false);
        for (const auto& slot : _signal_slots)
            _wtype_enabled[static_cast<size_t>(slot.wtype)] = true;
    }

    /// 注册一个加权信号槽位 — 新增信号源只需在 initializeSignalSources 中
    /// 加一段注册, computeAlpha/IC 记录/归一化/权重全部自动生效
    void registerSlot(SignalType type,
                      WeightedSignalType wtype,
                      ISignalSource* source,
                      double SignalAggregatorConfig::*weight_member,
                      bool normalize,
                      std::function<double(const SignalContext&, const ISignalSource*, bool&)> extract,
                      std::function<void(SignalContext&, double)> set_component)
    {
        SignalSlot slot;
        slot.type = type;
        slot.wtype = wtype;
        slot.source = source;
        slot.weight_member = weight_member;
        slot.normalize = normalize;
        slot.extract = std::move(extract);
        slot.set_component = std::move(set_component);
        _signal_slots.push_back(std::move(slot));
    }

    void computeMarketState()
    {
        // 修正字段名：volatility -> realized_vol
        _ctx.market_state.vol_estimate = _ctx.volatility.realized_vol;
        _ctx.market_state.should_widen = (_ctx.volatility.realized_vol > _cfg.vol_elevated);
        // should_pause每tick重算，不复位锁存
        // 原代码只在vol_tier==EXTREME时设true，无else分支复位false
        // 导致should_pause一旦被设就永久锁死，报价永远被阻止
        _ctx.market_state.should_pause = (_ctx.volatility.vol_tier == VolTier::EXTREME);
    }

    /// Extract signal results from signal sources
    void extractSignalResults()
    {
        // Volatility
        if (_vol_source) {
            _ctx.volatility = _vol_source->getVolatility();
        }

        // OFI (缓存裸指针，消除每拍 map find)
        if (_ofi_source) {
            const auto& result = _ofi_source->result();
            if (result.valid && result.type == SignalType::OFI) {
                _ctx.ofi = static_cast<const OFISignalResult&>(result);
            }
        }

        // TradeFlow
        if (_flow_source) {
            const auto& result = _flow_source->result();
            if (result.valid && result.type == SignalType::TRADE_FLOW) {
                _ctx.trade_flow = static_cast<const TradeFlowSignalResult&>(result);
            }
        }

        // BookImbalance
        if (_imb_source) {
            const auto& result = _imb_source->result();
            if (result.valid && result.type == SignalType::BOOK_IMBALANCE) {
                _ctx.book_imbalance = static_cast<const BookImbalanceSignalResult&>(result);
            }
        }
    }

    /// Compute alpha by integrating multiple signals
    /// alpha = Σ(weight_i × signal_i) / Σ(weights)
    /// confidence = signal_consistency * signal_strength * warmup_factor
    void computeAlpha()
    {
        // Reset alpha
        _ctx.alpha = AlphaSignalResult();

        double alpha_sum = 0.0;
        double weight_sum = 0.0;

        // 收集有效信号用于计算一致性 (使用成员变量避免热路径内存分配)
        _valid_signals.clear();
        _valid_weights.clear();

        //==================================================================
        // Adaptive Weight Framework (三层权重)
        // 在固定权重逻辑前计算动态权重, 替代后续的 _cfg.xxx_weight
        //==================================================================
        // 提取各信号当前值 (槽位驱动, 替代 5 段硬编码提取)
        double slot_vals[5] = {0.0, 0.0, 0.0, 0.0, 0.0}; // 按 WeightedSignalType 索引
        bool slot_ok[5] = {false, false, false, false, false};
        for (auto& slot : _signal_slots) {
            bool ok = false;
            double v = slot.extract(_ctx, slot.source, ok);
            size_t idx = static_cast<size_t>(slot.wtype);
            if (idx >= 5)
                continue;
            slot_vals[idx] = v;
            slot_ok[idx] = ok;
        }

        // IC 簿记 + regime 检测 + 动态权重 (V8-S1/S2: 收拢进权重框架,
        // 消除 Layer2 输入与权重框架的层次耦合; 逐语句搬迁同序同值)
        if (_weight_framework) {
            // EC 跨期品种 → LeadLag regime factor 升权 (用缓存指针，消除每拍 map find)
            bool is_cross_term = (_ll_source != nullptr);
            _weights_valid = _weight_framework->processTick(slot_vals,
                                                            _wtype_enabled.data(),
                                                            _ctx.mid_price,
                                                            _ctx.volatility.vol_percentile,
                                                            (_ctx.bid_depth + _ctx.ask_depth) / 2.0,
                                                            is_cross_term,
                                                            _dynamic_weights);
        }

        //==================================================================
        // 加权求和 (槽位驱动, 替代 5 段硬编码分量)
        // 每个槽位: 提取 → 幅度归一化(LL 除外) → 动态权重 → 累加
        //==================================================================
        for (auto& slot : _signal_slots) {
            size_t idx = static_cast<size_t>(slot.wtype);
            if (!slot_ok[idx])
                continue;
            double raw = slot_vals[idx];
            double norm = slot.normalize ? normalizeSignal(slot.wtype, raw) : raw;
            slot.set_component(_ctx, norm);
            double w = getDynamicWeight(slot.wtype, _cfg.*(slot.weight_member));
            alpha_sum += w * norm;
            weight_sum += w;
            _valid_signals.push_back(norm);
            _valid_weights.push_back(w);
        }

        // Fallback Mechanism: If no primary signals are valid, try falling back to just book imbalance
        // 修复：使用 EWMA 衰减而非直接跳转，避免 alpha 值瞬间跳变导致报价震荡
        if (weight_sum <= 0.0 && _ctx.book_imbalance.valid) {
            double prev_alpha = _prev_alpha; // 上一次的 alpha 值
            double target = _ctx.book_imbalance.simple_imbalance;
            double ewma_decay = 0.3; // 衰减因子，越小越平滑

            alpha_sum = prev_alpha * (1.0 - ewma_decay) + target * ewma_decay;
            weight_sum = 1.0;
            _valid_signals.push_back(alpha_sum);
            _valid_weights.push_back(1.0);
        }

        // Normalize and set valid flag
        _ctx.alpha.valid = is_ready() && (weight_sum > 0);
        if (_ctx.alpha.valid) {
            _ctx.alpha.alpha = alpha_sum / weight_sum;

            //======================================================================
            // 计算置信度 (Confidence)
            //======================================================================
            double confidence = 0.0;

            if (_valid_signals.size() > 0) {
                // 1. 信号一致性：计算各信号与加权平均方向的一致程度
                double consistency = 1.0;
                if (_valid_signals.size() > 1) {
                    // V10-P2-5: |v|<eps 的中性信号不计入一致性分母 (旧 >=0 计正,
                    // 零成交通道满 confidence 时系统性抬高 consistency)
                    constexpr double kNeutralEps = 1e-9;
                    int consistent_count = 0;
                    size_t dir_count = 0;
                    double avg_direction = (_ctx.alpha.alpha >= 0) ? 1.0 : -1.0;
                    for (size_t i = 0; i < _valid_signals.size(); ++i) {
                        if (std::abs(_valid_signals[i]) < kNeutralEps)
                            continue;
                        ++dir_count;
                        double sig_direction = (_valid_signals[i] > 0) ? 1.0 : -1.0;
                        if (sig_direction == avg_direction) {
                            consistent_count++;
                        }
                    }
                    if (dir_count > 0)
                        consistency = static_cast<double>(consistent_count) / dir_count;
                }

                // 2. 信号强度：加权平均绝对值
                double strength = 0.0;
                double total_weight = 0.0;
                for (size_t i = 0; i < _valid_signals.size(); ++i) {
                    strength += _valid_weights[i] * std::abs(_valid_signals[i]);
                    total_weight += _valid_weights[i];
                }
                strength = (total_weight > 0) ? strength / total_weight : 0.0;

                // 3. 预热完成度：线性增长 (warmup_ticks=0 时视为已完成预热，避免 0/0 NaN)
                double warmup_factor =
                    (_warmup_ticks > 0)
                        ? std::min(1.0, static_cast<double>(_tick_count) / static_cast<double>(_warmup_ticks))
                        : 1.0;

                // 综合置信度
                confidence = consistency * strength * warmup_factor;
            }

            _ctx.alpha.confidence = confidence;
        }

        // Determine strong signal
        _ctx.alpha.is_strong_signal = std::abs(_ctx.alpha.alpha) > _cfg.strong_threshold;

        // IC 验证: 输出各信号源归一化后的值 + 最终 alpha (debug 级)
        // 注意: ofi/trade/book/mom/ll 打的是归一化后的 _ctx.alpha.*_component
        // 这些值才是真正参与 alpha_sum 的值
        // V8 §5#2: %50 降采样对齐 toxicity 日志 (logcfg 开 debug 时每 tick
        // 每合约一次 fmt+落盘, 热路径浪费)
        if (++_decomp_log_count % 50 == 0) {
            // F-core P0-B(2026-09-18): 热日志闸门 (与既有 1/50 降采样叠加)
            if (futu::HotLogGate::hit()) {
                WTSLogger::debug("[SIGNAL_DECOMP] {} mid={:.2f} | "
                             "ofi={:.4f} trade={:.4f} book={:.4f} mom={:.4f} ll={:.4f} | "
                             "alpha={:.4f} conf={:.4f} valid={}",
                             _ctx.code,
                             _ctx.mid_price,
                             _ctx.alpha.ofi_component,
                             _ctx.alpha.trade_component,
                             _ctx.alpha.book_imbalance_component,
                             _ctx.alpha.momentum_component,
                             _ctx.alpha.lead_lag_component,
                             _ctx.alpha.alpha,
                             _ctx.alpha.confidence,
                             _ctx.alpha.valid ? 1 : 0);
            }
        }

        // 保存当前 alpha 用于下次 EWMA 衰减
        if (_ctx.alpha.valid) {
            _prev_alpha = _ctx.alpha.alpha;
        }
    }

    SignalAggregatorConfig _cfg;
    SignalContext _ctx;
    std::unordered_map<SignalType, std::unique_ptr<ISignalSource>> _sources;
    std::vector<ISignalSource*> _source_list; ///< 固定注册顺序的裸指针缓存，消除每拍 unordered_map 遍历
    VolatilitySignalSource* _vol_source = nullptr;
    LeadLagSignalSource* _ll_source = nullptr; ///< A1: cached to eliminate per-tick dynamic_cast
    ISignalSource* _ofi_source = nullptr;
    ISignalSource* _flow_source = nullptr;
    ISignalSource* _imb_source = nullptr;

    //==========================================================================
    // 加权信号槽位 (表驱动, 替代 computeAlpha 中的 5 段硬编码分量)
    // 顺序固定: OFI / TradeFlow / BookImbalance / Momentum / LeadLag
    //==========================================================================
    struct SignalSlot
    {
        SignalType type;
        WeightedSignalType wtype;
        ISignalSource* source;                         // 缓存指针, 消除每 tick map find
        double SignalAggregatorConfig::*weight_member; // 静态回退权重(指向 _cfg 成员)
        bool normalize;                                // 是否做 p95 幅度归一化
        std::function<double(const SignalContext&, const ISignalSource*, bool&)> extract;
        std::function<void(SignalContext&, double)> set_component;
    };
    std::vector<SignalSlot> _signal_slots;

    // V8-A5: 按 WeightedSignalType 索引的装配掩码 (initializeSignalSources 末尾构建)
    std::array<bool, 5> _wtype_enabled{};

    // Pre-allocated vectors for zero-allocation hotpath
    std::vector<double> _valid_signals;
    std::vector<double> _valid_weights;

    // 上一次的 alpha 值，用于 EWMA 衰减（Alpha 跳跃修复）
    double _prev_alpha = 0.0;

    // V8 §5#2: SIGNAL_DECOMP 日志降采样计数器
    uint32_t _decomp_log_count = 0;

    //==========================================================================
    // Adaptive Weight Framework members
    //==========================================================================
    std::unique_ptr<AdaptiveWeightFramework> _weight_framework;
    // perf#2/#6: array 替代 unordered_map, 消除每 tick 堆分配 + getDynamicWeight 的 hash find
    std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)> _dynamic_weights{};
    bool _weights_valid = false;
    // V8-S1/S2: IC/regime 簿记 (_tick_counter/_mid_history_for_ic/_mid_ma_*)
    // 已迁入 AdaptiveWeightFramework (processTick/resetTickState)

    // Signal amplitude normalization (rolling p95 scale)
    // 确保 Mom/LL 等小幅信号不被 OFI/Trade 饱和信号淹没
    static constexpr size_t kWeightedTypeCount = static_cast<size_t>(WeightedSignalType::COUNT);
    std::array<RollingScaleTracker, kWeightedTypeCount> _scale_trackers;
    bool _scale_trackers_initialized = false;

    void initScaleTrackers()
    {
        if (_scale_trackers_initialized)
            return;
        const uint32_t rolling_interval = _cfg.rolling_interval > 0 ? _cfg.rolling_interval : 20;
        for (size_t i = 0; i < kWeightedTypeCount; ++i) {
            // B3: 窗口/间隔可配 (原 500/20 常量); 显式赋值保证 reset 后真重置
            _scale_trackers[i] = RollingScaleTracker(_cfg.rolling_window, rolling_interval, 0.95, 0.01);
        }
        _scale_trackers_initialized = true;
    }

    double normalizeSignal(WeightedSignalType type, double raw_value)
    {
        initScaleTrackers();
        const size_t idx = static_cast<size_t>(type);
        if (idx >= kWeightedTypeCount)
            return raw_value;
        _scale_trackers[idx].record(raw_value);
        return _scale_trackers[idx].normalize(raw_value);
    }

    /// Get dynamic weight (falls back to fixed weight if framework not active)
    double getDynamicWeight(WeightedSignalType type, double fallback) const
    {
        if (!_weight_framework || !_weights_valid)
            return fallback;
        return _dynamic_weights[static_cast<size_t>(type)];
    }
};

} // namespace futu
