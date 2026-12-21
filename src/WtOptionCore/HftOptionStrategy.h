/*!
 * \file HftOptionStrategy.h
 * \brief Option MM Strategy - HFT framework
 *
 * Connects: OptionGrid -> CompositeOptionPricer -> ControllableTradingGrid -> IHftStraCtx
 * Full chain: on_tick -> grid.onTick(discovery) -> computeValues -> CTG.refresh -> quote/buy/sell
 */
#pragma once

#include "HftStrategyDefs.h"
#include "config/HotParamStore.h"   // batch 3: hot_params.json v2 encode/decode
#include "config/ParamRegistry.h"      // §3.1: hot-param registry component
#include "risk/PnlCheckpoint.h"         // §2.3: PnL state checkpoint
#include "quote/MmMetrics.h"              // §1.5: MM replay/live metrics (markout/fill quality)
#include "trading/ChannelRecoveryController.h"   // §3.1 step 2: channel/session recovery
#include "trading/HedgeController.h"              // §3.1 step 3: delta-hedge orchestration
#include "core/SignalHost.h"                   // §3.1 step 4: signal/predictor host
#include "quote/QuotePipelineHost.h"            // §3.1 step 5: quote-pipeline orchestration
#include "IHftStraCtx.h"
#include "WTSVariant.hpp"
#include "WTSSessionInfo.hpp"
#include "vol/GarchLiteEstimator.h"
#include "core/OptionAsyncEventProcessor.h"
#include "core/OptionTimeService.h"
#include "config/OptionConfigLoader.h"
#include "config/ConfigValidator.h"   // T1.1: ValidationResult member for UI/startup
#include "quote/LatencyHistogram.h"
#include "pricing/AsyncVolFitter.h"
#include "trading/OrderGateway.h"
#include "trading/PositionBook.h"
#include "quote/OptionQuoteManager.h"
#include "Scanners/IScanModule.h"
#include "Signals/DirectionPredictor.h"
#include "core/OptionScanCoordinator.h"
#include "trading/OptionHedgeCoordinator.h"
#include "data/OptionExpiryLifecycle.h"
#include "core/OptionCommandHandlers.h"
#include "pricing/OptionPricerMode.h"
#include "quote/AttributePublisher.h"
#include "pricing/ExpirationSimulator.h"
#include "data/OptionValueWriter.h"
#include "trading/ComboOrders.h"
#include "risk/RiskFilterChain.h"
#include "risk/PositionOffsetMgr.h"
#include "risk/PositionGuard.h"
#include "risk/FillPriceChecker.h"
#include "risk/RiskLimitsEx.h"
#include "risk/AnalysisRecorder.h"
#include "quote/QuoteStatistics.h"
#include "Signals/TradingIntensity.h"
#include "pricing/GammaScalpOptionPricer.h"
#include "trading/IssuedOrderRegistry.h"
#include "trading/OrderJournal.h"
#include "trading/TradingState.h"
#include "core/CommandBus.h"
#include "trading/DeltaHedgeExecutor.h"
#include "pricing/PredictionEvaluator.h"
#include "config/ConfigValidator.h"
#include "ui/UiBridge.h"
#include "risk/RiskSourceRegistry.h"     // §1.3: IRiskSource 注册链(告警-only)
#include "ui/UiSnapshotView.h"
#include "pricing/AsyncStress.h"

#include <string>
#include <memory>
#include <atomic>
#include <set>
#include <unordered_set>
#include <mutex>
#include <unordered_map>
#include <map>
#include <vector>
#include <utility>
#include <chrono>

namespace wt_option {
class ComponentCatalog;
class OptionGrid;
class OptionTradingGrid;
class CompositeOptionPricer;
class ControllableTradingGrid;
class OptionRisk;
class OptionQuoteManager;
struct OptionTraderContext;
using OptionGridPtr = std::shared_ptr<OptionGrid>;
using OptionTradingGridPtr = std::shared_ptr<OptionTradingGrid>;
using CompositeOptionPricerPtr = std::shared_ptr<CompositeOptionPricer>;
using GammaScalpOptionPricerPtr = std::shared_ptr<GammaScalpOptionPricer>;
using ControllableTradingGridPtr = std::shared_ptr<ControllableTradingGrid>;
using OptionRiskPtr = std::shared_ptr<OptionRisk>;
class OptionPricer2;
class IScanModule;
}

class HftOptionStrategy : public HftStrategy
{
public:
    HftOptionStrategy(const char* name);
    virtual ~HftOptionStrategy();
    void shutdown();  // explicit teardown: stop async + remove listeners

    virtual const char* getName() override { return "OptionMM"; }
    virtual const char* getFactName() override { return "OptionStraFact"; }

    virtual bool init(WTSVariant* cfg) override;
    virtual void on_init(IHftStraCtx* ctx) override;
    virtual void on_tick(IHftStraCtx* ctx, const char* code, WTSTickData* newTick) override;
    virtual void on_trade(IHftStraCtx* ctx, uint32_t localid, const char* stdCode,
                          bool isBuy, double vol, double price, const char* userTag) override;
    virtual void on_order(IHftStraCtx* ctx, uint32_t localid, const char* stdCode,
                          bool isBuy, double totalQty, double leftQty,
                          double price, bool isCanceled, const char* userTag) override;
    virtual void on_position(IHftStraCtx* ctx, const char* stdCode, bool isLong,
                             double prevol, double preavail, double newvol, double newavail) override;
    virtual void on_channel_ready(IHftStraCtx* ctx) override;
    virtual void on_channel_lost(IHftStraCtx* ctx) override;
    virtual void on_entrust(uint32_t localid, bool bSuccess, const char* message, const char* userTag) override;
    /// 阶段3（2026-12-20）：撤单被拒（适配器已按自身订单缓存判定类别）。
    virtual void on_cancel_reject(uint32_t localid, WTSCancelRejectType type, const char* userTag) override;
    /// P3：询价通知（柜台回报线程仅拷贝入队，worker 线程独占消费）
    virtual void on_rfq(const WTSRfqInfo* rfq) override;
    virtual void on_params_updated() override;
    virtual void on_session_begin(IHftStraCtx* ctx, uint32_t uTDate) override;
    virtual void on_session_end(IHftStraCtx* ctx, uint32_t uTDate) override;

    /// C6: raw exchange option-code filter — accepts BOTH 4-digit-month codes
    /// (CFFEX/SHFE/INE/GFEX, e.g. IO2301-P-4000) and CZCE's 3-digit-month
    /// convention (e.g. TA308P4000).  Static + self-contained so unit tests
    /// can pin both conventions (previously a \\d{4} regex silently dropped
    /// EVERY CZCE option).
    static bool isRawOptionCode(const std::string& rawCode);

    /// Level-triggered quotable-zone query (pure — unit tested).  A section
    /// is quotable while curSec (mapped into the section timeline) is past
    /// its open+resumeLag and before its close-stopLead.  Preconditions:
    /// sections sorted by start, end > start (cross-midnight already
    /// normalized by adding 86400), gaps between sections larger than
    /// stopLead + resumeLag (true for exchange session files).
    static bool isInQuotableZone(uint32_t curSec,
        const std::vector<std::pair<uint32_t, uint32_t>>& secSecs,
        int32_t stopLeadSec, int32_t resumeLagSec);

    /// P1-4 (2026-12-20): pure timing rule of the all-expiries-silent
    /// watchdog.  `since` is the first instant the whole chain was silent
    /// (0 = not silent / reset), `lastAlert` the last alert time (0 = none).
    /// Returns true when an alert must fire: silent for >= silentSecs and not
    /// within repeatSecs of the previous alert.  Both state slots are updated.
    static bool silentAlertDue(double now, double& since, double& lastAlert,
                               double silentSecs = 30.0, double repeatSecs = 300.0) {
        if (since <= 0.0) { since = now; return false; }
        if (now - since < silentSecs) return false;
        if (lastAlert > 0.0 && now - lastAlert < repeatSecs) return false;
        lastAlert = now;
        return true;
    }
    /// P1-4: an empty chain is not "silent" (nothing to quote yet).
    static bool isChainSilent(size_t total, size_t live) { return total > 0 && live == 0; }

    /// P1-6 (2026-12-20): physical-request count for a sweep id list.  A
    /// native quote pair contributes ONE request for both legs; an id whose
    /// pair attribution is unknown (missing registry record — restart, late
    /// registration, foreign id) cannot be paired and is counted individually
    /// (an UPPER BOUND), reported through fallbackCount so the estimate stays
    /// observable.  Pure — unit tested.
    static uint32_t countSweepRequests(const std::vector<uint32_t>& ids,
                                       const std::function<uint64_t(uint32_t)>& pairKeyOf,
                                       uint32_t* fallbackCount);

    // Expiry configs (public: unit-tested derive helper + per-expiry UI reads)
    struct ExpiryConfig {
        bool enable = true;
        // P1 batch-5.2: per-expiry greek targets for the risk-shift
        // normalization + UI current-vs-target display (0 = no target).
        double targ_delta = 0;
        double targ_vega = 0;
        // P1 follow-up: per-expiry GVV blend (<0 = fall back to the global
        // pricer.blackCalc.volCurve.volcurve_weight).
        double volcurve_weight = -1.0;
        std::string underlyingCode;  // per-expiry pricing underlying (empty=use global)
        std::string hedgeCode;       // tradeable hedge (empty=same as underlyingCode)
        std::vector<std::string> secondaryHedgeCodes;
        double delta_min = 0.05, delta_max = 0.95;
        double sprd_fwd = 0.01, sprd_atmvol = 0.1, sprd_corr = 0.0;
        int32_t max_pos_fut = 1, max_pos_stk = 50, max_pos_opt = 50, max_qsize = 1;
        bool enable_auto_close = false;
        double close_pos_thresh = 0;
        bool include_future = true;          // include future mid in synthetic forward (quantbox design)
        int min_strikes_for_synthetic = 1;  // min valid contributors for forward (1=any single source)
        /// 2026-11-27: market-making obligation floor — per-side minimum
        /// quote size (expiries[].min_quote_qty; default 1).  LAST member:
        /// the aggregate initializer in HftOptionStrategy.cpp follows the
        /// declaration order.
        int32_t min_quote_qty = 1;
        /// 2026-11-29 batch 2 (hot-params-alignment-plan §B2): futures-leg
        /// bid/ask spread in yuan feeding core_spread's delta term + the
        /// future-markup quote.  Replaces the enableExpiry/lazy-init 100.0
        /// hardcode; quantbox per-expiry sprd_fut parity.  LAST member.
        double sprd_fut = 100.0;
    };
    // 12-07: seed default (disabled) expiry configs for auto-discovered
    // option months missing from expiries[] — own-month futures instead of
    // the global-underlying fallback (see on_init call site).
    static void deriveUnconfiguredExpiryConfigs(
        std::map<uint32_t, ExpiryConfig>& configs,
        const std::vector<std::string>& optionCodes,
        const std::string& exchange, const std::string& futuresProduct);

    // 12-07 design rule (per-user): every expiry MUST have an explicit
    // pricing underlying; hedgeCode defaults to underlyingCode.  Returns the
    // expiries missing underlyingCode (caller: fail-fast init abort).  Pure —
    // unit tested.
    static std::vector<uint32_t> normalizeExpiryConfigs(
        std::map<uint32_t, ExpiryConfig>& configs);

private:
    // Async event processor
    wt_option::OptionAsyncEventProcessorPtr _async;

    // Continuous per-strategy event clock; prevents midnight wrap from
    // breaking duration-based timers on night sessions.
    wt_option::OptionTimeService _timeService;

    // Single authoritative position source. Net-only consumers use net()/view();
    // no second legacy projection is maintained.
    wt_option::PositionBook _positionBook;

    // Core components
    wt_option::OptionGridPtr _grid;
    wt_option::OptionTradingGridPtr _otg;       // middle layer
    wt_option::PricerBundle _pricerBundle;        // Step 2: single pricer handle set
    wt_option::OptionPricer2Ptr _blackPricer;     // shared theoretical pricer (fit/analysis)
    wt_option::OptionPricer2Config _optionPricer2Cfg;   // value config for forward gate
    std::function<void(uint32_t)> _pricerOrderTerminalFn;
    wt_option::AsyncVolFitter _asyncVolFitter;
    /// P1-a: "async" (default, AsyncVolFitter) | "sync" (PeriodicCurveFitter)
    std::string _volFitMode{"async"};
    double _lastVolFitSubmitTime = -1e9;   // P1-a: fitter.period throttle
    double _lastOqmDumpT = -1e9;           // 2026-11-27: periodic OQM counter dump
    std::shared_ptr<wt_option::ComponentCatalog>   _componentCatalog;
    wt_option::ControllableTradingGridPtr _ctg;
    wt_option::OptionRiskPtr _risk;              // risk instance
    std::shared_ptr<wt_option::OptionTraderContext> _traderCtx;
    wt_option::OrderGatewayPtr _orderGateway;    // narrow production order出口

    // Config
    wt_option::OptionConfigLoader::Result _configLoad;
    std::string _underlyingCode;
    std::string _optionProduct;       // option product for contract discovery (e.g. "ag_o", "IO", "SRP")
    std::string _futuresProduct;      // futures product (e.g. "ag", "IF", "SR")
    std::string _exchange;
    std::string _underlyingType;      // "future" | "index"
    std::vector<std::string> _optionPids;  // option product IDs to discover (e.g. ["SRP","SRC"] for CZCE)
    double _riskFreeRate = 0.03;
    int32_t _maxTPS = 50;
    // alpha + pricing params from config
    double _wgt_vegaflow = 0, _wgt_frontfut_skew = 0, _wgt_deltaflow = 0;
    double _wgt_atmsig = 0, _wgt_rollema = 0;
    // Alpha architecture: one-time log latch — fallback wgt_* hot-apply is
    // skipped when alpha.mode != legacy (applyHotParams).
    bool _alphaFallbackSkipLogged = false;
    // P3: strategy-owned underlying-direction predictor (anti-feedback input:
    // underlying prices only).  Pushes a bounded, horizon-expiring bps
    // forecast into the grid slot consumed by AtmSigSignal.  Null = disabled.
    // §3.1 step 4: signal/predictor host — owns the direction predictor and
    // the forecast-publish throttle; signal loading is config-driven into the
    // pricer.  See SignalHost.h.
    wt_option::SignalHost _signalHost;
    // Audit 11-22 (round 3): global GVV blend weight (0=secondary curve,
    // 1=fitted main curve). UI-hot-adjustable via SETPARAM "volcurve_weight";
    // per-expiry overrides in expiries[].volcurve_weight still win.
    double _volcurveWeight = 0.0;
    double _sticky_base = 0.5, _improve_retreat = 3.0;
    // Audit 11-23: trade-shock ticks (our-fill back-away distance).  Hot via
    // SETPARAM trade_shock_ticks; pricer-side default is 1.
    double _tradeShockTicks = 1.0;

    // v3 risk-shift hot params (SETPARAM; consumed via applyHotParams →
    // CompositeOptionPricer hot setters). Config defaults live in the
    // pricer config block; these mirror the effective values.
    double _riskShiftDistortDelta = 0.0;
    double _riskShiftMaxDelta = 0.0;
    double _riskShiftDistortVega = 0.0;
    double _riskShiftMaxVega = 0.0;
    double _riskShrinkStart = 1.0;
    double _riskShiftDistortVegaVol = 0.0;
    double _riskShiftMaxVegaVol = 0.0;
    // v3 delta-hedge bail-out tiers (analysis/quote-shift-design-proposal-v3.md §4)
    double _hedgeBailPgn = 0.8;          // |pgn_d| at which futures bail-out arms
    double _hedgeBailThreshold = 0.0;    // bail threshold (0 = use threshold_delta)
    // v4: static severity-ratio panic REMOVED (analysis/panic-design-benchmark-plan.md —
    // the original never panics on position risk; it is managed by quote shift
    // + directional suppression + the futures bail-out tier). Replaced by the
    // reducing-channel failure gate (see _panicFail* members).

    // v3-GARCH-lite: second ATM-vol anchor (borrow plan §1). weight=0 = off.
    double _garchWeight = 0.0;
    wt_option::GarchLiteEstimator _garchEstimator;

    // Pricer strategy type
    std::string _pricerType = "composite_mm";

    // Config pointer saved for setupPricer
    wtp::WTSVariant* cfgPtr_ = nullptr;

    // OQM configs (per instrument type)
    wt_option::OptionQuoteManager::Config _optionOqmCfg;
    wt_option::OptionQuoteManager::Config _futureOqmCfg;

    // P3: RFQ 逐笔账本与策略级共享限流预算（仅 AEP worker 线程读写）
    wt_option::OptionRfqLedger _rfqLedger;
    std::deque<double> _rfqResponseTimes;
    uint32_t _rfqInflightSwitches = 0;

    // RiskFilterChain configs (per instrument type)
    struct RiskFilterConfig {
        bool enabled = false;
        uint32_t max_order_size = 100;
        bool max_order_size_reject = false;
        double min_sell_price = 1e-6;
        uint32_t max_position = 0;  // 0 = use per-expiry max_pos_opt/max_pos_fut
        int max_position_mode = 0;  // 0=reject, 1=allow, 2=modify
        int32_t max_cancel_soft = 100;
        int32_t max_cancel_hard = 200;
        int32_t max_new_orders_hard_flat = 100;
        int32_t max_new_orders_reject = 200;
        // P1 batch-4.4: cap daily OPENED lots per expiry (0 = off).
        // Option chain only — hedge futures must never be blocked.
        uint32_t max_open_per_expiry_day = 0;
    };
    RiskFilterConfig _optionFilterCfg;
    RiskFilterConfig _futureFilterCfg;
    wt_option::RiskFilterChainPtr _optionFilterChain;
    wt_option::RiskFilterChainPtr _futureFilterChain;
    // P1 batch-6.0: analysis sidecars (vol cone + attribution data source).
    wt_option::AnalysisRecorder _analysisRecorder;
    // P1 follow-up: hedge localids rejected at the entrust stage.  SimNow
    // reports an insert-reject on BOTH on_entrust(false) and a terminal
    // on_order(canceled); the on_order terminal used to clear the hedge
    // backoff streak (onTerminal(rejected=false)) right after on_entrust
    // incremented it, neutralising the backoff entirely.  The set bridges
    // the two reports.
    std::set<uint32_t> _hedgeRejectedIds;
    wt_option::QstreamRecorder _qstreamRecorder;   // P1 batch-6.5 (default off)
    bool _analysisEnable = true;

    // P1 batch-5.5: alert throttle (strategy clock seconds).
    double _lastUiAlertSec = 0;
    uint64_t _uiAlertsSuppressed = 0;

    // P1 batch-4.4: per-expiry daily OPENED lots (fills that increased the
    // book's absolute position); feeds MaxOpenOffsetFilter.  Reset at
    // session begin — the exchange counts per trading day.
    std::map<uint32_t, int64_t> _dailyOpenByExp;

    // Expiry configs
    std::map<uint32_t, ExpiryConfig> _expiryConfigs;
    std::set<std::string> _hedgeCodes;  // distinct hedge codes (excluding underlying)
    std::set<std::string> _pnlPendingInit;  // codes awaiting PnL init (position known, waiting for preClose)
    std::set<std::string> _pnlInited;       // P1 (2026-11-18): codes whose tracker has its cost basis —
                                            // never re-init. Without this, every broker snapshot (now
                                            // periodic via TraderCTP pos-refresh) re-ran initPosition,
                                            // resetting lastfillpx to preClose and making floating PnL
                                            // jump every cycle straight into checkRiskLimitsEx's
                                            // pnlToday (spurious risk_signal panics, 2026-11-18).
    // P1-5: last seen preClose per code (worker thread).  Lets session-begin
    // seed carried positions immediately instead of leaving the trackers
    // flat until the first tick of the day (fills in that window realized 0).
    std::map<std::string, double> _preCloseCache;
    // 12-02 UI audit: latest broker-snapshot net position per code. Unlike
    // the position book (cleared on every channel_ready), this survives the
    // reconnect clearAll→snapshot window, so the first-tick tracker init
    // seeds the CARRIED position instead of a transient 0 (which the P1
    // guard then locked in for the whole session — 25/26 position legs
    // showed pnl 0.00 on 12-02).
    std::map<std::string, int32_t> _snapshotPos;

    // State
    IHftStraCtx* _ctx = nullptr;
    std::atomic<bool> _initialized{false};
    // B2-2.4: channel readiness lives solely in _tstate.channelReady (worker
    // single-writer via the async channel callback); the former engine-thread
    // atomic mirror was a double-write hazard.

    // Position tracking lives solely in _positionBook (declared above).
    // B1/B2 (2026-11-25): per-option-code expiry table from
    // common/contracts.json — drives expired-subscription filtering and
    // expired hot-param key pruning (e.g. 202612 after its 11-24 expiry).
    std::unordered_map<std::string, uint32_t> _optExpireDates;
    void loadOptionExpireDates();
    bool isExpiredExpiryMonth(const std::string& ym) const;
    // Tick counter (for diagnostics)
    std::atomic<uint64_t> _tickCount{0};

    // Compute scheduling: underlying-driven (quantbox design).
    // Only recompute when the underlying (front-month) book changes.
    // Option ticks update market snapshots but do NOT trigger compute.
    bool _underlyingChanged = false;    // set by on_tick when underlying tick arrives
    bool _needsRefresh = false;         // set by on_trade/on_position/on_order to force refresh
    double _minComputeInterval = 0.02;  // min seconds between computes (debounce)
    double _lastComputeTime = 0;

    // B4: Session-based mid-day stop/resume scheduling
    wtp::WTSSessionInfo* _sessionInfo = nullptr;
    int32_t _stopLeadSeconds = 30;      // stop this many seconds before section end
    int32_t _resumeLagSeconds = 0;      // resume this many seconds after section start
    // B4 level-triggered state: quoting-stop state is DERIVED from absolute
    // time on every timer event (see isInQuotableZone), not from window-edge
    // detection — a delayed/dropped timer can no longer lose a whole stop
    // window.  _b4Primed guards startup: the CTG has been quoting since
    // on_init, and tradingStopMidDay/resumeTrading are not idempotent (they
    // fire the session-stop state machine), so the first event only
    // reconciles a genuinely-stopped state instead of calling both ways.
    bool _b4Primed = false;
    uint32_t _b4LastCurSec = 0;   // P1 (2026-11-19): stale timer-event guard (monotonic)
    /// Trading sections in normalized seconds-of-day; cross-midnight
    /// sections have end > 86400 (e.g. 2100-0100 -> [75600, 90000]).
    /// Built once from WTSSessionInfo on the first timer event.
    std::vector<std::pair<uint32_t, uint32_t>> _secSecs;
    bool _sessionStopped = false;       // currently in session-stop state

    // B2: Risk-free rate curve
    std::vector<std::pair<double, double>> _rateCurve; // (days, rate) sorted

    // A6: Scanners
    wt_option::OptionScanCoordinator _scanCoord;

    // Scanner execution context (bridges to IHftStraCtx)
    wt_option::ComboExecContext _comboCtx;
    // Active combo orders (for timeout checking and fill routing)
    std::vector<wt_option::ComboOrderPtr> _activeCombos;

    // B7: Attribute publisher for monitoring
    wt_option::AttributePublisherPtr _attrPub;

    // B9: Expiration simulator (session-level PnL)
    wt_option::ExpirationSimulatorPtr _expSim;

    // B10: Option value writer (records to CSV)
    wt_option::OptionValueWriterPtr _valWriter;
    double _ovwStartTime = 0;
    double _ovwEndTime = 86400;
    double _ovwPeriod = 5.0;
    bool _ovwEnabled = false;

    // Enhancement modules (borrowed from quantbox)
    wt_option::RiskLimitsEx _riskLimitsEx;                          // Extended risk limits
    wt_option::FillPriceCheckerPtr _fillPriceChecker;                // Fill price deviation monitor
    wt_option::PositionGuard::Config _positionGuardCfg;
    std::unordered_map<std::string, wt_option::PositionGuardPtr> _positionGuards;  // Per-contract position guards
    // Audit 11-23: per-expiry hot params (SETPARAM keys "name:YYYYMM";
    // quantbox 逐月 GUI 参数对齐).  Applied to the pricer in applyHotParams.
    std::map<uint32_t, double> _hotTargDelta, _hotTargVega;
    std::map<uint32_t, double> _hotSprdFwd, _hotSprdAtmvol, _hotSprdCorr;
    // Batch 2 (hot-params-alignment-plan §A): quoting/obligation params —
    // quantbox GUI parity.  int-typed values ride double maps (registry
    // stores doubles; cast at the push site).
    std::map<uint32_t, double> _hotDeltaMin, _hotDeltaMax;
    std::map<uint32_t, double> _hotMaxQsize, _hotMaxPosStk, _hotMaxPosOpt;
    std::map<uint32_t, double> _hotSprdFut;
    std::map<uint32_t, double> _hotAutoClose;   // 0/1
    std::unordered_map<std::string, wt_option::PositionOffsetMgrPtr> _positionOffsets; // Per-contract offset managers
    wt_option::QuoteStatistics _quoteStats;                          // Quote statistics (session-level)
    // P1 batch-3.2: per-expiry fill-intensity estimator (AS decay fit) —
    // spread widens when fills land far from the mid (toxic flow).
    std::map<uint32_t, wt_option::TradingIntensity> _intensity;
    bool _intensityEnable = false;
    uint64_t _tickTimestampUs = 0;                                   // Last tick arrival time (for latency measurement)

    // B2/3.3: single per-order registry — exchange-report anomaly protection
    // (IssuedOrderTracker absorption) + fill-deviation inputs + 3.6
    // fill-quality attribution source.  Replaces the former parallel
    // OrderAnomalyGuard::Rec / FillPriceChecker::IssueInfo tables.
    wt_option::IssuedOrderRegistry _orderRegistry;

    // P0-3 (framework-alignment-upgrade-plan-20261204 §2.2): rolling order
    // journal + startup reconcile.  The journal appends every order lifecycle
    // event to journals/ORDERS_<tdate>.jsonl; at session begin the previous
    // run's expected-live set is loaded so broker survivors can be reconciled
    // (known survivor vs unknown-live, multilayer §4.1).
    wt_option::OrderJournal _orderJournal;
    std::unordered_map<uint32_t, wt_option::OrderJournal::LiveRec> _journalLiveExpected;
    std::unordered_map<uint32_t, wt_option::OrderJournal::LiveRec> _journalAllIssued;
    uint32_t _unknownLiveCount = 0;      // broker orders with no journal record
    uint32_t _knownSurvivorCount = 0;    // broker orders reconciled to the journal
    std::unordered_set<uint32_t> _unknownLiveIds;   // dedup unknown-live WARN per order

    // 3.6 fill-quality attribution configuration
    bool _attrEnable = false;
    std::string _attrOutDir = "outputs_bt";
    uint32_t _attrKeepMaxRecs = 20000;  // size-bound registry purge (live+backtest safe)
    uint32_t _attrGraceSec = 300;       // done records younger than this are never purged
    uint32_t _curSessionDate = 0;       // owning session for new registry records

    // Scanner throttle (D) — see setupScanners / ControllableTradingGrid
    double _scanThrottleCooldown = 5.0;   // per-code hit cooldown (seconds)
    double _scanThrottleGrowth = 0.25;    // refire early only if signal grew >= 25%
    int32_t _scanMaxActiveCombos = 3;     // concurrent scanner combo cap
    /// Leg-fill timeout for scanner combos (seconds). 130ms is the quantbox
    /// original — right for live HFT, but under backtest tick cadence (~500ms)
    /// it leaves ~one event to fill. Configurable via
    /// scannerThrottle.comboTimeoutMs (audit 2026-11-13 v2 T1-6).
    double _comboTimeoutSec = 0.130;
    bool _comboUnwindOnFail = true;    // scannerThrottle.comboUnwindOnFail

    // P2: quoting-duty metric — enabled sim-seconds vs the session's
    // tick-active window (first→last timer payload time).  ALL references
    // are enqueue-side payload times (secOfDay + midnight-wrap base):
    // processing-time clocks jitter run-to-run and made the ratio
    // irreproducible (observed 25.8% vs 100% same-day variance), and the
    // scheduled section sum is wrong here — one trading-date session spans
    // night+day (~18h wall) so enabled can exceed it.
    double _dutyAccumSec = 0;
    double _dutyEpochBase = 0;      // +86400 per midnight wrap (payload clock)
    double _dutyLastSimT = 0;       // last payload sim-time (accumulation ref)
    double _dutyWinStartT = 0;      // first timer payload time of the session
    double _dutyWinEndT = 0;        // last timer payload time of the session
    uint32_t _dutyLastSecOfDay = 0; // last payload secOfDay (wrap detector)
    // AEP session-begin snapshot of queueDrops for the per-session delta in
    // the session-end metrics line (T0-3, audit 2026-11-13 v2).
    uint64_t _aepDropsSessionStart = 0;

    /// Market-readiness gate (user-approved design): readiness is a SINGLE
    /// flag owned by ExpiryData::isFitReady — session open clears it, a
    /// successful fit publish sets it (OptionPricer2::publishFittedCurves),
    /// and a sustained point drought (> MIN_FIT_AGE_BEFORE_REBLOCK since the
    /// last publish) clears it again.  The pricer turns !fitReady into
    /// priced=false, so CTG quoting and scanner dispatch are gated by the
    /// existing isPriced() checks — no parallel block set here.
    /// Hysteresis: time of the last fit publish per expiry — a fresh curve
    /// survives transient point droughts (seconds of one-sided quotes)
    /// without yanking resting orders.  Cleared at session open.
    std::unordered_map<uint32_t, double> _expFitPublishT;
    static constexpr double MIN_FIT_AGE_BEFORE_REBLOCK = 30.0;  // seconds
    /// 2026-12-20 (P0-1): last gate-reject re-anchor probe per expiry.  A
    /// sustained dataset-gate rejection means OUR anchor is off the market
    /// scale, so the strategy re-seeds the anchor from the near-ATM reference
    /// median — but at most once per cooldown so a rejecting expiry cannot
    /// re-base its curves every fit period.  Cleared at session open.
    std::unordered_map<uint32_t, double> _expFitGateProbeT;
    static constexpr double VOLFIT_GATE_PROBE_COOLDOWN = 300.0;  // seconds
    /// Strategy-side re-block (session open / sustained drought).  The
    /// unblock side lives in OptionPricer2::publishFittedCurves.  Logs
    /// transitions only.
    void setExpiryFitReady(uint32_t exp, bool ready, const char* reason);

    // R1: latest exchange price limits per code (from tick feed)
    struct PriceLimit { double upper = 0; double lower = 0; };
    std::unordered_map<std::string, PriceLimit> _priceLimits;

    // R5: timer-event dedup state (suppress the per-tick timer storm)
    uint32_t _lastTimerDate = 0;
    double   _lastTimerSecOfDay = -1e9;
    // Worker减负: options changed by tick/trade/position in the current batch.
    std::unordered_set<std::string> _dirtyOptions;
    // Baseline worker latency from on_tick_batch to on_batch_complete.
    std::chrono::steady_clock::time_point _batchStartSteady{};
    bool _batchStartValid = false;
    wt_option::LatencyHistogram _batchLatencyUs;
    // Per-instance batch counter; a function-static here races when multiple
    // strategy workers are running in the same process.
    uint64_t _batchCount = 0;

    // Market freshness gate.  0 disables the check.
    uint64_t _marketStaleTimeoutMs = 3000;
    double _recoveryQuietSec = 2.0;    // 2026-12-09: post-sweep quiet window (flow-control isolation)
    double _recoverySweepTime = 0.0;   // sim-seconds when the recovery sweep was issued (0 = none)
    // 2026-12-12 independent fix: gate the unconfirmed-tracker sweep until
    // the broker position burst has gone quiet (SimNow midnight settlement
    // lag), with a bounded max-wait fail-safe when checkpoint state exists.
    double _lastPositionCbSec = 0.0;
    double _recoverySnapshotWaitSec = 30.0;
    bool _marketStaleActive = false;
    bool isMarketFresh(uint64_t nowMs) const;
    std::string describeMarketStaleness(uint64_t nowMs) const;   // 2026-12-16: per-leg stale diagnostics

    // R8: unified trading state — single writer for enabled/panicked
    wt_option::TradingState _tstate;
    // Fail-safe fence (plan D): set IMMEDIATELY on the engine callback thread
    // when the channel is lost; cleared by the worker only after the recovery
    // sweep completes.  All send paths check it before touching the wire, so
    // a lost channel stops quoting instantly instead of waiting for the
    // queued worker callback (which may lag or, pre-fix, could be dropped).
    std::atomic<bool> _channelDown{false};

    // P0 fix (2026-11-24): per-code quiet window after an empty OrderIDs
    // result (riskmon exclusion / funds reject).  executeQuoteIds /
    // executeOrderIds record code -> release-time here; while the window is
    // active the send paths return empty silently instead of re-piercing the
    // framework's "is forbidden to trade" check on every quote cycle
    // (1,467 spam lines in 19 min for one contract on 11-24).  Cleared on
    // channel_ready / session begin so a recovery re-probes every code.
    std::unordered_map<std::string, double> _forbiddenBackoff;
    // Native-quote failures must never cool down ordinary reducing orders
    // (QM_CLOSE/flatten), and ordinary failures must never cool down quote.
    std::unordered_map<std::string, double> _quoteSendBackoff;
    static constexpr double _forbiddenBackoffSec = 60.0;

    void setState(wt_option::TradingStateType t, const std::string& reason);
    bool _tradingStateEnabled() const;
    void applyTradingState();

    // R9: structured hot-command bus (replaces raw manual_order parsing)
    wt_option::CommandBus _cmdBus;
    wt_option::OptionCommandHandlers _cmdHandlers;
    void registerCommands();
    // Hot params are applied on the async worker, never on the framework
    // callback thread that invokes on_params_updated().
    std::atomic<bool> _hotUpdatePending{false};
    void applyHotParams();

    // P1 UI bridge (config: params.ui — WtRunner only passes the params
    // subtree, so the section must live here, not at config root). Disabled
    // by default: backtest loads the same .so untouched.
    wt_option::UiBridge::Config _uiCfg;
    std::unique_ptr<wt_option::UiBridge> _uiBridge;
    // T1.1 (remediation): last startup validation result — UI snapshot surface
    // (T6) reads this; kept even when strict mode is off.
    wt_option::ValidationResult _lastCfgValidation;
    /// T2.5 (remediation): root-level hot-param baseline keys were explicitly
    /// set in config (they lose to the nested pricer subtree — with WARN).
    bool _rootHotBaselineExplicit = false;
    // Worker-thread flags consumed by on_batch_complete (never locked).
    bool _uiForceSnapshot = false;
    bool _uiFillsPending = false;
    void buildUiSnapshot(wt_option::UiSnapshotView& v);
    /// 2026-12-17: aggregate OQM freeze/cancel-stuck state for UI observability.
    void collectOqmStuckStats(double nowSec, uint32_t& stuckContracts,
                              uint32_t& pendingOrders, double& maxStuckSec,
                              std::string& codes) const;
    double _lastOqmStuckAlertSec = -1e9;
    void collectUiFills(std::vector<wt_option::UiFillView>& out);

    // R10: portfolio delta-hedge executor (default off)
    bool   _deltaHedgeEnable = false;
    std::string _primaryHedgeCode;
    wt_option::DeltaHedgeExecutor::Config _hedgeCfg;
    wt_option::OptionHedgeCoordinator _hedgeCoord;   // owns in-flight + cooldown
    // P1 (2026-11-18): multi-leg delta hedge — one exclusive leg per enabled
    // expiry (its own month future, strictly attributed) + one optional
    // shared portfolio leg (residual tier). Empty legs = legacy single leg.
    std::vector<wt_option::OptionHedgeCoordinator::Leg> _hedgeLegs;
    std::string _sharedHedgeCode;
    bool _deltaHedgeLotWarned = false;
    void checkDeltaHedge(double nowSec);
    /// v4 P1b: exposure over limit AND the reducing channel proven dead
    /// (no reducing fills, reject rate ≥ panic_fail_rate, sustained
    /// panic_fail_streak_sec) — the only position-risk path to Panic.
    bool reducingChannelFailed(double nowSec) const;
    /// v4 P1b hooks: track reducing-direction order flow.
    void noteReducingOrder(double nowSec);
    void noteReducingFill(double nowSec);
    void noteReducingReject();
    /// Resolve delta-per-lot from the hedge contract multiplier; <=0 means unknown.
    double resolveDeltaPerLot();

    /// Close-phase delta flatten (user-approved design): close times are
    /// derived from the FRAMEWORK session info (WTSSessionInfo trading
    /// sections) — a section end that starts an inter-section gap >= the
    /// median gap is a daily close (SHFE: day 15:00 / night 01:00; lunch
    /// breaks are below the median and never qualify).  The strategy layer
    /// configures only how long before the close to start
    /// (delta_hedge.flatten_lead_seconds).  While active, the hedge channel
    /// drives portfolio delta to ~0 (half-lot deadband); option legs
    /// (vega/theta) stay.  Disarmed on resume / session begin.
    std::set<uint32_t> _closeSectionEnds;          // seconds-of-day closes
    bool   _closeSectionEndsComputed = false;
    double _closeFlattenLead = 60.0;               // start this many sec before the close
    bool   _closeFlattenActive = false;
    double _flattenAggrTicks = 2.0;   // close-flatten price aggression (ticks beyond touch)
    void disarmCloseFlatten();        // cancel in-flight hedge orders + disarm
    void computeCloseSectionEnds();   // median-gap rule over framework session sections

    // R-P1: prediction accuracy loop closure
    wt_option::PredictionEvaluator _predEvaluator;
    // §2.7: dedicated evaluator for the DirectionPredictor's forecasts (clean
    // ema_slope calibration metrics, separate from the naive/scanner feed).
    wt_option::PredictionEvaluator _dirPredEvaluator;
    // §1.5: MM metrics (markout adverse-selection + fill quality), side-car.
    wt_option::MmMetrics _mmMetrics;
    // §2.3 follow-up: positions restored from the PnL checkpoint, awaiting
    // cross-check against the first broker snapshot (one-shot per contract).
    std::unordered_map<std::string, int32_t> _pnlRestoredPos;
    // T5.5 (remediation): contracts whose checkpoint realized PnL is suspect
    // (position mismatch corrected / never-confirmed sweep). UI-visible via
    // risk.pnlUnreconciled count — a suspect daily-loss input is never silent.
    std::set<std::string> _pnlUnreconciled;
    // Ch.19 #5 (finalized): subset flagged at same-day restart because the
    // process was down with an open position or live journal orders —
    // downtime fills are unverified against broker history.
    std::set<std::string> _pnlDowntimeSuspect;
    // D1 layer-2 (2026-12-07): checkpoint states stashed at session begin.
    // OTDs are created lazily on first ticks, so most trackers do not exist
    // when restorePnlCheckpoint runs — the first-tick init path applies the
    // stashed state per code instead of the preSettle seed.
    std::map<std::string, wt_option::PnlTracker::Checkpoint> _pendingCheckpointStates;
    /// D3 (2026-12-07): true while any position-carrying code is still
    /// waiting for its first-tick seed — risk gates fed by portfolio PnL
    /// must not evaluate the transient partial-seed reading.
    ///
    /// 2026-12-17 P0: a seed can be blocked forever by an illiquid contract
    /// (e.g. deep-OTM option held short with no ticks after a restart).  Each
    /// blocking code now has an active-trading timeout; on timeout it leaves
    /// the gate-blocking set but stays in _pnlPendingInit so a late tick can
    /// still restore its checkpoint.  Timed-out codes are surfaced as
    /// degraded in logs/UI and contribute a broker-checked checkpoint
    /// realized-PnL fallback until restored.
    bool pnlSeedWindowOpen() const;
    bool isPnlSeedBlocking(const std::string& code) const;
    void updatePnlSeedGate(double nowSec, bool tradingActive);
    double pendingCheckpointFallbackPnl() const;
    uint32_t pnlSeedPendingCount() const;
    bool pnlSeedGreeksDegraded() const;
    // 2026-12-17 P0 state: timed-out seed blockers (still pending for late
    // tick restore), per-code accumulated active trading time, deferred
    // restore warnings and timeout threshold.
    std::set<std::string> _pnlSeedTimedOut;
    std::set<std::string> _pnlSeedDeferWarned;
    std::map<std::string, double> _pnlSeedActiveSec;
    bool _pnlSeedTimerActive = false;
    double _pnlSeedLastNowSec = 0.0;
    double _pnlSeedTimeoutSec = 60.0;

    // Phase 2: scenario stress (delta-gamma-vega-theta) on the portfolio book
    wt_option::StressAnalyzer _stress;       // immutable scenario source after init
    wt_option::AsyncStress _asyncStress;     // pure value-snapshot background job
    double _lastStressTime = -1e9;
    double _stressLimit = 0.0;   // 0 = alert-only; >0 = Panic if worst < -limit
    double _stressResultTtlSec = 5.0;
    uint64_t _stressSubmitSeq = 0;
    uint64_t _stressPublishedSeq = 0;

    // B1: estimated-margin guard (config-driven; exchange does not publish
    // margins via commInfo, so rates are calibrated in config)
    struct MarginConfig {
        bool enabled = false;
        double futRate = 0.10;          // per-unit notional rate for futures leg
        double optShortRate = 0.12;     // per-unit UNDERLYING notional rate for short options
        double maxMargin = 0;           // account limit (0 = disabled)
        double warnRatio = 0.9;
        double checkPeriodSec = 5.0;
    } _marginCfg;
    double _lastMarginCheckTime = 0;
    std::atomic<bool> _limitsBreached{false};   // Greeks/daily-loss/margin breach latch
    // v4 P1b: reducing-channel failure detection — severity alone never
    // triggers Panic (aligned with the original: panic is for MARKET shocks);
    // it fires only when the exposure is over limit AND the reducing channel
    // is proven dead (no reducing fills, reject rate ≥ panic_fail_rate, for
    // panic_fail_streak_sec).
    std::atomic<double> _riskSeverity{0.0};
    // §1.3/§2.5 (framework-alignment-upgrade-plan-20261204; 限位行动语义
    // = 告警-only, 用户拍板 2026-12-05): unified risk-source registry.  All
    // sources are READERS of existing state — the registry never writes the
    // arbiter and never gates trading; limit breaches ALERT (log + UI push,
    // episode onset + cooldown re-alert) and the aggregate severity floors at
    // 1.0 while any panic latch is active.
    wt_option::RiskSourceRegistry _riskSources;
    std::shared_ptr<wt_option::StateFedRiskSource> _riskLimitsSource;
    std::shared_ptr<wt_option::StateFedRiskSource> _riskGuardSource;
    double _panicFailStreakSec = 120.0;
    double _panicFailRate = 0.8;
    double _redLastFillSec = -1.0;       // last reducing-direction fill (-1 = none yet)
    double _redFirstOrderSec = -1.0;     // first reducing-direction order (-1 = none yet)
    uint32_t _redOrdersSinceFill = 0;    // reducing orders since last reducing fill
    uint32_t _redRejectsSinceFill = 0;   // rejected subset of the above
    double _redFailAlertLastSec = -1e9;  // last operator alert for the failed channel
    double _pnlDiagLastSec = -1e9;       // ⑤: last PnL-chain reconciliation diag (60s rate limit)
    // D2 (2026-12-07): futures-leg stray-quote mark guard (config-gated,
    // default off — enabled in production config).  See QuotePipelineHost
    // PnlMarkCtx for the mechanism.
    bool _pnlMarkGuardEnable = false;
    double _pnlMarkGuardMaxDev = 0.02;
    uint32_t _pnlMarkGuardSkips = 0;
    double _pnlMarkGuardWarnSec = -1e9;
    // A2 user rule (2026-12-07): codes whose ticks carry no preClose have no
    // working PnlTracker — disabled once, on the first such tick; they keep
    // contributing 0 to the portfolio PnL across reconnect session-begins.
    std::unordered_set<std::string> _pnlDisabledCodes;
    // A3 (2026-12-07 fallback audit): set on the FIRST broker position
    // snapshot — pnlSeedWindowOpen treats pre-first-snapshot pending codes
    // as "unknown" (window open) instead of "flat".
    bool _brokerSnapshotSeen = false;
    bool _oqmCountersRestored = false;   // L2b: same-day counter restore runs once, on first channel_ready
    double _pnlSplitLastSec = -1e9;      // L3: last book-vs-full PnL split log (60s rate limit)
    bool _panicCheckerEnable = true;     // v4.1 P2: fill-price checker panic switch
    bool _fifoPnlMode = false;                  // B5

    void checkMarginLimits(double nowSec);       // B1
    void checkRiskLimitsEx();                    // A2 (Greeks / daily loss)
    /// 12-03: ungated carried-position PnL mark (see call site for rationale).
    void markCarriedPositions();
    bool submitAsyncVolFit();                    // Phase 9 async fit snapshot
    void publishAsyncVolFit();                   // worker batch-boundary publish
    void submitAsyncStress(double now);          // worker: value snapshot only
    void publishAsyncStress(double now);         // worker: all logs/state/UI side effects

    // Option contracts to subscribe (from config)
    std::vector<std::string> _optionCodes;

    // P10: Hot-update params (sync_param pointers, nullptr in backtest)
    struct HotParams {
        double* wgt_vegaflow = nullptr;
        double* wgt_frontfut_skew = nullptr;
        double* wgt_deltaflow = nullptr;
        double* wgt_atmsig = nullptr;
        double* wgt_rollema = nullptr;
        // Audit 11-22 (round 3): GVV blend weight (quantbox gvv_weight knob)
        double* volcurve_weight = nullptr;
        double* sticky_base = nullptr;
        double* improve_retreat_ratio = nullptr;
        double* trade_shock_ticks = nullptr;
        // v3 risk-shift hot params
        double* risk_shift_distort_delta = nullptr;
        double* risk_shift_max_delta = nullptr;
        double* risk_shift_distort_vega = nullptr;
        double* risk_shift_max_vega = nullptr;
        double* risk_shrink_start = nullptr;
        double* risk_shift_distort_vega_vol = nullptr;
        double* risk_shift_max_vega_vol = nullptr;
        int32_t* max_tps = nullptr;
        int32_t* command = nullptr;   // 0=normal, 1=stop, 2=panic, 3=resume
        int32_t* qmode_override = nullptr;  // 0=no override, 1=ON, -1=OFF, 2=CLOSE
        // B8: Manual order params (set via sync_param string "manual_order")
        // Format: "B,code,price,qty" (buy) or "S,code,price,qty" (sell) or "C,code" (cancel)
        const char* manual_order = nullptr;
        uint32_t manual_order_counter = 0;  // track changes
    } _hot;

    double hotVal(double* ptr, double fallback) const {
        return ptr ? *ptr : fallback;
    }
    int32_t hotVal(int32_t* ptr, int32_t fallback) const {
        return ptr ? *ptr : fallback;
    }

    // Setup helpers
    void setupGrid();
    void setupPricer();
    void setupCTG();
    void setupAsyncCallbacks();
    void setupSignals();
    void setupPredictor();
    void setupScanners();
    void wireStrikeFinders();                        // R3
    bool withinPriceLimits(const std::string& code, double price);  // R1

    // Order executors (bridge to IHftStraCtx)
    int32_t executeQuote(const std::string& code, double bidP, uint32_t bidQ,
                         double askP, uint32_t askQ);
    std::pair<uint32_t, uint32_t> executeQuoteIds(const std::string& code,
                                                  double bidP, uint32_t bidQ,
                                                  double askP, uint32_t askQ);
    int32_t executeOrder(const std::string& code, bool isBuy, double price, uint32_t qty);
    /// Submit a single order and return every exchange localid produced by the
    /// framework action policy.  Callers that track in-flight state (hedge,
    /// combo) must use this instead of the success-count wrapper below.
    OrderIDs executeOrderIds(const std::string& code, bool isBuy,
                             double price, uint32_t qty,
                             wt_option::OrderTag tag = wt_option::OrderTag::Unknown);
    /// P1 batch-4.3: `tag` attributes the order source (MM quote / hedge /
    /// scanner) for UI bucketing; the registry upgrades Unknown -> concrete
    /// but never downgrades, so the idempotent OQM mirror re-registration
    /// cannot wipe a tag set by the primary path.
    void registerIssuedOrderIds(const std::string& code, const OrderIDs& ids,
                                double price, uint32_t qty, bool isBuy,
                                wt_option::OrderTag tag = wt_option::OrderTag::Unknown);
    /// 3.6: session-end export of fill_attribution.csv + aggregate log.
    void exportFillAttribution(uint32_t tdate);

    /// P1 batch-5.4: hot-param persistence.  SETPARAM only wrote through the
    /// hot pointers — a restart reverted every tuned weight to the config
    /// default (the shm path survives via the framework, the member path did
    /// not).  Every successful value-like SETPARAM is dumped to
    /// generated/hot_params.json and replayed at startup BEFORE sync_param
    /// registration, so the persisted value becomes the framework-registered
    /// default.  Keys: value-like params only — command/qmode_override/
    /// manual_order are explicitly excluded (replaying a STOP/PANIC at
    /// startup would be a footgun).
    /// P1 batch-5.5: graded UI alert with a 2s global rate limit (the
    /// registry can raise anomalies in bursts — e.g. one per unknown fill —
    /// and without the limit one incident spams hundreds of WS frames).
    void pushUiAlert(uint8_t level, const std::string& msg);
    // P3 实盘对账: surface PositionGuard position discrepancies to the UI
    // alert channel (they already gate trading + log om_risk; the callback
    // was never wired).  Called once per guard at creation.
    void wirePositionGuardAlert(const std::string& code,
                                const wt_option::PositionGuardPtr& guard);

    void persistHotParam(const std::string& key, double value);
    // Rewrite the existing persistence file after the session date is known.
    // A null updateKey means normalization only (no parameter value changes).
    /// Batch 3: full-file rewrite from _hotStamps (v2 format).  Expired
    /// per-expiry keys are pruned; a session-boundary call must not create
    /// a new file from an empty stamp set (preserves the P1 recovery rule).
    void writeHotParams(bool dropKey = false, const std::string& dropKeyName = "");
    void persistHotParamsForSession();

    // ------------------------------------------------------------------
    // Audit 11-23 (P1): hot-parameter registry — the SINGLE source of truth
    // for validation, routing, persistence, snapshot echo/schema and the
    // audit trail.  setHotParam/applyHotParams/persistHotParams/replay all
    // consult it; the UI renders from the schema it publishes.
    // §3.1 decomposition step 1: storage + lookup extracted to ParamRegistry;
    // the strategy keeps the engine (setParam/persist/replay) and the entry
    // definitions (buildParamRegistry lambdas capture strategy state).
    // ------------------------------------------------------------------
    using ParamDesc = wt_option::ParamRegistry::ParamDesc;
    wt_option::ParamRegistry _paramReg;
    void buildParamRegistry();

    // §3.1 step 2: channel/session recovery orchestration component.  The
    // strategy injects its state operations via buildChannelRecoveryHooks();
    // the component owns the recovery orchestration (state transitions,
    // sweep, OQM counter restore, guard reset).
    wt_option::ChannelRecoveryController _channelRecovery;
    wt_option::ChannelRecoveryController::Hooks buildChannelRecoveryHooks();
    wt_option::ChannelRecoveryController::SessionHooks buildSessionHooks();

    // §2.3: PnL state checkpoint — periodic persist (300s) + session-begin
    // restore so a same-day restart keeps the intra-day realized PnL (the
    // daily-loss limit loses pre-restart losses otherwise).
    void checkpointPnlState();
    void restorePnlCheckpoint();
    // Ch.19 #5: flag contracts whose downtime fills are unverified.
    // P1-5 (2026-12-20): gapOverlapsTrading=false suppresses the flag when the
    // restart downtime provably could not contain a fill.
    void markDowntimeIfSuspect(const std::string& code,
                               const wt_option::PnlTracker::Checkpoint& cp,
                               bool gapOverlapsTrading = true);
    /// P1-5 (2026-12-20): trading-session windows (seconds-of-day; end<start
    /// wraps past midnight) used to decide whether a restart downtime gap could
    /// have contained fills.  Defaults cover the Chinese futures/options day
    /// and night sessions; override for other venues / replay harnesses.
    std::vector<wt_option::PnlCheckpoint::SessionWindow> _downtimeSessionWindows = {
        {9.0 * 3600.0, 15.0 * 3600.0 + 15.0 * 60.0},   // 09:00-15:15 day session
        {21.0 * 3600.0, 2.0 * 3600.0 + 30.0 * 60.0},   // 21:00-02:30 night session
    };
    void setDowntimeSessionWindows(
        std::vector<wt_option::PnlCheckpoint::SessionWindow> w) {
        _downtimeSessionWindows = std::move(w);
    }
    void checkpointGarchState();
    void restoreGarchCheckpoint();

    // §3.1 step 3: delta-hedge orchestration component.  The strategy injects
    // config/state/data via buildHedgeCtx(); the controller orchestrates
    // _hedgeCoord (risk-tier, close-flatten pricing, multi-leg rebalance).
    wt_option::HedgeController _hedgeController;
    wt_option::HedgeController::Ctx buildHedgeCtx();
    /// Batch 3 (§C3): override mk/mkExp [lo,hi] from config `param_ranges`
    /// (object of base -> [lo,hi] | {min,max}) — per-product ranges without
    /// code changes.  Unknown keys warn and are ignored.
    void applyParamRangesFromConfig();
    /// Batch 3 (§D-3): drop one hot override and re-push the config default
    /// (PARAMRESET,<key>).  Refuses global keys (baseline == restart default).
    bool resetHotParam(const std::string& key, std::string& err);
    const ParamDesc* findParamDesc(const std::string& key, uint32_t& exp) const;
    void appendParamAudit(const std::string& key, double oldV, double newV);
    size_t replayHotParams();   // returns number of params applied

    /// Batch 2 (hot-params-alignment-plan §A/P0-1): the single canonical
    /// per-expiry push.  Every value merges the hot map (operator state)
    /// over the config default, so startup, EXPIRYENABLE on and hot updates
    /// share one path and no toggle can silently reset tuned values.
    /// enableIt=true additionally creates/enables the erc entry (cold
    /// expiry); with false the push is find-only (no erc materialization).
    void pushExpiryHotAware(uint32_t exp, bool enableIt);

    // C1 (2026-11-28, hot-params-alignment-plan §C): dimensional sanity
    // warning for spread-like hot params — warn-only (value still applies),
    // empty string = sane.  The pure decision lives in
    // quote_risk::sprdHotParamSanity (unit-tested); this gathers ctx-aware
    // inputs (config default, futures tick) and formats the message.
    // Replay path is exempt at the call site (see setHotParam).
    std::string hotParamSanityMsg(const ParamDesc& d, uint32_t exp, double value) const;
    /// Futures-side price tick for an expiry (hedge, else underlying
    /// commodity).  0 = unknown (no ctx / unconfigured) — sanity passes.
    double futuresPriceTick(uint32_t exp) const;

    /// P1-4 (2026-12-20): all-expiries-silent watchdog.  EXPIRYENABLE is a
    /// HOT switch — it does not survive a restart, so a restart with no month
    /// enabled (or every enabled month stuck behind the vol-fit gate) quotes
    /// nothing all session with no alarm.  Fires a level-2 UI alert when NO
    /// expiry is both config-enabled and curvesReady for >30s inside a
    /// quotable zone while the trading state is Normal.
    void checkAllExpiriesSilent(double now);
    double _allSilentSince = 0.0;
    double _allSilentAlertT = 0.0;
    /// P1 follow-up: runtime per-expiry quoting on/off (hot command
    /// EXPIRYENABLE,<expiry>,<on|off>).  Hot-off stages cancels for the
    /// expiry's live quotes; hot-on re-runs the initial per-expiry pricer
    /// configuration for expiries that started disabled.
    bool setExpiryEnabled(uint32_t exp, bool enable);
    bool executeCancel(uint32_t localid);
    /// Explicit NEW cancel attempt (pair watchdog / CancelRejected retry).
    bool executeCancelQuote(uint32_t localid);
    /// Full sweep result: only legs whose physical cancel was sent are listed.
    wt_option::CancelSweepResult executeCancelSweep(const std::string& code);
    /// Legacy count contract for CTG/UI callers.
    int32_t executeCancel(const std::string& code);

    // P3: RFQ worker 消费、策略级全局限流与 OQM 绑定
    void handleRfqOnWorker(const WTSRfqInfo& rfq);
    bool consumeRfqGlobalBudget(double nowSec, const wt_option::OptionQuoteManager::Config& cfg);
    void wireOqmRfq(const std::shared_ptr<wt_option::OptionQuoteManager>& om);
    void onOqmRfqState(const std::string& rfqKey, wt_option::RfqState st,
                       uint32_t bidId, uint32_t askId, const char* reason);
    bool handleRfqCommand(const std::string& rfqKey, bool ignore, std::string& err);
    wt_option::OptionQuoteManager* findOqmForCode(const char* stdCode);
};
