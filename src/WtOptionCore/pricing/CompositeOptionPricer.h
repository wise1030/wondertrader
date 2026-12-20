/*!
 * \file CompositeOptionPricer.h
 * \brief Composite option pricer with FAST/SLOW compute + ourMarkets logic
 *        (migrated from quantbox optioncore/CompositeOptionPricer, 388h + 2647cc)
 *
 * This is the heart of the option market-making pricer. Every business method
 * is preserved 1:1; only longbeach framework dependencies are replaced.
 *
 * Original dependencies removed:
 *  - longbeach::clientcore::ClockMonitor / TickProvider / IBook / ICandlestickListener
 *  - longbeach::stratlib::{CommandServicesHelper, notifiable, PropertyManager,
 *    MarketUpdateLog, MultiMarket}
 *  - longbeach::trading::IFillListener / Order
 *  - longbeach::signals::ISignal
 *  - longbeach::optioncore::CompositeOptionPricerParams_autogen (luabind codegen)
 *  - longbeach::clientcore::ClientContext
 *  - longbeach::math::EMAFilter
 *
 * Migration:
 *  - namespace longbeach::optioncore -> wt_option
 *  - base MMOptionPricer -> IOptionPricer (CommandServicesHelper dropped)
 *  - trading::IFillListener / ITickListener / OptionGridListener kept as
 *    abstract bases (wt_option versions)
 *  - ClientContext/ClockMonitor removed; getTime() reads m_time (double seconds)
 *  - OptionPricer2Params_autogen -> plain CompositeOptionPricerConfig struct
 *  - notifiable<T> -> plain T member (notify plumbing removed)
 *  - boost::shared_ptr -> std::shared_ptr
 *  - boost::function -> std::function
 *  - boost::optional<timeval_t> -> std::optional<double>
 *  - instrument_t -> std::string; expiry_t -> uint32_t
 *  - EMAFilter -> wt_option::EMAFilter (from OptionValues.h)
 *  - math::sign -> local helper
 *  - LpSolver::str2greek kept as a static helper (GreekType mapping)
 *  - PeriodicCurveFitter forward-declared; onFitCompleted takes const ref
 *
 * Migrated siblings (full implementations now live in this module):
 *  - OptionTradingData / OptionTradingDataPtr        (OptionTradingData.h)
 *  - UnderlyingTradingData / UnderlyingTradingDataPtr (UnderlyingTradingData.h)
 *  - ExpiryTradingData / ExpiryTradingDataPtr         (ExpiryTradingData.h)
 *  - OptionRiskData / OptionRiskDataPtr               (OptionRiskData.h)
 *  - OptionExpiryGreeks / OptionExpiryGreeksPtr       (OptionExpiryGreeks.h)
 *  - MarketLevel / Market / PriceSize                 (OptionValues.h)
 *  (migration-era stubs and the deleted OptionOrderInfo / FutureOrderInfo /
 *  InstrumentMDContext / LpSolver references removed)
 *
 * All computeOurMarkets sub-logic preserved:
 *  - computeValues FAST/SLOW scheduling
 *  - updateOurMarketSide / __computeBidAndAsk / __computeQuoteSize
 *  - __compute_interesting / __compute_teenie_price
 *  - risk_adjustment / alpha_adjustment
 *  - updateRiskShiftsDelta / updateRiskShiftsVega
 *  - updateDistortValues / updateTheoreticalValuesFuture
 *  - distort / riskShift / alpha / sticky / teenie / interesting / back-away
 */
#pragma once

#include "IOptionPricer.h"
#include "vol/IVolCurve.h"
#include "data/OptionValues.h"
#include "optioncoretypes.h"
#include "data/IOptionGridListener.h"
#include "OptionPricer2.h"
#include "IPricerCapabilities.h"
#include "Signals/ISignal.h"
#include "Signals/AlphaMode.h"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <functional>
#include <cstdint>

namespace wt_option {

// Forward declarations of not-yet-migrated siblings -------------------------
class OptionGrid;
class OptionRisk;
class OptionPricer2;
class PeriodicCurveFitter;
class StrikeData;
class OptionData;
class ExpiryData;
class OptionGreeks;
using OptionGreeksCPtr = std::shared_ptr<const OptionGreeks>;

class OptionTradingData;        using OptionTradingDataPtr = std::shared_ptr<OptionTradingData>;
class UnderlyingTradingData;    using UnderlyingTradingDataPtr = std::shared_ptr<UnderlyingTradingData>;
class ExpiryTradingData;        using ExpiryTradingDataPtr = std::shared_ptr<ExpiryTradingData>;
class OptionRiskData;           using OptionRiskDataPtr = std::shared_ptr<OptionRiskData>;
class OptionExpiryGreeks;       using OptionExpiryGreeksPtr = std::shared_ptr<OptionExpiryGreeks>;
class InstrumentMDContext;      using InstrumentMDContextPtr = std::shared_ptr<InstrumentMDContext>;
class LpSolver;

// OrderStub for fill tracking (trade-shock back-away) ------------------------
struct OrderStub {
    double fillPrice = 0;
    double fillTime = 0;
    std::string code;
    int dir = 0; // 0=buy, 1=sell
};
using OrderStubPtr = std::shared_ptr<OrderStub>;

// Side / direction enums (replaces longbeach side_t / dir_t) -----------------
enum side_t { BID = 0, ASK = 1 };
enum dir_t  { BUY = 0, SELL = 1 };
inline int dir2sign(dir_t d) { return d == BUY ? 1 : -1; }

// QuoteMode constants (mirror longbeach ON/OFF/AUTO/CLOSE/FLAT)
constexpr int QM_OFF_val   = -1;
constexpr int QM_AUTO_val  = 0;
constexpr int QM_ON_val    = 1;
constexpr int QM_CLOSE_val = 2;
constexpr int QM_FLAT_val  = 3;

// ----------------------------------------------------------------------------
// CompositeOptionPricerConfig (replaces CompositeOptionPricerParams_autogen)
// ----------------------------------------------------------------------------
class CompositeOptionPricerConfig : public IOptionPricer::ConfigBase
{
public:
    CompositeOptionPricerConfig();

    // black pricer sub-config
    OptionPricer2ConfigPtr black_params;

    // alpha weights — LEGACY fallback alpha ONLY (alpha.mode = legacy).
    // In signals mode these are ignored and never hot-applied (see
    // applyHotParams / setAlphaWeights); a signals.alpha section present in
    // the strategy config forces alpha.mode=signals regardless of them.
    double wgt_vegaflow        = 0.0;
    double wgt_frontfut_skew   = 0.0;
    double wgt_frontatmv_flow  = 0.0;
    double wgt_rollema         = 0.0;
    double wgt_deltaflow       = 0.0;
    double wgt_atmsig          = 0.0;

    // Explicit alpha architecture (alpha-dimension-design-revision-20261204.md).
    // alpha_mode: 0=auto (strategy resolves before construction), 1=off,
    // 2=signals, 3=legacy — see Signals/AlphaMode.h.
    int    alpha_mode          = 0;
    // Channel caps in PRICE units, applied inside alpha_adjustment in signals
    // mode (legacy mode keeps its historical unbounded behaviour).  0 = cap
    // disabled; the per-signal caps in AlphaSignals.* are the primary bound,
    // these are the per-channel backstop so no combination of signals and
    // weights can push the quote center out of the market.
    double alpha_cap_vega_price  = 0.0;
    double alpha_cap_delta_price = 0.0;
    double alpha_cap_total_price = 0.0;

    // N4 (2026-12-12, signal-coupling-review §8.2.5): hard upper bound on the
    // risk-signal widen factor that multiplies our_cost.  Without it a single
    // signal can push the half-spread without bound: +inf used to reach
    // QuoteInputGuard (quote cleared + contract deactivated), and NaN was
    // silently swallowed by std::max — i.e. the protection just disappeared.
    // <=0 falls back to the 5.0 default.
    double risk_widen_max = 5.0;

    // P1 (2026-11-18): per-expiry net-delta quote skew. ddAdj =
    // -coef * expiryNetDelta(incl. exclusive hedge legs) * sign(contractDelta)
    // folded into the alpha application (:915-916). X>0 lifts bid+ask (more
    // eager to BUY); the sign pattern makes every contract's quote incentivise
    // closing its own month's net-delta gap. 0 = disabled (default).
    double wgt_exp_ddelta      = 0.0;

    // sticky / teenie
    double sticky_base         = 0.0;
    double improve_retreat_ratio = 1.0;
    // Ch.19 #3 comment correction: the 4.1-audit UNSUPPORTED placeholder was
    // REPLACED on 2026-11-25 — teenie now follows the original MMPricer
    // semantics (bid ≤ mkt_best + 1 tick, mirrored for ask; a missing market
    // price on a side skips that side, see computeOurMarkets). Default off;
    // the constructor no longer force-disables it.
    bool   enable_teenie_pricing = false;

    // EMA windows (seconds)
    double ema_roll_front_fut_window = 120.0;
    double vegaflow_window           = 120.0;
    double frontatmv_flow_window     = 120.0;
    double frontfut_skew_window      = 120.0;
    double deltaflow_window          = 120.0;
    double ema_sprd_vs_atmfwd_window = 120.0;
    double forward_spread_ema_window  = 120.0;
    // P0-① (audit 2026-11-18): was 5.  Both ExpiryData.h and the per-expiry
    // config layer default this to 1 ("any single contributor" — quantbox
    // semantics), but onAddOption forced 5 here, so an expiry whose option
    // parity points are one-sided on simnow (e.g. 202612: future leg alive,
    // booksWithBid 52/52) could never reach 5 contributors and stayed
    // forwardReady=false forever — never fitted, never priced, whole month
    // dead.  1 restores "option pair OR future mid alone is enough".
    int    min_strikes_for_synthetic = 1;

    // compute cadence
    double slow_compute_interval   = 15.0;
    // SLOW/Stress 出热路径 (§3.2, comprehensive-review): underlying-driven
    // SLOW scheduling.  false (default) = fixed timer (slow_compute_interval).
    // true = SLOW also fires when the underlying moved more than
    // slow_compute_move_threshold since the last SLOW (more responsive vol
    // refits in moving markets; the interval stays as the backstop).
    bool   slow_compute_underlying_driven = false;
    double slow_compute_move_threshold    = 0.0;   // underlying move fraction (0=off)
    double trade_shock_interval    = 60.0;
    double panic_blackout_interval = 300.0;

    // risk premia (commented in original; defaults 0)
    double risk_prem_opt = 0.0;
    // v3 (2026-11-25): separate vega risk tolerance — normalizes
    // vega_risk_norm to ±1 at max_vega. 0 = legacy fallback (risk_prem_opt × 100).
    double risk_prem_vega = 0.0;

    // v3 L3 secondary risk shift (original quantbox quadratic form, revived):
    //   s = −sign(pgn) · distort · pgn², clamp ±max;  adj += s × greek_leg.
    // Price units (元). 0 distort = off (previous behavior: channel dead).
    double risk_shift_distort_delta = 0.0;
    double risk_shift_max_delta     = 0.0;
    double risk_shift_distort_vega  = 0.0;
    double risk_shift_max_vega      = 0.0;

    // B12 numeric contract (deprecated migration): s_vol =
    // −sign(pgn)·distort_vol·pgn², then adj = s_vol × vega_leg, where vega_leg
    // is yuan per 1 vol percentage point. Therefore 0.005 means 0.005 vol
    // points, NOT a 0.005 sigma fraction; no implicit 100× conversion. A unit
    // migration would be a separate pricing behavior change, not key cleanup.
    // Complete positive pairs take precedence over the legacy price keys.
    double risk_shift_distort_vega_vol = 0.0;
    double risk_shift_max_vega_vol     = 0.0;

    // v3 soft-limit size shrink: the quote side that worsens a risk dimension
    // shrinks linearly from shrinkStart (0.8) to zero at 1.0 (directional
    // suppression at the quote layer). 1.0 = disabled (previous behavior).
    double risk_shrink_start = 1.0;

    // v3-P1 (borrow plan): minimum best-bid/ask size required to quote at all
    // (anti fishing on razor-thin books). 0 = disabled (previous behavior).
    double min_market_depth_qty = 0.0;

    // close
    bool    enable_auto_close = false;
    int32_t close_pos_thresh = 1;

    // hedge ratios
    double hedge_ratio_delta = 0.0;
    double hedge_ratio_vega  = 0.0;
    double lambda_vega_decay = 0.0;
    double lambda_vega_wing  = 0.0;

    int32_t trace_level = 0;

    // GVV curve blend weight (0=use fitted curve only, 1=use GVV parametric only)
    // P1 (2026-11-19/20): quantbox production semantics — default 0.0 =
    // price on curve2 (LinearVolCurve, the interpolation baseline);
    // GVV (curve1) is an OPTIONAL smoothing layer, raised per-expiry via
    // m_prop_gvv_weight by the operator (OptionPricer2.cc:660-664; fit
    // not-ready forces 0). Earlier 1.0 experiment measured WORSE on the
    // out-of-band metric (23% vs 37%) since interpolation has zero residual
    // at the fit points while GVV trades point-residual for smoothness.
    // NOTE: initValuesCompute pushes this value to OP2::setGvvWeight EVERY
    // pass — OP2's own default is irrelevant once COP is wired.
    double volcurve_weight = 0.0;

    /// B4: cross-expiry risk term switch (delta_risk2/vega_risk2 covariance
    /// correction). Default ON matches the post-P0-D behavior; set false to
    /// roll back to per-expiry-only risk for A/B comparison.
    bool use_cross_expiry_corr = true;
};
using CompositeOptionPricerConfigPtr = std::shared_ptr<CompositeOptionPricerConfig>;

// ----------------------------------------------------------------------------
// CompositeOptionPricer
// ----------------------------------------------------------------------------
class CompositeOptionPricer
    : public IStrategyPricer
    , public IExpiryParamsSink
    , public IPanicLatchControl
{
public:
    struct bo_data
    {
        double bid = 0;
        double ask = 0;
        double qbid = 0;
        double qask = 0;
        double qbid_tick_size = 0;
        double qask_tick_size = 0;
    };

public:
    CompositeOptionPricer(const CompositeOptionPricerConfig& c,
                          OptionGrid* grid,
                          OptionRisk* risk);
    virtual ~CompositeOptionPricer();

    const OptionPricer2Ptr& getBlackPricer() { return m_spOptionPricer2; }
    void setBlackPricer(const OptionPricer2Ptr& p) { m_spOptionPricer2 = p; }

    // Set expiry risk config (called by strategy to enable quoting)
    void enableExpiry(uint32_t exp, double deltaMin = 0.0, double deltaMax = 1.0);
    /// Phase A (2026-12-10): value-object batch push — replaces the 8-call
    /// per-expiry setter sequence in pushExpiryHotAware.  createIfMissing=true
    /// mirrors enableExpiry(exp, dMin, dMax); false mirrors the find-only
    /// setters (setDeltaBand / setExpirySpread / ...).
    void applyExpiryParams(uint32_t exp, const ExpiryParams& p, bool createIfMissing) override;
    /// Phase A: value-object batch push for global hot params (replaces the
    /// ~12 global setters in applyHotParams).  Alpha weights applied only
    /// when hasLegacyAlphaWeights is set (legacy mode guard stays caller-side).
    void applyHotParams(const CompositeHotParams& p) override;
    void setMaxPosQty(uint32_t exp, int32_t maxQsize, int32_t maxPosStk, int32_t maxPosOpt,
                      int32_t maxPosFut);
    /// 2026-11-27: per-expiry minimum quote size (market-making obligation floor).
    void setMinQuoteQty(uint32_t exp, int32_t qty);
    void setExpiryCloseParams(uint32_t exp, bool autoClose, int32_t closeThresh);

    // --- IOptionPricer ---
    virtual IVolCurvePtr getVolCurve(uint32_t exp) const override;
    virtual IVolCurvePtr getVolCurve2(uint32_t exp) const override;
    virtual double getVol(uint32_t expiry, strike_t strike) const;
    virtual IVolCurvePtr getFwdCurve(uint32_t exp) const override;
    virtual double getATMForward(uint32_t exp) const override;
    virtual double getMaturity(uint32_t exp) const override;
    virtual void   setATMVol(uint32_t exp, double atmvol) override;
    virtual double getATMVol(uint32_t exp) const override;
    /// 2026-12-09: forward to the inner OptionPricer2's LIVE atm vol spread
    /// (updateAtmVolSprd, ported from source OptionPricer.cc) — without this
    /// override the IOptionPricer default (return 0) swallowed the value and
    /// the BOARD sprd column showed nothing.
    virtual double getATMVolSprd(uint32_t exp) const override;

    virtual void setReprice(bool bReprice) override { m_bReprice = bReprice; }

    virtual bool computeValues(OptionGrid* grid) override;
    virtual bool computeImpliedValues(OptionGrid* grid) override;

    virtual bool initValuesCompute(OptionGrid* grid) override;
    virtual void computeValue(OptionData* option) override;
    void decayGreeks(OptionData* option);
    virtual void computeOurMarkets(OptionData* option, StrikeData* sdata);
    void         computeOurMarketsFuture(ExpiryData* ed);
    virtual void finalizeCompute(OptionGrid* grid) override;

    virtual bool isPanicked() const override;
    /// 12-07 manual resume (hotcmd 3): clear the session-long PnlLimit latch
    /// and the panic blackout timer so the operator resume sticks.  See
    /// CompositeOptionPricer.cpp for the observed failure loop.
    void clearPanicLatch() override;
    virtual void setTraceLevel(int32_t i) override { m_traceLevel = i; }
    virtual int32_t getTraceLevel() const override { return m_traceLevel; }

    void setDeltaRange(uint32_t exp, double rng_min, double rng_max);
    void setInstrumentLastBuy(const std::string& instr, const OrderStubPtr& order) { m_instrument_lastbuy[instr] = order; }
    void setInstrumentLastSell(const std::string& instr, const OrderStubPtr& order) { m_instrument_lastsell[instr] = order; }

    void resetLastComputeTime();

    /// Per-option market freshness used before generating a desired quote.
    /// Timeout 0 disables the check (unit tests / backtests without receive ts).
    void setMarketTime(uint64_t nowMs, uint64_t staleTimeoutMs) override {
        m_marketNowMs = nowMs;
        m_marketStaleTimeoutMs = staleTimeoutMs;
    }

    /// Hot-update the Composite MM alpha weights (worker thread only).
    /// LEGACY MODE ONLY: with alpha.mode != legacy the strategy must not call
    /// this — fallback weights and signal weights are two disjoint config
    /// surfaces, and hot-applying the former in signals mode silently
    /// resurrects the hardcoded alpha (the 12-04 incident's config trap).
    void setAlphaWeights(double vegaflow, double frontfut_skew, double deltaflow,
                         double atmsig, double rollema);

    // ---- Explicit alpha architecture (Signals/AlphaMode.h) -----------------
    /// Effective mode: the forced-off latch wins, then the resolved config.
    AlphaMode effectiveAlphaMode() const override;
    /// Init-time degrade path: a failed/enabled-but-uncreatable signal forces
    /// alpha OFF (never a silent fallback to legacy).
    void forceAlphaOff() override { m_alphaForcedOff = true; }
    /// Per-channel backstop caps, price units (0 = disabled). Init-time only.
    void setAlphaCaps(double vegaPx, double deltaPx, double totalPx) {
        m_config.alpha_cap_vega_price = vegaPx;
        m_config.alpha_cap_delta_price = deltaPx;
        m_config.alpha_cap_total_price = totalPx;
    }
    /// Symmetric clamp helper (sign-preserving; cap<=0 -> pass-through).
    static double clampChannel(double x, double cap);
    /// Audit/test hook: run the alpha pass alone without the quote pipeline.
    void computeAlphaOnly(OptionData* option) {
        updateSignalContext();
        refreshAlphaSignalCache();
        alpha_adjustment(option);
    }

    /// N3 (2026-12-12): per-signal contribution statistics, aggregated over
    /// ALL contracts and flushed on the STRATEGY EVENT clock (m_time).
    /// The per-code AlphaDiag line is throttled on the wall clock
    /// (m_marketNowMs): a compressed backtest runs 4 sim days in ~80s of wall
    /// time, so it yields a single all-zero sample per code and cannot be used
    /// to attribute or calibrate signals.  These counters are event-time
    /// driven and survive that compression.
    struct AlphaSigStat {
        uint64_t evals = 0;
        uint64_t nonzero = 0;
        double sumAbsV = 0.0, maxAbsV = 0.0;    // vega channel (vol points)
        double sumAbsD = 0.0, maxAbsD = 0.0;    // delta channel (underlying px)
        double sumAbsPx = 0.0, maxAbsPx = 0.0;  // price contribution after greeks
    };
    const std::map<std::string, AlphaSigStat>& alphaSignalStats() const { return m_alphaSigStats; }
    /// Flush interval on the event clock (seconds; <=0 disables flushing).
    void setAlphaStatsIntervalSec(double v) { m_alphaStatsIntervalSec = v; }
    /// N2-A: enable/disable the load-time scope canary.  Tests disable it to
    /// keep exact per-batch evaluation counts; production leaves it on.
    void setScopeCanaryEnabled(bool b) { m_scopeCanaryEnabled = b; }

    /// Audit 11-23: quoting-parameter hot setters (SETPARAM whitelist;
    /// quantbox GUI parity — these were config-init-only until now).  All
    /// three are consumed at quote/fill time from m_config / this member,
    /// and applyHotParams runs on the worker thread, so a runtime write
    /// takes effect from the next quote refresh.
    void setStickyBase(double v) { m_config.sticky_base = v; }
    void setImproveRetreatRatio(double v) { m_config.improve_retreat_ratio = v; }
    void setTradeShockTicks(int32_t v) { m_prop_trade_shock_ticks = v; }

    /// v3 risk-shift hot setters (SETPARAM whitelist; all consumed from
    /// m_config on the next quote refresh).
    void setRiskShiftDistortDelta(double v) { m_config.risk_shift_distort_delta = v; }
    void setRiskShiftMaxDelta(double v)     { m_config.risk_shift_max_delta = v; }
    void setRiskShiftDistortVega(double v)  { m_config.risk_shift_distort_vega = v; }
    void setRiskShiftMaxVega(double v)      { m_config.risk_shift_max_vega = v; }
    void setRiskShrinkStart(double v)       { m_config.risk_shrink_start = v; }
    /// 2026-11-25 follow-up: vol-space vega shift (preferred over price keys).
    void setRiskShiftDistortVegaVol(double v) { m_config.risk_shift_distort_vega_vol = v; }
    void setRiskShiftMaxVegaVol(double v)     { m_config.risk_shift_max_vega_vol = v; }
    /// Effective risk tolerances (mirrors setupRiskTolerances incl. fallbacks).
    double riskTolDelta() const override;
    double riskTolVega() const;
    /// Current sticky band downweight (1 = full sticky).
    double stickyScale() const { return m_stickyScale; }

    // time (replaces ClockMonitor)
    double getTime() const { return m_time; }
    void setTime(double t) override {
        m_time = t;
        if (m_spOptionPricer2)
            m_spOptionPricer2->setTime(t);  // 同步给 OptionPricer2
    }

public:
    /// Read-only effective config view (parity with OptionPricer2::config();
    /// used by hot-param equivalence tests & diagnostics).
    const CompositeOptionPricerConfig& config() const { return m_config; }

private:
    void setupActiveExpiries();
    void setupRiskTolerances();

    void setPanic();
    void onPanic();   // original took const signals::ISignal&; signal removed

    bool updateDistortValues(OptionData* option);
    bool updateDistortValuesFuture(ExpiryData* ed);
    bool updateTheoreticalValuesFuture(ExpiryData* ed);

    void __computeBidAndAskFuture(double& bid, double& bid_tick_size, double& ask, double& ask_tick_size
        , double mid, double bid_spread, double ask_spread
        , const PriceSize& ourmkt_bid, const PriceSize& ourmkt_ask
        , double tick_size = 1.0);
    void __computeBidAndAsk(bo_data* out
        , double mid, double quote_center, double half_spread
        , const PriceSize& ourmkt_bid, const PriceSize& ourmkt_ask
        , OptionData* od);

    class ExpiryRiskConfig;
    // (updateOurMarketSide/…Future removed 2026-11-25: dead code — no call
    // sites; the live quoting path is computeOurMarkets' direct block.)

    void clearLastTrades(const std::string& instr);

    void updateRiskShiftsDelta(OptionGrid* grid);
    void updateRiskShiftsVega(OptionGrid* grid);
    void updateStickyScale(OptionGrid* grid);

    void alpha_adjustment(OptionData* option);
    void risk_adjustment(OptionData* option);
    double risk_adjustment_future(const ExpiryData* ed);

    // Batch-level alpha signal cache + health gate (signal audit 2026-12-12).
    // Global signals are evaluated once per batch; PerExpiry signals once per
    // expiry — eliminating the O(contracts × signals) virtual-call / sqrt
    // repetition in the SLOW strike loop.
    struct AlphaEvalSlot {
        IAlphaSignal::Ptr sig;
        SignalScope scope = SignalScope::PerOption;
        double weight = 0.0;
        double vegaAdj = 0.0;
        double deltaAdj = 0.0;
        bool active = false;
    };
    void rebuildAlphaSlots();
    void updateSignalContext();
    void refreshAlphaSignalCache();
    void flushAlphaSigStats();
    bool evalSignalChecked(IAlphaSignal& sig, const OptionData* od,
                           double& vOut, double& dOut);
    /// N2-A (2026-12-12, §8.2.3): differential scope canary — a Global-declared
    /// signal must return identical output for any two contracts, a PerExpiry
    /// signal for any two contracts of the SAME expiry.  A violation is
    /// demoted to PerOption (correctness preserved, only the cache is lost).
    /// Probes use REAL contracts, never nullptr, so the canary itself cannot
    /// crash on the very contract violation it is looking for.
    void runScopeCanary();
    /// N3' (2026-12-12, §8.2.4): fault accounting de-duplicated per batch — a
    /// signal is counted at most once per refresh cycle, so a PerOption signal
    /// evaluated on N contracts cannot trip the breaker inside one batch
    /// while a Global signal needs 3 batches.
    bool noteSignalFaultOnce(std::map<std::string, bool>& noted, ISignal& sig) const;
    /// N4 (2026-12-12, §8.2.5): validate + clamp a risk-signal widen factor.
    /// Non-finite -> fault + conservative widen at the cap (never fail open).
    /// const: the per-code path (getRiskWidenFactorByCode) is a const query,
    /// so the health bookkeeping must not require a non-const pricer.
    double sanitizeRiskWiden(IRiskSignal& sig, double f) const;

    void onFill(const OrderStubPtr& order, double fill_px, uint32_t fill_qty);

    // Public access for strategy to trigger onFill from on_trade callback
public:
    void triggerOnFill(const OrderStubPtr& order, double fill_px, uint32_t fill_qty) override {
        onFill(order, fill_px, fill_qty);
    }

    // Fit interval config (fit triggered by OptionPricer2::triggerDoFit)
    void setFitInterval(double seconds) { m_fitInterval = seconds; }
    /// P1 batch-3.2: per-expiry spread multiplier from the intensity estimator.
    void setIntensityMultiplier(uint32_t exp, double m) override { m_intensityMul[exp] = m; }

    /// P1 follow-up: per-expiry GVV blend override (expiries[].volcurve_weight).
    /// Falls back to config().volcurve_weight for expiries not listed.
    /// Audit 11-22 (round 3): re-push immediately so a hot write takes
    /// effect without waiting for a re-init.
    void setGvvWeightPerExpiry(uint32_t exp, double w) override {
        m_gvvWeightOverride[exp] = w;
        if (m_spOptionPricer2) m_spOptionPricer2->setGvvWeight(exp, w);
    }

    /// Audit 11-22 (round 3): hot-adjustable GLOBAL GVV blend weight
    /// (UI SETPARAM "volcurve_weight"; quantbox GUI 的 gvv_weight 旋钮).
    /// 0 = secondary curve, 1 = fitted main curve.  Per-expiry overrides
    /// (setGvvWeightPerExpiry) still win for their month.
    void setGvvWeightDefault(double w) {
        m_config.volcurve_weight = w;
        pushGvvWeights();
    }

    /// Effective per-expiry blend weight (override wins over the default).
    double gvvWeight(uint32_t exp) const {
        auto ovr = m_gvvWeightOverride.find(exp);
        return ovr != m_gvvWeightOverride.end() ? ovr->second
                                                : config().volcurve_weight;
    }

    /// P1 follow-up: runtime per-expiry quoting switch (hot command
    /// EXPIRYENABLE).  enable=false zeroes every quote size for the expiry
    /// (updateOurMarketSide's valid check), which stages cancels for the
    /// live quotes on the next refresh — the on/off counterpart of
    /// enableExpiry without touching its configured parameters.
    void setExpiryEnabled(uint32_t exp, bool enable) override {
        auto it = m_mapExpiryRiskConfig.find(exp);
        if (it != m_mapExpiryRiskConfig.end())
            it->second.enable = enable;
    }

    /// P1 batch-5.2: per-expiry greek targets (expiries[].targ_delta/targ_vega).
    /// Feeds the risk-shift normalization (m_prop_exp_{delta,vega_tw}_targets)
    /// — both maps existed but had no config wiring before this.
    void setExpiryTargets(uint32_t exp, double targDelta, double targVegaTW) {
        m_prop_exp_delta_targets[exp] = targDelta;
        m_prop_exp_vega_tw_targets[exp] = targVegaTW;
    }

    /// Audit 11-23: per-expiry spread hot setter (SETPARAM keys
    /// sprd_fwd:<exp> / sprd_atmvol:<exp> / sprd_corr:<exp> — quantbox
    /// sprd_* GUI parity).  Consumed per quote by __getForwardSpread /
    /// __getAtmvolSpread and the correlation premium term (:722).
    void setExpirySpread(uint32_t exp, double sprdFwd, double sprdAtmvol, double sprdCorr) {
        auto it = m_mapExpiryRiskConfig.find(exp);
        if (it != m_mapExpiryRiskConfig.end()) {
            it->second.sprd_fwd = sprdFwd;
            it->second.sprd_atmvol = sprdAtmvol;
            it->second.sprd_corr = sprdCorr;
        }
    }

    /// Batch 2 (hot-params-alignment-plan §A/P0-1): narrow hot-push setters.
    /// Find-only (never create an erc entry — creation belongs to
    /// enableExpiry / the pricer lazy-init); setDeltaBand deliberately does
    /// NOT touch sprd_* (the old enableExpiry reuse clobbered them).
    void setDeltaBand(uint32_t exp, double deltaMin, double deltaMax) {
        auto it = m_mapExpiryRiskConfig.find(exp);
        if (it != m_mapExpiryRiskConfig.end()) {
            it->second.delta_min = deltaMin;
            it->second.delta_max = deltaMax;
        }
    }
    void setSprdFut(uint32_t exp, double sprdFut) {
        auto it = m_mapExpiryRiskConfig.find(exp);
        if (it != m_mapExpiryRiskConfig.end())
            it->second.sprd_fut = sprdFut;
    }

    /// Batch 2: read-back of an expiry's effective risk config (diagnostics
    /// + regression tests for the hot-push paths).  nullptr = no entry.
    const ExpiryRiskConfig* findExpiryRiskConfig(uint32_t exp) const {
        auto it = m_mapExpiryRiskConfig.find(exp);
        return it != m_mapExpiryRiskConfig.end() ? &it->second : nullptr;
    }

    // Signal management
    void setAlphaSignals(std::vector<IAlphaSignal::Ptr> sigs) override;
    void setRiskSignals(std::vector<IRiskSignal::Ptr> sigs) override { m_riskSignals = std::move(sigs); }
    const std::vector<IAlphaSignal::Ptr>& getAlphaSignals() const override { return m_alphaSignals; }
    const std::vector<IRiskSignal::Ptr>& getRiskSignals() const override { return m_riskSignals; }
    double getRiskWidenFactor() const { return m_riskWidenFactor; }
    double getRiskWidenFactorByCode(const std::string& code) const;
    void checkRiskSignals();

private:
    void onFitCompleted(const PeriodicCurveFitter& fitter);

    void computeValues_FAST(OptionGrid* grid);
    void computeValues_SLOW(OptionGrid* grid);
    void continueComputeValues_SLOW();

    virtual void onAddOption(const OptionDataPtr& od) override;

    static bool __compute_interesting(
        side_t s, double new_px, double mkt_px
        , double interesting_cutoff
        , const CompositeOptionPricerConfig& config);
    static double __compute_teenie_price(
        side_t dir, double our_px, double mkt_px, double tick_size);

private:
    double __apply_sticky_params(
        side_t s, const PriceSize& our_q, double new_px, double tick_size);
    double __getOptionCosts(OptionData* option, double mid);
    double __getFutureMarkup(uint32_t exp, double mid);
    double __getForwardSpread(uint32_t exp);
    double __getFutureSpread(uint32_t exp);
    double __getAtmvolSpread(uint32_t exp);
    void   __setShouldComputeRiskShiftsVega(bool b) { m_bShouldComputeRiskShiftsVega = b; }
    int32_t __computeQuoteSize(const ExpiryRiskConfig& erc
        , side_t side, double mid, double px
        , int32_t opt_pos, int32_t stk_pos, double delta
        , double deltaSign, double pgnDelta, double pgnVega);
    double __computeEffectiveDelta(uint32_t exp0);

private:
    CompositeOptionPricerConfig m_config;
    OptionGrid*   m_grid = nullptr;
    OptionRisk*   m_spPositionRisk = nullptr;
    OptionGreeksCPtr m_spPositionGreeks;
    OptionPricer2Ptr m_spOptionPricer2;

    bool m_bReprice = true;
    // Fit interval (fit triggered by OptionPricer2::triggerDoFit, not COP)
    double m_fitInterval = 60.0;  // seconds (default 1 min, matching quantbox)
    double m_refPrice = 0;
    double m_tvLastCompute = 0;
    double m_tvLastSlowCompute = 0;
    double m_lastSlowRefPrice = 0;   // underlying price at the last SLOW compute
    double m_time = 0;
    uint64_t m_marketNowMs = 0;
    uint64_t m_marketStaleTimeoutMs = 0;
    // v3: sticky band downweight under risk pressure (QuoteRiskHelpers::stickyScaleFor).
    // Recomputed each updateRiskShifts pass; 1.0 when risk-shift features off.
    double m_stickyScale = 1.0;
    int32_t m_traceLevel = 0;

    UnderlyingTradingDataPtr m_frontUnderlier;
    double m_frontfut = 0;
    double m_frontfwd = 0;
    double m_frontatmv = 0;
    EMAFilter m_ema_roll_front_fut;
    EMAFilter m_ema_vegaflow;
    EMAFilter m_ema_frontatmv;
    EMAFilter m_ema_frontfut;
    EMAFilter m_ema_deltaflow;

    std::set<uint32_t> m_active_expiries;

    struct ToleranceParams {
        double risk_tol = 0;
    };
    std::map<GreekType, ToleranceParams> m_tolerance_params;
    std::map<uint32_t, double> m_prop_exp_delta_targets;
    std::map<uint32_t, double> m_prop_exp_vega_tw_targets;

    std::map<std::string, OrderStubPtr> m_instrument_lastbuy;
    std::map<std::string, OrderStubPtr> m_instrument_lastsell;
    int32_t m_prop_trade_shock_ticks = 1;

    int32_t m_numcxl = 0, m_numrej = 0, m_numpos = 0, m_numfil = 0;
    std::map<uint32_t, int32_t> m_exp_numcxl, m_exp_numrej, m_exp_numpos, m_exp_numfil;
    int32_t m_prop_numcxl = 0, m_prop_numrej = 0, m_prop_numpos = 0, m_prop_numfil = 0;

    double m_prop_pfdelta = 0;
    double m_prop_pfgamma = 0;
    int32_t m_prop_pfvega = 0;
    double m_prop_vegaflow = 0;
    double m_prop_frontatmv_flow = 0;
    double m_prop_frontfut_skew = 0;
    double m_prop_deltaflow = 0;
    double m_prop_rollema = 0;

    double m_prop_hedge_ratio_delta = 0;
    double m_prop_hedge_ratio_vega = 0;
    double m_prop_lambda_vega_decay = 0;
    double m_prop_lambda_vega_wing = 0;
    int32_t m_prop_close_pos_thresh = 1;
    uint32_t m_prop_primary_exp = 0;

    bool m_bShouldComputeRiskShiftsVega = true;

    mutable std::optional<double> m_tvPanicSignalTriggerTime;
    // v4: escalating panic blackout (starts at panic_blackout_interval, doubles
    // on re-arm within the blackout, cap 1800s). mutable: reset in isPanicked.
    mutable double m_panicBlackoutSec = 0;
    // 2026-12-15: rate-limit panic re-arm warnings (log each escalation step,
    // then at most one heartbeat per 60s once the 1800s cap is reached).
    double m_lastPanicRearmLogSec = -1e12;

    class ExpiryRiskConfig
    {
    public:
        void init(uint32_t exp, const CompositeOptionPricerConfig& config, bool bEnable);

        bool    enable = false;
        bool    enable_auto_close = false;
        int32_t close_pos_thresh = 0;
        double  delta_min = 0;
        double  delta_max = 0;

        int32_t max_pos_fut = 0;
        int32_t max_pos_stk = 0;
        int32_t max_pos_opt = 0;
        int32_t max_qsize = 0;
        /// 2026-11-27 (market-making obligation): minimum quote size per side.
        /// The worsening side is expressed by PRICE (continuous risk shift),
        /// never by dropping below this floor — only position-limit
        /// exhaustion or Panic may quote less (both obligation-exempt).
        int32_t min_quote_qty = 1;

        int32_t numcxl = 0, numrej = 0, numpos = 0, numfil = 0;

        double  sprd_fut = 0;
        double  sprd_fwd = 0;
        double  sprd_atmvol = 0;
        double  sprd_corr = 0;
    };
    std::unordered_map<uint32_t, ExpiryRiskConfig> m_mapExpiryRiskConfig;

    class CVExpiryContext
    {
    public:
        double pos_delta = 0;
        double pos_vega = 0;
        double expire_frac = 0;
        double delta_eff = 0;
        double primary_future_spread = 0;
    };
    class CVContext
    {
    public:
        std::map<uint32_t, CVExpiryContext> exp_cxt;
    } m_cvContext;
    CVContext& cvcxt() { return m_cvContext; }

    // ExpiryDataPub (display properties stripped to plain values)
    struct ExpiryDataPub {
        int32_t delta = 0;
        int32_t delta_eff = 0;
        int32_t vega_tw = 0;
        int32_t numcxl = 0, numrej = 0, numpos = 0, numfil = 0;
    };
    std::map<uint32_t, ExpiryDataPub> m_prop_edpub;
    std::map<uint32_t, double> m_intensityMul;   // P1 batch-3.2
    std::map<std::string, double> m_spreadDiagLast;  // 12-03 SpreadDiag rate-limit per code
    std::map<std::string, double> m_shiftClampLast;  // ②b shift-clamp log rate-limit per code
    std::map<std::string, double> m_alphaDiagLast;   // E1 per-signal price-contribution diagnostics
    std::map<std::string, double> m_quoteInputLast;  // E1 invalid-input guard diagnostics
    std::map<std::string, double> m_quoteCrossLast;  // E1 final crossed-quote guard diagnostics
    std::map<uint32_t, double> m_gvvWeightOverride;   // P1 follow-up per-expiry GVV

    /// Alpha architecture: init-time forced-off latch (failed signal load).
    bool m_alphaForcedOff = false;

    /// Audit 11-22 (round 3): re-push the effective blend weight to the
    /// black pricer for every active expiry (override wins over default).
    void pushGvvWeights() {
        if (!m_spOptionPricer2) return;
        for (uint32_t exp : m_active_expiries)
            m_spOptionPricer2->setGvvWeight(exp, gvvWeight(exp));
    }

    // Signals
    std::vector<IAlphaSignal::Ptr> m_alphaSignals;
    std::vector<IRiskSignal::Ptr>  m_riskSignals;
    SignalContext m_signalCtx;
    std::vector<AlphaEvalSlot> m_alphaEvalSlots;
    std::unordered_map<uint32_t, std::vector<std::pair<double, double>>> m_expiryAlphaCache;
    bool m_alphaCacheValid = false;
    std::map<std::string, AlphaSigStat> m_alphaSigStats;
    double m_alphaStatsIntervalSec = 300.0;
    double m_alphaStatsLastFlushSec = -1e9;
    double m_riskWidenFactor = 1.0;
    std::map<std::string, bool> m_alphaFaultNoted;   // N3' per-batch dedup
    mutable std::map<std::string, bool> m_riskFaultNoted;  // N4 per-batch dedup
    bool m_scopeCanaryPending = false;               // N2-A: run once per load
    bool m_scopeCanaryEnabled = true;
};
using CompositeOptionPricerPtr = std::shared_ptr<CompositeOptionPricer>;

} // namespace wt_option
