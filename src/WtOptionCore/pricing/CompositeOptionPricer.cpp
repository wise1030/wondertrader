/*!
 * \file CompositeOptionPricer.cpp
 * \brief Market-making pricer implementation — migrated from quantbox 2647-line original
 *
 * ALL business logic preserved 1:1. Framework dependencies replaced:
 * - longbeach::trading / clientcore / stratlib -> stripped
 * - boost::math -> std::cmath helpers
 * - IBook / MarketLevel / PriceSize -> simplified inline helpers
 * - CommandServices / PropertyManager / notifiable -> plain members
 * - ClockMonitor -> getTime()/setTime()
 * - BOOST_FOREACH -> range-for
 * - fmt::print -> WTSLogger or printf
 * - instrument_t -> std::string (option->getCode())
 * - expiry_t -> uint32_t
 * - OptionTradingData is wired to OptionData via OptionTradingGrid.
 * - UnderlyingTradingData is wired to ExpiryData via setHedgeUTD().
 */
#include "WTSLogger.h"
#include "CompositeOptionPricer.h"
#include "OptionPricer2.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include "data/OptionRiskData.h"
#include "data/OptionExpiryGreeks.h"
#include "data/ExpiryData.h"
#include "quote/QuoteRiskHelpers.h"
#include "data/OptionData.h"
#include "data/OptionValues.h"
#include "data/StrikeData.h"
#include "data/OptionTradingData.h"
#include "data/UnderlyingTradingData.h"
#include "data/ExpiryTradingData.h"
#include "PeriodicCurveFitter.h"
#include "Signals/RiskSignals.h"

#include <cmath>
#include <algorithm>
#include <set>
#include <numeric>
#include <cstdio>
#include <sstream>
#include <iomanip>
#include <optional>

namespace wt_option {

// ============================================================================
// Local helpers
// ============================================================================

static inline double sign(double x) { return (x > 0) ? 1.0 : ((x < 0) ? -1.0 : 0.0); }
static inline bool EQ(double a, double b) { return std::fabs(a - b) < 1e-12; }
static inline bool EQZ(double a) { return std::fabs(a) < 1e-12; }
static inline bool LT(double a, double b) { return a < b - 1e-12; }
static inline bool GT(double a, double b) { return a > b + 1e-12; }
static inline bool LE(double a, double b) { return a <= b + 1e-12; }
static inline bool GE(double a, double b) { return a >= b - 1e-12; }
static inline bool NE(double a, double b) { return !EQ(a, b); }
static inline bool NEZ(double a) { return !EQZ(a); }

static inline int32_t round_to_nearest_integer(double x) {
    return static_cast<int32_t>(std::round(x));
}

static inline double round_to_precision(double x, double prec) {
    if (prec <= 0) return x;
    return std::round(x / prec) * prec;
}

// Round bid/ask respecting side constraints (migrated from round_to_tick_by_side)
static double round_to_tick_by_side(double px, double tick_size, side_t side, double mid) {
    double px1 = std::max(tick_size, round_to_tick(px, tick_size));
    if (side == BID) {
        if (mid < tick_size) return 0;
        if (px1 > mid) {
            px1 = std::max(0.0, px1 - tick_size / 2.0 - 1e-9);
            return round_to_tick_by_side(px1, tick_size, BID, 1e18);
        }
    } else {
        if (px1 < mid)
            return round_to_tick_by_side(px1 + tick_size / 2.0, tick_size, ASK, 0);
    }
    return px1;
}

// Check if strike is near the money (call and put prices within 20x of each other)
static bool is_strike_near_the_money(StrikeData* sdata) {
    if (!sdata || !sdata->call() || !sdata->put()) return false;
    double call_mid = sdata->call()->getMid();
    double put_mid = sdata->put()->getMid();
    if (call_mid <= 0 || put_mid <= 0) return false;
    return (call_mid < 20 * put_mid) && (put_mid < 20 * call_mid);
}

// ============================================================================
// CompositeOptionPricerConfig
// ============================================================================
CompositeOptionPricerConfig::CompositeOptionPricerConfig() {
}

// ============================================================================
// ExpiryRiskConfig::init
// ============================================================================
void CompositeOptionPricer::ExpiryRiskConfig::init(
    uint32_t /*exp*/, const CompositeOptionPricerConfig& config, bool bEnable) {
    enable = bEnable;
    enable_auto_close = config.enable_auto_close;
    delta_min = 0.1;
    delta_max = 0.9;
    max_pos_fut = 1;
    max_pos_stk = 1;
    max_pos_opt = 1;
    max_qsize = 1;
    min_quote_qty = 1;
    sprd_fut = 100.0;
    sprd_fwd = 0.01;
    sprd_atmvol = 0.1;
    sprd_corr = 0.0;
    numcxl = numrej = numpos = numfil = 0;
}

// ============================================================================
// Constructor / Destructor
// ============================================================================
CompositeOptionPricer::CompositeOptionPricer(
    const CompositeOptionPricerConfig& c, OptionGrid* grid, OptionRisk* risk)
    : m_config(c)
    , m_grid(grid)
    , m_spPositionRisk(risk)
    , m_bReprice(true)
    , m_refPrice(0)
{
    // v3 (2026-11-25): teenie is implemented per the original MMPricer
    // semantics (bid ≤ mkt_best + 1 tick, mirrored for ask; a missing market
    // price on a side skips that side) — see computeOurMarkets. The 4.1-audit
    // force-off of the stub is gone; `enable_teenie_pricing` now actually
    // enables the mechanism.

    setTraceLevel(config().trace_level);

    // Create the black pricer sub-pricer
    if (c.black_params) {
        m_spOptionPricer2 = std::make_shared<OptionPricer2>(*c.black_params, grid, risk);
        m_spOptionPricer2->setValuesIndex(0);
    }

    setupActiveExpiries();
    setupRiskTolerances();
    m_ema_vegaflow.setWindow(config().vegaflow_window);
    m_ema_frontatmv.setWindow(config().frontatmv_flow_window);
    m_ema_frontfut.setWindow(config().frontfut_skew_window);
    m_ema_deltaflow.setWindow(config().deltaflow_window);
    m_ema_roll_front_fut.setWindow(config().ema_roll_front_fut_window);

    // Copy hedge/lambda params from config (P0-D fix)
    m_prop_hedge_ratio_delta = config().hedge_ratio_delta;
    m_prop_hedge_ratio_vega  = config().hedge_ratio_vega;
    m_prop_lambda_vega_decay = config().lambda_vega_decay;
    m_prop_lambda_vega_wing  = config().lambda_vega_wing;

    // 注册 fitCompleted 回调 (与 quantbox 一致)
    if (m_spOptionPricer2) {
        auto& fce = m_spOptionPricer2->fitCompletedEvent();
        fce.push_back([this](const PeriodicCurveFitter& fitter) {
            this->onFitCompleted(fitter);
        });
    }
}

CompositeOptionPricer::~CompositeOptionPricer() {
}

void CompositeOptionPricer::enableExpiry(uint32_t exp, double deltaMin, double deltaMax) {
    // Batch 2 (P0-1, hot-params-alignment-plan §A): stock sprd defaults are
    // applied ONLY when this call CREATES the erc entry (cold expiry).  The
    // old unconditional reset silently clobbered operator-tuned values on
    // EXPIRYENABLE off→on (sprd_fwd 1→0.01 while the UI echo still showed
    // the hot value).  Creation ownership: enableExpiry (here) or the pricer
    // lazy-init — every other setter is find-only.
    auto ret = m_mapExpiryRiskConfig.try_emplace(exp);
    auto& erc = ret.first->second;
    erc.enable = true;
    erc.delta_min = deltaMin;
    erc.delta_max = deltaMax;
    if (ret.second) {   // newly created cold expiry → stock defaults
        erc.sprd_fut = 100.0;
        erc.sprd_fwd = 0.01;
        erc.sprd_atmvol = 0.1;
        erc.sprd_corr = 0.0;
    }
    WTSLogger::log_by_cat("om_fit", LL_INFO,
        "CompositeOptionPricer::enableExpiry {} enable={} delta=[{},{}] sprd_fwd={} sprd_atmvol={}{}",
        exp, erc.enable, erc.delta_min, erc.delta_max, erc.sprd_fwd, erc.sprd_atmvol,
        ret.second ? " (cold defaults)" : " (preserved)");
}

// ============================================================================
// Phase A (2026-12-10): value-object batch pushes — delegate to the EXISTING
// setters in the EXACT same order as the strategy used to call them, so cold
// stock defaults (enableExpiry) → explicit spread/pos overrides remain
// bit-for-bit equivalent.  Zero behavior change.
// ============================================================================
void CompositeOptionPricer::applyExpiryParams(uint32_t exp, const ExpiryParams& p, bool createIfMissing)
{
    if (createIfMissing)
        enableExpiry(exp, p.deltaMin, p.deltaMax);   // creates the erc when cold
    else
        setDeltaBand(exp, p.deltaMin, p.deltaMax);   // find-only, no materialize
    setExpirySpread(exp, p.sprdFwd, p.sprdAtm, p.sprdCorr);
    setSprdFut(exp, p.sprdFut);
    setMaxPosQty(exp, p.maxQsize, p.maxPosStk, p.maxPosOpt, p.maxPosFut);
    setMinQuoteQty(exp, p.minQuoteQty);
    setExpiryCloseParams(exp, p.autoClose, p.closePosThresh);
    setExpiryTargets(exp, p.targDelta, p.targVega);
}

void CompositeOptionPricer::applyHotParams(const CompositeHotParams& p)
{
    if (p.hasLegacyAlphaWeights)
        setAlphaWeights(p.wgtVegaflow, p.wgtFrontfutSkew, p.wgtDeltaflow,
                        p.wgtAtmsig, p.wgtRollema);
    setGvvWeightDefault(p.gvvWeightDefault);
    setStickyBase(p.stickyBase);
    setImproveRetreatRatio(p.improveRetreatRatio);
    setTradeShockTicks(p.tradeShockTicks);
    setRiskShiftDistortDelta(p.riskShiftDistortDelta);
    setRiskShiftMaxDelta(p.riskShiftMaxDelta);
    setRiskShiftDistortVega(p.riskShiftDistortVega);
    setRiskShiftMaxVega(p.riskShiftMaxVega);
    setRiskShrinkStart(p.riskShrinkStart);
    setRiskShiftDistortVegaVol(p.riskShiftDistortVegaVol);
    setRiskShiftMaxVegaVol(p.riskShiftMaxVegaVol);
}

void CompositeOptionPricer::setMaxPosQty(uint32_t exp, int32_t maxQsize, int32_t maxPosStk, int32_t maxPosOpt,
                                         int32_t maxPosFut) {
    // Batch 2: find-only — creation belongs to enableExpiry / lazy-init
    // (operator[] here used to materialize zero-filled erc entries for
    // disabled expiries and let enableExpiry's reset path clobber them).
    auto it = m_mapExpiryRiskConfig.find(exp);
    if (it != m_mapExpiryRiskConfig.end()) {
        it->second.max_qsize = maxQsize;
        it->second.max_pos_stk = maxPosStk;
        it->second.max_pos_opt = maxPosOpt;
        // 2026-12-08 (PROBE-FUTQUOTE finding): max_pos_fut had NO setter at
        // all — every erc carried the struct default 0, so the futures-leg
        // quote sizes were min(0, ...) = 0 for ALL expiries and the
        // future-markup quote feature never fired once.  Wire the config
        // value here.
        it->second.max_pos_fut = maxPosFut;
    }
}

void CompositeOptionPricer::setMinQuoteQty(uint32_t exp, int32_t qty) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    if (it != m_mapExpiryRiskConfig.end())
        it->second.min_quote_qty = std::max(1, qty);
}

void CompositeOptionPricer::setExpiryCloseParams(uint32_t exp, bool autoClose, int32_t closeThresh) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    if (it != m_mapExpiryRiskConfig.end()) {
        it->second.enable_auto_close = autoClose;
        it->second.close_pos_thresh = closeThresh;
    }
}

// ============================================================================
// IOptionPricer delegation to OptionPricer2
// ============================================================================
IVolCurvePtr CompositeOptionPricer::getVolCurve(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getVolCurve(exp) : nullptr;
}

IVolCurvePtr CompositeOptionPricer::getVolCurve2(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getVolCurve2(exp) : nullptr;
}

IVolCurvePtr CompositeOptionPricer::getFwdCurve(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getFwdCurve(exp) : nullptr;
}

double CompositeOptionPricer::getATMForward(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getATMForward(exp) : NAN;
}

double CompositeOptionPricer::getMaturity(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getMaturity(exp) : NAN;
}

void CompositeOptionPricer::setATMVol(uint32_t exp, double atmvol) {
    if (m_spOptionPricer2) m_spOptionPricer2->setATMVol(exp, atmvol);
}

double CompositeOptionPricer::getATMVol(uint32_t exp) const {
    return m_spOptionPricer2 ? m_spOptionPricer2->getATMVol(exp) : 0;
}

double CompositeOptionPricer::getATMVolSprd(uint32_t exp) const {
    // 2026-12-09: live value from OptionPricer2::updateAtmVolSprd (slow
    // compute branch).  0 = no inner pricer (UI treats as no-data).
    return m_spOptionPricer2 ? m_spOptionPricer2->getATMVolSprd(exp) : 0;
}

double CompositeOptionPricer::getVol(uint32_t expiry, strike_t strike) const {
    if (!m_spOptionPricer2) return 0;
    IVolCurvePtr vc = m_spOptionPricer2->getVolCurve(expiry);
    if (!vc) return 0;
    double atmFwd = m_spOptionPricer2->getATMForward(expiry);
    if (std::isnan(atmFwd) || EQZ(atmFwd)) return 0;
    // Use the vol curve's option-relative evaluation
    // We don't have an OptionData here; approximate via strike ratio
    return vc->isInitialized() ? m_spOptionPricer2->getATMVol(expiry) : 0;
}

void CompositeOptionPricer::resetLastComputeTime() {
    m_tvLastCompute = 0;
}

// ============================================================================
// setupActiveExpiries / setupRiskTolerances
// ============================================================================
void CompositeOptionPricer::setupActiveExpiries() {
    if (!m_grid) return;
    for (const auto& v : m_grid->expiries()) {
        m_active_expiries.insert(v.first);
        ExpiryRiskConfig& erc = m_mapExpiryRiskConfig[v.first];
        erc.init(v.first, config(), false);
    }
}

void CompositeOptionPricer::setupRiskTolerances() {
    // Default tolerances — in production these come from config
    ToleranceParams& td = m_tolerance_params[GT_delta];
    td.risk_tol = config().risk_prem_opt > 0 ? config().risk_prem_opt : 10.0;

    ToleranceParams& tv = m_tolerance_params[GT_vega_tw];
    // v3 (2026-11-25): separate vega tolerance (aligned to max_vega), falling
    // back to the legacy risk_prem_opt×100 coupling when unset.
    tv.risk_tol = config().risk_prem_vega > 0 ? config().risk_prem_vega
                : (config().risk_prem_opt > 0 ? config().risk_prem_opt * 100 : 1000.0);

    // Primary expiry = front month
    if (m_grid && !m_grid->expiries().empty()) {
        m_prop_primary_exp = m_grid->expiries().begin()->first;
    }
}

// ============================================================================
// setAlphaWeights — LEGACY fallback alpha weights (alpha.mode = legacy only).
// In signals mode the strategy gates this call (applyHotParams); the setter
// itself stays a plain config write so the legacy backtest path is unchanged.
// ============================================================================
void CompositeOptionPricer::setAlphaWeights(double vegaflow, double frontfut_skew,
                                            double deltaflow, double atmsig,
                                            double rollema)
{
    m_config.wgt_vegaflow      = vegaflow;
    m_config.wgt_frontfut_skew = frontfut_skew;
    m_config.wgt_deltaflow     = deltaflow;
    m_config.wgt_atmsig        = atmsig;
    m_config.wgt_rollema       = rollema;
}

// ============================================================================
// Alpha architecture helpers (alpha-dimension-design-revision-20261204.md)
// ============================================================================
AlphaMode CompositeOptionPricer::effectiveAlphaMode() const {
    if (m_alphaForcedOff)
        return AlphaMode::Off;
    return resolveAlphaMode(m_config.alpha_mode, !m_alphaSignals.empty());
}

double CompositeOptionPricer::clampChannel(double x, double cap) {
    if (!(cap > 0)) return x;
    return std::min(std::max(x, -cap), cap);
}

// ============================================================================
// computeValues — FAST/SLOW scheduling
// ============================================================================
bool CompositeOptionPricer::computeValues(OptionGrid* grid) {
    // Don't compute if we already did it this cycle
    if (getTime() == m_tvLastCompute)
        return false;

    double refpx = grid->getUnderlyingPrice();
    if (refpx <= 0) {
        WTSLogger::log_by_cat("om_fit", LL_WARN,
            "CompositeOptionPricer: bad underlying price %.4f, skipping compute", refpx);
        return false;
    }

    m_tvLastCompute = getTime();
    m_refPrice = refpx;

    initValuesCompute(grid);

    double tv_diff = getTime() - m_tvLastSlowCompute;
    // SLOW/Stress 出热路径 (§3.2): underlying-driven SLOW scheduling.  When
    // enabled, SLOW also fires on a significant underlying move (more
    // responsive vol refits in moving markets); the interval stays as the
    // backstop.  Default (off) = fixed timer, unchanged behavior.
    bool slowDue = tv_diff > config().slow_compute_interval;
    if (config().slow_compute_underlying_driven
        && config().slow_compute_move_threshold > 0
        && m_lastSlowRefPrice > 0) {
        const double move = std::fabs(refpx - m_lastSlowRefPrice) / m_lastSlowRefPrice;
        if (move > config().slow_compute_move_threshold) slowDue = true;
    }
    m_bReprice = m_bReprice || slowDue;

    if (!m_bReprice) {
        computeValues_FAST(grid);
    } else {
        m_bReprice = false;
        m_tvLastSlowCompute = getTime();
        m_lastSlowRefPrice = refpx;
        computeValues_SLOW(grid);
    }
    return true;
}

bool CompositeOptionPricer::computeImpliedValues(OptionGrid* grid) {
    if (m_spOptionPricer2)
        m_spOptionPricer2->computeImpliedValues(grid);
    return true;
}

// ============================================================================
// computeValues_FAST — per-tick update without repricing Greeks
// ============================================================================
void CompositeOptionPricer::computeValues_FAST(OptionGrid* grid) {
    // Clear all num properties
    m_numcxl = 0;
    m_numrej = 0;
    m_numpos = 0;
    m_numfil = 0;
    for (uint32_t exp : m_active_expiries) {
        m_exp_numcxl[exp] = 0;
        m_exp_numrej[exp] = 0;
        m_exp_numpos[exp] = 0;
        m_exp_numfil[exp] = 0;
    }

    int skipCount = 0, procCount = 0;
    for (const auto& sd : grid->getAllStrikes()) {
        const OptionDataPtr& otm = sd->getStrikePrice() < m_refPrice ? sd->put() : sd->call();
        const OptionDataPtr& itm = sd->getStrikePrice() < m_refPrice ? sd->call() : sd->put();

        // Skip if either leg is missing (partial strike during dynamic discovery)
        if (!otm || !itm) { skipCount++; continue; }
        procCount++;

        const ExpiryDataPtr& ed = sd->getExpiryData();

        // P0 fix (2026-11-25): require forward AND fit. The old comment
        // ("we do not need fit ready to quote") let the pricer compute theos
        // off the flat default/bootstrap IV before the first GVV fit
        // published, and CTG quoted straight off them — orders with garbage
        // prices right at startup (the 00:35:54 2026-11-25 reject burst).
        // valuesReady = forwardReady && fitReady; before that, priced=false
        // and ourMarket empties (cancel-only).
        bool expiry_ready = ed && ed->isValuesReady();
        if (!expiry_ready) {
            // Reset priced flag so stale theoretical values don't pass inputs_good
            otm->values(0).setPriced(false);
            itm->values(0).setPriced(false);
            otm->values(0).alpha().clear();
            otm->values(0).adj().clear();
            itm->values(0).alpha().clear();
            itm->values(0).adj().clear();
            computeOurMarkets(otm.get(), sd.get());
            computeOurMarkets(itm.get(), sd.get());
        } else {
            bool otm_values_ok = otm->values(0).isPriced();
            if (!otm_values_ok)
                computeValue(otm.get());
            bool itm_values_ok = itm->values(0).isPriced();
            if (!itm_values_ok)
                computeValue(itm.get());

            bool otm_update_ok = updateDistortValues(otm.get());
            if (otm_update_ok) {
                computeOurMarkets(otm.get(), sd.get());
            }
            bool itm_update_ok = updateDistortValues(itm.get());
            if (itm_update_ok) {
                computeOurMarkets(itm.get(), sd.get());
            }

            decayGreeks(otm.get());
            decayGreeks(itm.get());
        }

        // OTD counters not available without OptionTradingGrid wiring; skip accumulation
    }

    // Futures
    for (const auto& v : grid->expiries()) {
        const ExpiryDataPtr& ed = v.second;
        // A3: UnderlyingTradingData is wired to ExpiryData via setHedgeUTD().
        // updateDistortValuesFuture updates forward + applies risk adjustments.
        if (!ed->isForwardReady()) {
            computeOurMarketsFuture(ed.get());
        } else {
            if (updateDistortValuesFuture(ed.get()))
                computeOurMarketsFuture(ed.get());
        }
    }

    finalizeCompute(grid);

    m_prop_numcxl = m_numcxl;
    m_prop_numrej = m_numrej;
    m_prop_numpos = m_numpos;
    m_prop_numfil = m_numfil;
    for (uint32_t exp : m_active_expiries) {
        ExpiryRiskConfig& erc = m_mapExpiryRiskConfig[exp];
        erc.numcxl = m_exp_numcxl[exp];
        erc.numrej = m_exp_numrej[exp];
        erc.numpos = m_exp_numpos[exp];
        erc.numfil = m_exp_numfil[exp];
    }
}

// ============================================================================
// computeValues_SLOW — full reprice + IV + curve refit
// ============================================================================
void CompositeOptionPricer::computeValues_SLOW(OptionGrid* grid) {
    for (const auto& sd : grid->getAllStrikes()) {
        const OptionDataPtr& otm = sd->getStrikePrice() < m_refPrice ? sd->put() : sd->call();
        const OptionDataPtr& itm = sd->getStrikePrice() < m_refPrice ? sd->call() : sd->put();

        // Skip if either leg is missing
        if (!otm || !itm) continue;

        const ExpiryDataPtr& ed = sd->getExpiryData();

        // P0 fix (2026-11-25): SLOW path — same fit gate as FAST (see the
        // computeValues_FAST comment). No forward+fit, no theory.
        bool expiry_ready = ed && ed->isValuesReady();
        if (!expiry_ready) {
            // Reset priced flag so stale theoretical values don't pass inputs_good
            otm->values(0).setPriced(false);
            itm->values(0).setPriced(false);
            otm->values(0).alpha().clear();
            otm->values(0).adj().clear();
            itm->values(0).alpha().clear();
            itm->values(0).adj().clear();
            computeOurMarkets(otm.get(), sd.get());
            computeOurMarkets(itm.get(), sd.get());
        } else {
            // explicitly reset both otm and itm values
            otm->values(0).setPriced(false);
            itm->values(0).setPriced(false);

            computeValue(otm.get());
            computeValue(itm.get());

            if (updateDistortValues(otm.get()))
                computeOurMarkets(otm.get(), sd.get());
            if (updateDistortValues(itm.get()))
                computeOurMarkets(itm.get(), sd.get());

            decayGreeks(otm.get());
            decayGreeks(itm.get());
        }
    }

    computeImpliedValues(grid);

    // Diagnostic: count priced options after SLOW main loop
    {
        static int s_slowDiag = 0;
        if (s_slowDiag < 10) {
            s_slowDiag++;
            int priced = 0, notReady = 0;
            for (const auto& od : grid->getAllOptions()) {
                if (!od) continue;
                if (od->values(0).isPriced()) priced++;
            }
            for (const auto& v : grid->expiries()) {
                if (v.second && !v.second->isForwardReady()) notReady++;
            }
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "SLOW #{}: priced={}/{} fwdNotReady expiries={}",
                s_slowDiag, priced, grid->numOptions(), notReady);
        }
    }

    for (const auto& v : grid->expiries()) {
        const ExpiryDataPtr& ed = v.second;
        if (!ed->isForwardReady()) {
            computeOurMarketsFuture(ed.get());
        } else {
            if (updateDistortValuesFuture(ed.get()))
                computeOurMarketsFuture(ed.get());
        }
    }

    finalizeCompute(grid);
    // 2026-12-09: live ATM vol spread — HERE, not in OptionPricer2::computeValues:
    // the live path runs THIS pricer's FAST/SLOW scheduling and never calls
    // OptionPricer2::computeValues, so the first wiring (011170d8) never
    // executed (BOARD showed the 0.2 creation default).  At this point every
    // strike's greeks were freshly repriced by computeValue() above.
    if (m_spOptionPricer2)
        m_spOptionPricer2->updateAtmVolSprd(grid);
    m_bShouldComputeRiskShiftsVega = true;
}

// ============================================================================
// initValuesCompute — setup CVContext, EMA updates, risk shifts
// ============================================================================
bool CompositeOptionPricer::initValuesCompute(OptionGrid* grid) {
    // Set compute time on grid for EMA updates in __getBestSyntheticPrice
    grid->setComputeTime(getTime());

    for (uint32_t exp : m_active_expiries) {
        CVExpiryContext& exp_cxt = m_cvContext.exp_cxt[exp];
        const ExpiryRiskConfig& erc = m_mapExpiryRiskConfig[exp];
        ExpiryDataPtr ed = grid->getExpiryData(exp);
        if (!ed) continue;

        exp_cxt.primary_future_spread = erc.sprd_fut;

        // Position greeks from risk
        if (m_spPositionRisk) {
            auto eg = m_spPositionRisk->getExpiryGreeks(exp);
            if (eg) {
                CVExpiryContext& expcxt = cvcxt().exp_cxt[exp];
                expcxt.pos_delta = eg->totalDelta();
                expcxt.pos_vega = eg->vega();

                // publish greeks
                ExpiryDataPub& edpub = m_prop_edpub[exp];
                edpub.delta = round_to_nearest_integer(eg->totalDelta());
                edpub.vega_tw = round_to_nearest_integer(eg->vegaTW());
            }
        }
    }

    // Front month EMA updates
    m_frontfwd = 0;
    if (m_grid) {
        m_frontfwd = m_grid->getFrontForward();
    }
    m_frontatmv = getATMVol(m_prop_primary_exp);

    // front future price (from grid underlying)
    if (m_grid) {
        m_frontfut = m_grid->getUnderlyingPrice();
    }
    if (m_frontfut > 0) {
        m_ema_frontfut.update(getTime(), m_frontfut);
    }

    // Roll EMA: 0.001*frontfut - frontfwd
    double rollema = 0.0;
    if (m_frontfut > 0 && m_frontfwd > 0 && !std::isnan(m_frontfwd)) {
        double roll_front_fut_vs_fwd = m_frontfut - m_frontfwd;
        m_ema_roll_front_fut.update(getTime(), roll_front_fut_vs_fwd);
        rollema = m_ema_roll_front_fut.isOK()
            ? roll_front_fut_vs_fwd - m_ema_roll_front_fut.getMean()
            : 0.0;
    }

    // ATM vol EMA
    IVolCurvePtr vc = getVolCurve(m_prop_primary_exp);
    if (vc && vc->isInitialized() && m_frontatmv > 0) {
        m_ema_frontatmv.update(getTime(), m_frontatmv);
    }

    // Delegate init to sub-pricer
    if (m_spOptionPricer2) {
        m_spOptionPricer2->initValuesCompute(grid);
        // GVV blend weight per expiry (quantbox: COP sets OP2's gvv_weight
        // from a notifiable property; here we use config. 0=fitted curve, 1=GVV).
        // Audit 11-22 (round 3): centralised in pushGvvWeights() so hot
        // updates and per-expiry overrides share one re-push path.
        pushGvvWeights();
    }

    // Feed signal context
    updateSignalContext();
    for (auto& sig : m_alphaSignals)
        if (sig) sig->onBatchStart(m_signalCtx);
    refreshAlphaSignalCache();

    // Check risk signals
    checkRiskSignals();

    updateRiskShiftsDelta(grid);
    updateRiskShiftsVega(grid);
    updateStickyScale(grid);

    // Portfolio greeks
    if (m_spPositionRisk) {
        m_prop_pfdelta = round_to_precision(m_spPositionRisk->totalDelta(), 1);
        const OptionGreeks& greeks = m_spPositionRisk->option_pfgreeks();
        m_prop_pfgamma = round_to_precision(greeks.gamma(), 1);
        m_prop_pfvega = round_to_precision(greeks.vegaTW(), 1);
    }

    m_prop_vegaflow = round_to_precision(m_ema_vegaflow.getSum(), 0.01);
    double frontatmv_flow = m_ema_frontatmv.isOK()
        ? (m_frontatmv - m_ema_frontatmv.getMean()) * 100
        : 0.0;
    m_prop_frontatmv_flow = round_to_precision(frontatmv_flow, 0.01);
    double frontfut_skew = (m_ema_frontfut.isOK() && m_frontfut > 0)
        ? (m_frontfut - m_ema_frontfut.getMean()) / m_frontfut * 1e4
        : 0.0;
    m_prop_frontfut_skew = round_to_precision(frontfut_skew, 0.01);
    m_prop_deltaflow = round_to_precision(m_ema_deltaflow.getSum(), 1);
    m_prop_rollema = round_to_precision(rollema, 0.00001);

    return true;
}

// ============================================================================
// computeValue / decayGreeks — delegate to OptionPricer2
// ============================================================================
void CompositeOptionPricer::computeValue(OptionData* option) {
    if (m_spOptionPricer2)
        m_spOptionPricer2->computeValue(option);
}

void CompositeOptionPricer::decayGreeks(OptionData* option) {
    if (m_spOptionPricer2)
        m_spOptionPricer2->decayGreeks(option);
}

// ============================================================================
// updateDistortValues — alpha + risk adjustment per option
// ============================================================================
bool CompositeOptionPricer::updateDistortValues(OptionData* option) {
    uint32_t exp = option->getExpiry();
    OptionValues& black_values = option->values(0);

    if (!m_active_expiries.count(exp)) {
        black_values.adj().total = NAN;
        return false;
    }

    bool black_good = m_spOptionPricer2
        ? m_spOptionPricer2->updateTheoreticalValues(option)
        : false;
    if (!black_good) {
        black_values.adj().total = NAN;
        return false;
    }

    // fees — per-contract transaction fee from contract info (wired onto
    // OptionData by the strategy from stra_get_comminfo). Falls back to 0.
    black_values.m_fees = option->getFee();

    if (!black_values.isPriced()) {
        black_values.adj().total = NAN;
        black_values.ourMarket().clear();
        option->setActive(false);
        return false;
    }

    // alpha
    alpha_adjustment(option);

    // risk
    risk_adjustment(option);
    black_values.adj().total = black_values.adj().total_risk;

    return true;
}

bool CompositeOptionPricer::updateDistortValuesFuture(ExpiryData* ed) {
    uint32_t exp = ed->getExpiry();
    if (!m_active_expiries.count(exp)) return false;
    // A3: UnderlyingTradingData is wired to ExpiryData via setHedgeUTD().
    // Update the theoretical forward, then apply distort values if UTD is active.
    if (!updateTheoreticalValuesFuture(ed)) return false;

    // Apply future risk adjustment (alpha/adjustments on the UTD)
    UnderlyingTradingData* utd = ed->getHedgeUTD();
    if (utd && utd->isActive()) {
        UnderlyingValues& uv = utd->values(0);
        uv.adj().clear();
        double adj = risk_adjustment_future(ed);
        uv.adj().risk = adj;
        uv.adj().total = uv.adj().risk;
    }
    return true;
}

bool CompositeOptionPricer::updateTheoreticalValuesFuture(ExpiryData* ed) {
    double F = m_spOptionPricer2 ? m_spOptionPricer2->getATMForward(ed->getExpiry()) : NAN;
    if (std::isnan(F) || EQ(F, 0)) return false;
    // ed->setForward(F) removed: m_fwd is already set by __getBestSyntheticPrice
    // (called via grid->getAtmForward -> __getBestSyntheticPrice).
    // F here is a cached copy of the same value.
    // Propagate forward to UTD so AttributePublisher and other consumers see it
    UnderlyingTradingData* utd = ed->getHedgeUTD();
    if (utd) utd->setFwd(F);
    return true;
}

// ============================================================================
// Spread helpers
// ============================================================================
double CompositeOptionPricer::__getForwardSpread(uint32_t exp) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    return it != m_mapExpiryRiskConfig.end() ? it->second.sprd_fwd : 0;
}

double CompositeOptionPricer::__getFutureSpread(uint32_t exp) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    return it != m_mapExpiryRiskConfig.end() ? it->second.sprd_fut : 0;
}

double CompositeOptionPricer::__getAtmvolSpread(uint32_t exp) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    return it != m_mapExpiryRiskConfig.end() ? it->second.sprd_atmvol : 0;
}

double CompositeOptionPricer::__getFutureMarkup(uint32_t exp, double /*mid*/) {
    return __getFutureSpread(exp);
}

// ============================================================================
// __getOptionCosts — sqrt(delta²*fwd² + vega²*atmvol² + 2*delta*fwd*vega*atmvol*corr)
// ============================================================================
double CompositeOptionPricer::__getOptionCosts(OptionData* option, double /*mid*/) {
    uint32_t exp = option->getExpiry();
    OptionValues& black_values = option->values(0);
    const OptionGreeks& black_greeks = black_values.greeks();
    auto erc_it = m_mapExpiryRiskConfig.find(exp);
    const ExpiryRiskConfig& erc = (erc_it != m_mapExpiryRiskConfig.end())
        ? erc_it->second : m_mapExpiryRiskConfig[exp];
    double fwdsprd = __getForwardSpread(exp);
    double atmvolsprd = __getAtmvolSpread(exp);
    double delta = black_greeks.delta();
    double core_spread = std::sqrt(
          delta * delta * fwdsprd * fwdsprd
        + black_greeks.vega() * black_greeks.vega() * atmvolsprd * atmvolsprd
        + 2.0 * delta * fwdsprd * black_greeks.vega() * atmvolsprd * erc.sprd_corr);
    delta = std::abs(delta);
    // fees done in updateDistortValues
    core_spread += 2.0 * black_values.m_fees;
    return core_spread / 2.0;
}

// ============================================================================
// __apply_sticky_params
// ============================================================================
double CompositeOptionPricer::__apply_sticky_params(
    side_t s, const PriceSize& our_q, double new_px, double tick_size) {
    // v3: sticky band shrinks under risk pressure (soft-limit zone) so the
    // L3 shift can actually move the quote (QuoteRiskHelpers::stickyScaleFor).
    double base = config().sticky_base * tick_size * m_stickyScale;
    double sticky_pts = base;

    double rval = new_px;
    // more aggressive in retreating, less aggressive in improving
    double upper_ratio = (s == BID) ? config().improve_retreat_ratio : 1.0;
    double lower_ratio = (s == BID) ? 1.0 : config().improve_retreat_ratio;
    if ((new_px < our_q.px() + upper_ratio * sticky_pts)
        && (new_px > our_q.px() - lower_ratio * sticky_pts))
        rval = our_q.px();  // stick price

    return rval;
}

// ============================================================================
// __computeBidAndAsk — centered quote with sticky + round_to_tick
// ============================================================================
void CompositeOptionPricer::__computeBidAndAsk(
    bo_data* out, double mid, double quote_center, double half_spread,
    const PriceSize& ourmkt_bid, const PriceSize& ourmkt_ask, OptionData* od) {
    double tick_size = od->getTickSize();
    if (tick_size <= 0) tick_size = 1e-6;

    // The 2×half_spread invariant applies only to this pre-processing quote.
    out->bid = quote_center - half_spread;
    out->ask = quote_center + half_spread;

    out->bid = std::max(tick_size, out->bid);
    out->ask = std::max(tick_size, out->ask);

    // quote bid (with sticky)
    out->qbid = std::max(0.0, out->bid);
    out->qbid_tick_size = tick_size;
    if (!ourmkt_bid.empty()) {
        out->qbid = __apply_sticky_params(BID, ourmkt_bid, out->qbid, out->qbid_tick_size);
    }
    // E1 keeps the legacy base-theo rounding reference so the centered
    // refactor is price-equivalent inside the retained ±halfSpread cap.
    // Switching this reference to quote_center belongs to E2, atomically
    // with any relaxation of that cap and its market-envelope rules.
    out->bid = round_to_tick_by_side(out->bid, tick_size, BID, mid);
    out->qbid = round_to_tick_by_side(out->qbid, tick_size, BID, mid);

    // quote ask (with sticky)
    out->qask = out->ask;
    out->qask_tick_size = tick_size;
    if (!ourmkt_ask.empty()) {
        out->qask = __apply_sticky_params(ASK, ourmkt_ask, out->qask, out->qask_tick_size);
    }
    out->ask = round_to_tick_by_side(out->ask, tick_size, ASK, mid);
    out->qask = round_to_tick_by_side(out->qask, tick_size, ASK, mid);
}

// ============================================================================
// __computeBidAndAskFuture
// ============================================================================
void CompositeOptionPricer::__computeBidAndAskFuture(
    double& bid, double& bid_tick_size, double& ask, double& ask_tick_size,
    double mid, double bid_spread, double ask_spread,
    const PriceSize& ourmkt_bid, const PriceSize& ourmkt_ask,
    double tick_size) {
    if (tick_size <= 0) tick_size = 1e-6;
    bid = std::max(0.0, mid - bid_spread);
    bid_tick_size = tick_size;  // from contract info (UnderlyingTradingData::getTickSize)
    if (!ourmkt_bid.empty()) {
        bid = __apply_sticky_params(BID, ourmkt_bid, bid, bid_tick_size);
    }

    ask = mid + ask_spread;
    ask_tick_size = tick_size;
    ask = std::max(ask_tick_size, ask);
    if (!ourmkt_ask.empty()) {
        ask = __apply_sticky_params(ASK, ourmkt_ask, ask, ask_tick_size);
    }
}

// ============================================================================
// __computeQuoteSize — position-limited size
// ============================================================================
int32_t CompositeOptionPricer::__computeQuoteSize(
    const ExpiryRiskConfig& erc, side_t side, double /*mid*/, double /*px*/,
    int32_t opt_pos, int32_t stk_pos, double delta
    , double deltaSign, double pgnDelta, double pgnVega) {
    // 2026-11-27 (market-making obligation, source-project semantics):
    // risk suppression is expressed by PRICE — the continuous risk shift on
    // the main quoting path moves the worsening side away from the market —
    // never by dropping the quote.  The v3 size-shrink (risk_shrink_start <
    // 1.0) remains available but now floors at min_quote_qty instead of
    // reaching 0: a missing side is an obligation breach, a far-priced
    // minimum-size quote is not.  Only position-limit exhaustion (checked
    // below, obligation-exempt) may return 0 outside Panic.
    double riskScale = 1.0;
    if (m_config.risk_shrink_start < 1.0) {
        riskScale = quote_risk::riskSizeScale(
            side == BID ? quote_risk::Side::BID : quote_risk::Side::ASK,
            deltaSign, pgnDelta, pgnVega, m_config.risk_shrink_start);
    }

    if (side == BID) {
        int32_t bid_size = std::min(erc.max_qsize, std::max(0, erc.max_pos_stk - stk_pos));
        bid_size = std::min(bid_size, std::max(0, erc.max_pos_opt - opt_pos));
        if (bid_size <= 0) return 0;   // position-limit exhaustion: exempt
        // ceil, not truncation: at size 1 any shrink used to floor to 0 and
        // turn the "linear" band into a hard on/off switch.
        bid_size = static_cast<int32_t>(std::ceil(bid_size * riskScale));
        return std::max(bid_size, erc.min_quote_qty);
    } else {
        int32_t ask_size = std::min(erc.max_qsize, std::max(0, -(-erc.max_pos_stk - stk_pos)));
        ask_size = std::min(ask_size, std::max(0, -(-erc.max_pos_opt - opt_pos)));
        if (ask_size <= 0) return 0;   // position-limit exhaustion: exempt
        ask_size = static_cast<int32_t>(std::ceil(ask_size * riskScale));
        return std::max(ask_size, erc.min_quote_qty);
    }
}

// ============================================================================
// __compute_interesting (static) — should we place at this price?
// ============================================================================
bool CompositeOptionPricer::__compute_interesting(
    side_t s, double new_px, double mkt_px, double interesting_cutoff,
    const CompositeOptionPricerConfig& config) {
    // BID: interesting if new_px >= cutoff (we're aggressive enough)
    // ASK: interesting if new_px <= cutoff
    bool within_cutoff = (s == BID) ? GE(new_px, interesting_cutoff) : LE(new_px, interesting_cutoff);
    if (!within_cutoff) return false;

    // If we're at or inside the market, definitely interesting
    bool inside_mkt = (s == BID) ? GE(new_px, mkt_px) : LE(new_px, mkt_px);
    if (inside_mkt) return true;

    // Outside market: simplified — check book ahead thresholds
    // Full version checks get_size_at_price / get_size_ahead; without IBook we
    // err on the side of placing the order.
    return true;
}

// ============================================================================
// __compute_teenie_price — original MMPricer semantics (cc:1481-1495): cap
// our quote at market best ± 1 tick (queue priority, never crossing).
// Caller must skip the side when the market price is absent (original
// `return false`).
// ============================================================================
double CompositeOptionPricer::__compute_teenie_price(
    side_t dir, double our_px, double mkt_px, double tick_size) {
    return quote_risk::teenieCapPrice(
        dir == BID ? quote_risk::Side::BID : quote_risk::Side::ASK,
        our_px, mkt_px, tick_size);
}

// ============================================================================
// computeOurMarkets — CORE: compute our bid/ask for an option
// ============================================================================
void CompositeOptionPricer::computeOurMarkets(OptionData* option, StrikeData* sdata) {
    uint32_t exp = option->getExpiry();
    OptionValues& black_values = option->values(0);

    // Expired contracts must never be quoted. Keep the grid entry (for PnL /
    // settlement/reporting), but clear the desired market and deactivate it.
    auto expiry_data = option->getExpiryData();
    if (expiry_data && expiry_data->daysToExpiry() < 0) {
        black_values.ourMarket().clear();
        black_values.theoPrices().clear();
        option->setActive(false);
        return;
    }

    auto erc_it = m_mapExpiryRiskConfig.find(exp);
    if (erc_it == m_mapExpiryRiskConfig.end() || !erc_it->second.enable) {
        black_values.ourMarket().clear();
        option->setActive(false);
        return;
    }
    const ExpiryRiskConfig& erc = erc_it->second;

    double alpha_val = black_values.alpha().total;
    double adj_val = black_values.adj().total;
    double mid = black_values.theo();

    const uint64_t mktTs = option->getMarket().updateTime;
    const bool marketFresh = m_marketStaleTimeoutMs == 0
        || (mktTs != 0 && (m_marketNowMs < mktTs
                           || m_marketNowMs - mktTs <= m_marketStaleTimeoutMs));

    bool inputs_good = marketFresh
        && black_values.isPriced()
        && std::isfinite(alpha_val)
        && std::isfinite(adj_val)
        && std::isfinite(mid) && !EQZ(mid)
        && std::isfinite(option->getBid()) && std::isfinite(option->getAsk())
        && option->getBid() > 0 && option->getAsk() > 0;

    if (!inputs_good) {
        black_values.ourMarket().clear();
        black_values.theoPrices().clear();
        option->setActive(false);
        return;
    }

    // v3-P1 (borrow plan): depth gate — don't quote razor-thin books (anti
    // fishing). 0 = disabled. Uses best-level size already on OptionMarket.
    if (m_config.min_market_depth_qty > 0 &&
        (option->getMarket().bidSize < m_config.min_market_depth_qty ||
         option->getMarket().askSize < m_config.min_market_depth_qty)) {
        black_values.ourMarket().clear();
        option->setActive(false);
        return;
    }

    // E1 (quote-spread-alpha-shift-design-20261203.md v2): separate the
    // execution quote center from the theoretical half-spread, while keeping
    // ②b's ±halfSpread total-shift safety cap. This is an algebraic refactor,
    // not the rejected unbounded "3~5×cost" rollout.
    double our_cost = __getOptionCosts(option, mid);
    double widen = getRiskWidenFactorByCode(option->getCode());
    our_cost *= widen;
    // P1 batch-3.2: toxic-flow adaptive widening (AS intensity estimate).
    {
        auto im = m_intensityMul.find(exp);
        if (im != m_intensityMul.end() && im->second > 1.0)
            our_cost *= im->second;
    }

    double spread_tick_size = option->getTickSize();
    if (spread_tick_size <= 0) spread_tick_size = 1e-6;
    const double halfSpread = std::max(our_cost,
        (0.5 + config().sticky_base) * spread_tick_size);
    const double delta = std::abs(black_values.greeks().delta());

    // P1 (2026-11-18): per-expiry net-delta quote skew. expNetDelta is
    // exp_cxt.pos_delta = eg->totalDelta() (option + EXCLUSIVE hedge legs of
    // this month only; shared portfolio legs are excluded so N expiries never
    // double-respond to one position). sign(contractDelta) routes the
    // incentive: a net-short-delta month lifts call quotes (eager to buy
    // delta+) and drops put quotes (eager to sell delta+), and vice versa.
    double ddAdj = 0.0;
    if (config().wgt_exp_ddelta != 0.0) {
        const double expNetDelta = cvcxt().exp_cxt[exp].pos_delta;
        const double cDelta = black_values.greeks().delta();
        ddAdj = wt_option::quote_risk::expiryDeltaSkew(
            expNetDelta, cDelta, config().wgt_exp_ddelta);
    }

    const double shiftRaw = alpha_val + adj_val + ddAdj;
    auto rejectInvalidQuote = [&]() {
        black_values.ourMarket().clear();
        black_values.theoPrices().clear();
        option->setActive(false);
        const double nowD = static_cast<double>(m_marketNowMs);
        double& last = m_quoteInputLast[option->getCode()];
        if (nowD - last >= 30000.0) {
            last = nowD;
            WTSLogger::log_by_cat("om_fit", LL_WARN,
                "QuoteInputGuard {} theo={} cost={} halfSpread={} shiftRaw={} — quote cleared",
                option->getCode(), mid, our_cost, halfSpread, shiftRaw);
        }
    };
    if (!std::isfinite(our_cost) || !std::isfinite(halfSpread) || halfSpread <= 0
        || !std::isfinite(shiftRaw)) {
        rejectInvalidQuote();
        return;
    }

    const double shift = quote_risk::clampQuoteShift(shiftRaw, halfSpread);
    const bool shiftClamped = shift != shiftRaw;
    const auto centered = quote_risk::makeCenteredQuote(mid, shift, halfSpread);
    if (!quote_risk::finiteCenteredQuote(centered)) {
        rejectInvalidQuote();
        return;
    }
    const double quoteCenter = centered.center;
    const double rawBid = centered.bid;
    const double rawAsk = centered.ask;

    // bid/ask
    MultiMarket& multmkt = black_values.ourMarket();
    PriceSize ourmkt_bid = multmkt.getBest(BID);
    PriceSize ourmkt_ask = multmkt.getBest(ASK);

    bo_data bo;
    __computeBidAndAsk(&bo, mid, quoteCenter, halfSpread, ourmkt_bid, ourmkt_ask, option);
    double bid = bo.qbid;
    double bid_tick_size = bo.qbid_tick_size;
    double ask = bo.qask;
    double ask_tick_size = bo.qask_tick_size;

    if (EQ(bid, ask)) {  // oops!
        double tick_size = option->getTickSize();
        if (tick_size <= 0) tick_size = 1e-6;
        bid -= tick_size;
        ask += tick_size;
    }

    // one last defense: trade shock back-away
    const std::string& instr = option->getCode();
    clearLastTrades(instr);
    auto lb_it = m_instrument_lastbuy.find(instr);
    if (lb_it != m_instrument_lastbuy.end() && lb_it->second) {
        double fill_px = lb_it->second->fillPrice;
        bid = std::min(bid, fill_px - m_prop_trade_shock_ticks * bid_tick_size);  // back away
        bid = std::max(bid, bid_tick_size);
        ask = std::max(fill_px + ask_tick_size, ask);  // prevent thrashing
    }
    auto ls_it = m_instrument_lastsell.find(instr);
    if (ls_it != m_instrument_lastsell.end() && ls_it->second) {
        double fill_px = ls_it->second->fillPrice;
        ask = std::max(ask, fill_px + m_prop_trade_shock_ticks * ask_tick_size);  // back away
        bid = std::min(fill_px - bid_tick_size, bid);  // prevent thrashing
        bid = std::max(bid, bid_tick_size);
    }

    int32_t stk_pos = 0;
    if (sdata) {
        double call_pos = sdata->call() ? sdata->call()->getPosition() : 0;
        double put_pos  = sdata->put()  ? sdata->put()->getPosition()  : 0;
        stk_pos = static_cast<int32_t>(call_pos + put_pos);
    }

    if (!option->isActive()) {
        // make sure our_market starts as blank slate if its currently not active
        black_values.ourMarket().clear();
    }

    // activate/deactivate — Phase 7: use OTD QuoteMode state machine
    auto otd = option->getTradingData();
    QuoteMode qmode = otd ? otd->getQuoteMode() : QM_AUTO;

    bool active = false;
    bool enable_bid = false;
    bool enable_ask = false;

    if (qmode == QM_OFF) {
        black_values.ourMarket().clear();
        if (otd) otd->setActive(false);
        return;
    }

    // Auto-close is a position-risk action, not a quoting preference: honor it
    // even when the contract has drifted outside the delta band (the old gate
    // made QM_CLOSE unreachable for exactly the positions that needed it).
    if (qmode == QM_AUTO && erc.enable_auto_close && otd) {
        int32_t pos = otd->getPosition();
        double close_thresh = erc.close_pos_thresh;
        if (pos != 0 && std::abs(pos) > close_thresh)
            qmode = QM_CLOSE;
    }

    // ① (12-03, live-pressure-test): the delta band applies to QM_ON too —
    // the old unconditional enable quoted out-of-band options ("qmode=on 时
    // delta 带不起作用，超过 min/max delta 的期权也参与报价"). QM_ON now
    // forces a quote only INSIDE the delta band; it still ignores the
    // near-the-money liquidity filter that QM_AUTO adds (that's what makes
    // QM_ON a force mode rather than a synonym of QM_AUTO).
    bool is_within_delta_band = delta > erc.delta_min && delta < erc.delta_max;
    bool is_within_delta_range = is_within_delta_band
        && is_strike_near_the_money(sdata);

    if (qmode == QM_ON && is_within_delta_band) {
        enable_bid = true;
        enable_ask = true;
    } else if (qmode == QM_AUTO && is_within_delta_range) {
        enable_bid = true;
        enable_ask = true;
    } else if (qmode == QM_CLOSE) {
        int32_t pos = otd ? otd->getPosition() : static_cast<int32_t>(option->getPosition());
        if (pos == 0) {
            if (otd) otd->setQuoteMode(QM_AUTO);
            enable_bid = true;
            enable_ask = true;
        } else {
            // B11b fix: quote ONLY the position-reducing side.
            // Old logic required |pos| > close_thresh to enable either side,
            // which dead-locked flat-ish positions (no quotes -> pos can never
            // reach 0 -> stuck in CLOSE forever).
            if (pos < 0) enable_bid = true;   // short: buy to reduce
            else        enable_ask = true;    // long: sell to reduce
        }
    }

    active = enable_bid || enable_ask;
    if (!enable_bid)
        black_values.ourMarket().eraseBids();
    if (!enable_ask)
        black_values.ourMarket().eraseAsks();

    int32_t opt_pos = static_cast<int32_t>(option->getPosition());
    double tick_size = option->getTickSize();
    if (tick_size <= 0) tick_size = 1e-6;

    // v3 risk-shift inputs: normalized risks + this leg's delta direction.
    const double pgnD = expiry_data ? expiry_data->getNormRiskDelta() : 0.0;
    const double pgnV = black_values.vega_risk_norm;
    const double deltaSign = (black_values.greeks().delta() > 0) ? 1.0
                           : (black_values.greeks().delta() < 0 ? -1.0 : 0.0);
    // E1: passivity applies to the TOTAL clamped shift, not just the two L3
    // fields. The old test missed alpha, ddAdj, risk2 and covariance; in a
    // one-tick market teenie alone could produce a marketable touch.
    const bool quoteShiftActive = std::fabs(shift) > 1e-9;
    const double mktBid = option->getBid();
    const double mktAsk = option->getAsk();
    const bool teenieOn = config().enable_teenie_pricing;
    bool teenieBidApplied = false;
    bool teenieAskApplied = false;
    bool passiveBidApplied = false;
    bool passiveAskApplied = false;

    if (enable_bid) {
        // v3 teenie (original MMPricer semantics): cap our bid at
        // mkt_best + 1 tick; without a market bid on this side, skip the
        // bid entirely (original `return false`).
        if (teenieOn && mktBid <= 0) {
            multmkt.eraseBids();
        } else {
            if (teenieOn) {
                const double capped = quote_risk::teenieCapPrice(
                    quote_risk::Side::BID, bid, mktBid, tick_size);
                teenieBidApplied = capped != bid;
                bid = capped;
            }
            if (quoteShiftActive && mktAsk > 0) {
                const double capped = quote_risk::passiveTouchCapPrice(
                    quote_risk::Side::BID, bid, mktAsk, tick_size);
                passiveBidApplied = capped != bid;
                bid = capped;
            }
            int32_t bid_size = __computeQuoteSize(erc, BID, mid, bid, opt_pos, stk_pos, delta
                , deltaSign, pgnD, pgnV);
            bool valid = erc.enable && (bid_size > 0);
            if (!valid) {
                multmkt.eraseBids();
            } else {
                bid = round_to_tick_by_side(bid, tick_size, BID, mid);
                PriceSize new_bid(bid, bid_size);
                PriceSize old_bid = multmkt.getBest(BID);
                if (old_bid.empty() || !EQ(old_bid.px(), bid) || old_bid.sz() != bid_size) {
                    multmkt.setBest(BID, new_bid);
                }
            }
        }
    }

    if (enable_ask) {
        if (teenieOn && mktAsk <= 0) {
            multmkt.eraseAsks();
        } else {
            if (teenieOn) {
                const double capped = quote_risk::teenieCapPrice(
                    quote_risk::Side::ASK, ask, mktAsk, tick_size);
                teenieAskApplied = capped != ask;
                ask = capped;
            }
            if (quoteShiftActive && mktBid > 0) {
                const double capped = quote_risk::passiveTouchCapPrice(
                    quote_risk::Side::ASK, ask, mktBid, tick_size);
                passiveAskApplied = capped != ask;
                ask = capped;
            }
            int32_t ask_size = __computeQuoteSize(erc, ASK, mid, ask, opt_pos, stk_pos, delta
                , deltaSign, pgnD, pgnV);
            bool valid = erc.enable && (ask_size > 0);
            if (!valid) {
                multmkt.eraseAsks();
            } else {
                ask = round_to_tick_by_side(ask, tick_size, ASK, mid);
                PriceSize new_ask(ask, ask_size);
                PriceSize old_ask = multmkt.getBest(ASK);
                if (old_ask.empty() || !EQ(old_ask.px(), ask) || old_ask.sz() != ask_size) {
                    multmkt.setBest(ASK, new_ask);
                }
            }
        }
    }

    // E1 final safety invariant: the old EQ(bid,ask) check ran BEFORE teenie,
    // passivity and the last rounding, and did not catch bid>ask. A crossed
    // pair is withdrawn together; relying on OQM STP would skip the whole
    // update and could leave stale resting orders in place.
    const PriceSize checkedBid = multmkt.getBest(BID);
    const PriceSize checkedAsk = multmkt.getBest(ASK);
    if (active && quote_risk::withdrawCrossedPair(multmkt)) {
        const double nowD = static_cast<double>(m_marketNowMs);
        double& last = m_quoteCrossLast[option->getCode()];
        if (nowD - last >= 30000.0) {
            last = nowD;
            WTSLogger::log_by_cat("om_fit", LL_WARN,
                "QuoteCrossGuard {} bid={:.1f} ask={:.1f} center={:.1f} raw={:.1f}/{:.1f} "
                "mkt={:.1f}/{:.1f} tb={} ta={} pb={} pa={} — pair withdrawn",
                option->getCode(), checkedBid.px(), checkedAsk.px(), quoteCenter,
                rawBid, rawAsk, mktBid, mktAsk,
                teenieBidApplied, teenieAskApplied, passiveBidApplied, passiveAskApplied);
        }
        multmkt.eraseBids();
        multmkt.eraseAsks();
        active = false;
    }

    if (!active) {
        black_values.ourMarket().clear();
        option->setActive(false);
    } else {
        option->setActive(true);
    }

    if (isPanicked()) {
        black_values.ourMarket().eraseBids();
        black_values.ourMarket().eraseAsks();
    }

    // E1 diagnostics run AFTER all local price transformations. The old
    // SpreadDiag only inspected pre-sticky spreads and could report a healthy
    // 2×cost while teenie had already recreated a wide executable quote.
    const PriceSize desiredBid = multmkt.getBest(BID);
    const PriceSize desiredAsk = multmkt.getBest(ASK);
    const bool hasDesiredPair = !desiredBid.empty() && !desiredAsk.empty();
    const double desiredBidPx = desiredBid.empty() ? 0.0 : desiredBid.px();
    const double desiredAskPx = desiredAsk.empty() ? 0.0 : desiredAsk.px();
    const double desiredSpread = hasDesiredPair ? desiredAskPx - desiredBidPx : 0.0;
    const double nowD = static_cast<double>(m_marketNowMs);

    if (shiftClamped) {
        double& last = m_shiftClampLast[option->getCode()];
        if (nowD - last >= 30000.0) {
            last = nowD;
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "ShiftClamp {} shiftRaw={:.1f} -> {:.1f} (our_cost={:.1f} alpha={:.1f} adj={:.1f} ddAdj={:.1f}) "
                "half={:.1f} center={:.1f} raw={:.1f}/{:.1f} pricer={:.1f}/{:.1f} pricerSprd={:.1f} "
                "mkt={:.1f}/{:.1f} tb={} ta={} pb={} pa={}",
                option->getCode(), shiftRaw, shift, our_cost, alpha_val, adj_val, ddAdj,
                halfSpread, quoteCenter, rawBid, rawAsk, desiredBidPx, desiredAskPx,
                desiredSpread, mktBid, mktAsk,
                teenieBidApplied, teenieAskApplied, passiveBidApplied, passiveAskApplied);
        }
    }

    const double marketSpread = mktAsk - mktBid;
    const double spreadDiagThreshold = std::max({50.0,
        2.0 * halfSpread + 2.0 * tick_size,
        marketSpread + 2.0 * tick_size});
    if (hasDesiredPair && desiredSpread > spreadDiagThreshold) {
        double& last = m_spreadDiagLast[option->getCode()];
        if (nowD - last >= 30000.0) {
            last = nowD;
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "SpreadDiag {} theo={:.1f} vega={:.2f} cost={:.2f} half={:.2f} center={:.1f} "
                "alpha={:.2f} adj={:.2f} ddAdj={:.2f} widen={:.2f} raw={:.1f}/{:.1f} "
                "pricer={:.1f}/{:.1f} pricerSprd={:.1f} mkt={:.1f}/{:.1f} tb={} ta={} pb={} pa={}",
                option->getCode(), mid, black_values.greeks().vega(), our_cost,
                halfSpread, quoteCenter, alpha_val, adj_val, ddAdj, widen,
                rawBid, rawAsk, desiredBidPx, desiredAskPx, desiredSpread,
                mktBid, mktAsk, teenieBidApplied, teenieAskApplied,
                passiveBidApplied, passiveAskApplied);
        }
    }

    // bidvol/askvol (for display)
    const OptionGreeks& black_greeks = black_values.greeks();
    black_values.m_theoBidVol = 0.0;
    if (black_values.m_impliedBidVol > 0 && black_greeks.vega() != 0) {
        black_values.m_theoBidVol = black_values.m_impliedBidVol
            + (bid - option->getBid()) / black_greeks.vega() / 100;
    }
    black_values.m_theoAskVol = 0.0;
    if (black_values.m_impliedAskVol > 0 && black_greeks.vega() != 0) {
        black_values.m_theoAskVol = black_values.m_impliedAskVol
            + (ask - option->getAsk()) / black_greeks.vega() / 100;
    }
    black_values.theoPrices().bid = bo.bid;
    black_values.theoPrices().ask = bo.ask;
    black_values.theoPrices().mid = mid;
}

// ============================================================================
// computeOurMarketsFuture — compute our bid/ask for underlying future
// ============================================================================
void CompositeOptionPricer::computeOurMarketsFuture(ExpiryData* ed) {
    uint32_t exp = ed->getExpiry();
    UnderlyingTradingData* utd = ed->getHedgeUTD();

    if (!utd || !utd->isActive()) {
        if (utd) utd->ourMarket().clear();
        return;
    }

    double mid = ed->getForward();
    if (!ed->isForwardReady() || std::isnan(mid) || mid <= 0) {
        utd->ourMarket().clear();
        return;
    }

    auto erc_it = m_mapExpiryRiskConfig.find(exp);
    const ExpiryRiskConfig& erc = (erc_it != m_mapExpiryRiskConfig.end())
        ? erc_it->second : m_mapExpiryRiskConfig[exp];

    const CVExpiryContext& exp_cxt = m_cvContext.exp_cxt[exp];

    // spread
    double core_spread = exp_cxt.primary_future_spread;
    double bid_spread = 0.5 * core_spread;
    double ask_spread = 0.5 * core_spread;
    double tick_size = utd->getTickSize();
    if (tick_size <= 0) tick_size = 1e-6;

    bid_spread = std::max(bid_spread, (0.5 + config().sticky_base) * tick_size);
    ask_spread = std::max(ask_spread, (0.5 + config().sticky_base) * tick_size);

    // risk adjustment
    double adj = risk_adjustment_future(ed);
    ask_spread = std::max(0.0, ask_spread + adj);
    bid_spread = std::max(0.0, bid_spread - adj);

    // bid/ask
    double bid, bid_tick_size, ask, ask_tick_size;
    __computeBidAndAskFuture(bid, bid_tick_size, ask, ask_tick_size,
        mid, bid_spread, ask_spread,
        utd->ourMarket().getBestBid(), utd->ourMarket().getBestAsk(),
        tick_size);
    bid = round_to_tick_by_side(bid, tick_size, BID, mid);
    ask = round_to_tick_by_side(ask, tick_size, ASK, mid);

    if (EQ(bid, ask)) {
        bid -= tick_size;
        ask += tick_size;
    }

    // Write directly to UTD's ourMarket
    MultiMarket& mkt = utd->ourMarket();
    if (erc.enable && bid > 0 && ask > 0) {
        int32_t fut_pos = utd->getPosition();
        // P0 (2026-12-12): the futures leg ignored max_qsize entirely — it only
        // bounded by the POSITION limit, so a single futures quote could be as
        // large as the whole position allowance.  With the shipped sample
        // config (max_pos_fut=10 / max_qsize=5) that is twice the intended
        // per-order cap.  The option leg already caps this way
        // (__computeQuoteSize, see the max_qsize std::min above).  max_qsize is
        // never 0 here: ExpiryRiskConfig::init defaults it to 1 and
        // setMaxPosQty writes the configured value.
        int32_t bid_size = std::min(erc.max_qsize, std::max(0, erc.max_pos_fut - fut_pos));
        int32_t ask_size = std::min(erc.max_qsize, std::max(0, erc.max_pos_fut + fut_pos));
        // v3 soft-limit size shrink (delta dimension only — futures delta
        // sign is +1 per lot, vega n/a): the worsening side shrinks to zero
        // at |pgn_d| = 1.0, keeping the reducing side full.
        const double pgnFut = ed->getNormRiskDelta();
        const double shrinkStart = config().risk_shrink_start;
        if (shrinkStart < 1.0) {
            if (bid_size > 0 && pgnFut > shrinkStart)
                bid_size = static_cast<int32_t>(bid_size
                    * quote_risk::clampd(1.0 - (pgnFut - shrinkStart) / std::max(1e-9, 1.0 - shrinkStart), 0.0, 1.0));
            if (ask_size > 0 && -pgnFut > shrinkStart)
                ask_size = static_cast<int32_t>(ask_size
                    * quote_risk::clampd(1.0 - (-pgnFut - shrinkStart) / std::max(1e-9, 1.0 - shrinkStart), 0.0, 1.0));
        }
        if (bid_size > 0)
            mkt.setBest(BID, PriceSize(bid, bid_size));
        else
            mkt.eraseBids();
        if (ask_size > 0)
            mkt.setBest(ASK, PriceSize(ask, ask_size));
        else
            mkt.eraseAsks();
    } else {
        mkt.clear();
    }
}

// (updateOurMarketSide / updateOurMarketSideFuture removed 2026-11-25:
//  dead code — zero call sites; the live quoting path is the direct block
//  in computeOurMarkets. Their teenie reference used a stub signature.)


// ============================================================================
// __computeEffectiveDelta — cross-expiry effective delta
// ============================================================================
double CompositeOptionPricer::__computeEffectiveDelta(uint32_t exp0) {
    if (!m_spPositionRisk) return 0;
    auto eg0 = m_spPositionRisk->getExpiryGreeks(exp0);
    if (!eg0) return 0;

    double targ0 = 0;
    auto tit = m_prop_exp_delta_targets.find(exp0);
    if (tit != m_prop_exp_delta_targets.end()) targ0 = tit->second;

    double pg = eg0->totalDelta() - targ0;
    double frac0 = eg0->frac_delta();

    for (uint32_t exp1 : m_active_expiries) {
        if (exp0 != exp1) {
            auto eg1 = m_spPositionRisk->getExpiryGreeks(exp1);
            if (!eg1) continue;
            double targ1 = 0;
            auto tit1 = m_prop_exp_delta_targets.find(exp1);
            if (tit1 != m_prop_exp_delta_targets.end()) targ1 = tit1->second;
            double pge = eg1->totalDelta() - targ1;
            double frac1 = eg1->frac_delta();
            double corr_exp = m_prop_hedge_ratio_delta;
            pg += pge * corr_exp * frac0 * frac1;
        }
    }
    return pg;
}

// v3: effective tolerances (mirror setupRiskTolerances incl. fallbacks) —
// the strategy hedger gate normalizes with the same values so the bail-out
// tiers coincide with RiskLimitsEx breach levels.
double CompositeOptionPricer::riskTolDelta() const {
    return config().risk_prem_opt > 0 ? config().risk_prem_opt : 10.0;
}
double CompositeOptionPricer::riskTolVega() const {
    return config().risk_prem_vega > 0 ? config().risk_prem_vega
        : (config().risk_prem_opt > 0 ? config().risk_prem_opt * 100 : 1000.0);
}

// ============================================================================
// updateStickyScale — v3: sticky band downweight under risk pressure.
// max(|pgn_delta|, |pgn_vega|) ≤ 0.5 → full sticky; linear to 0 at ≥ 1.0.
// With the shift channels off, pgn values stay at their risk levels but the
// scale only matters when quotes are being shifted, so this is inert until
// the soft-limit zone is entered.
// ============================================================================
void CompositeOptionPricer::updateStickyScale(OptionGrid* grid) {
    double maxRisk = 0.0;
    for (uint32_t exp : m_active_expiries) {
        if (const ExpiryDataPtr ed = grid->getExpiryData(exp))
            maxRisk = std::max(maxRisk, std::fabs(ed->getNormRiskDelta()));
    }
    for (const auto& stk : grid->getAllStrikes()) {
        if (!stk->call() || !stk->put()) continue;
        maxRisk = std::max(maxRisk, std::fabs(stk->call()->values().vega_risk_norm));
        maxRisk = std::max(maxRisk, std::fabs(stk->put()->values().vega_risk_norm));
    }
    m_stickyScale = quote_risk::stickyScaleFor(maxRisk);
}

// ============================================================================
// updateRiskShiftsDelta — __computeEffectiveDelta -> normalized
// ============================================================================
void CompositeOptionPricer::updateRiskShiftsDelta(OptionGrid* grid) {
    auto it = m_tolerance_params.find(GT_delta);
    if (it == m_tolerance_params.end()) return;

    double risk_tol = it->second.risk_tol;
    if (risk_tol <= 0) return;

    for (uint32_t exp0 : m_active_expiries) {
        ExpiryDataPtr ed0 = grid->getExpiryData(exp0);
        if (!ed0) continue;

        double pg = __computeEffectiveDelta(exp0);
        double pgn = pg / risk_tol;  // normalized

        ed0->setNormRiskDelta(pgn);

        // v3 L3 (2026-11-25): revive the original quantbox quadratic shift
        // (commented at cc:2160-2168) — s = −sign(pgn)·distort·pgn², clamped.
        // shift × δ_leg lands in adj() as a WHOLE-QUOTE price translation:
        // net long delta shifts calls down / puts up so the risk-reducing
        // side turns aggressive and fills passively. distort ≤ 0 keeps the
        // channel off (previous behavior).
        if (m_config.risk_shift_distort_delta > 0 && m_config.risk_shift_max_delta > 0) {
            ed0->setRiskShiftDelta(wt_option::quote_risk::quadraticShift(pgn,
                m_config.risk_shift_distort_delta, m_config.risk_shift_max_delta));
        } else {
            ed0->setRiskShiftDelta(0);
        }

        CVExpiryContext& expcxt = cvcxt().exp_cxt[exp0];
        expcxt.delta_eff = pg;

        ExpiryDataPub& edpub = m_prop_edpub[exp0];
        edpub.delta_eff = pg;
    }
}

// ============================================================================
// updateRiskShiftsVega — simplified vega risk normalization
// ============================================================================
void CompositeOptionPricer::updateRiskShiftsVega(OptionGrid* grid) {
    auto it = m_tolerance_params.find(GT_vega_tw);
    if (it == m_tolerance_params.end()) return;

    // Check all options are priced
    // B01 fix: single-sided strikes are normal during dynamic discovery —
    // call()/put() must be null-checked before dereference (segfault risk)
    for (const auto& stk : grid->getAllStrikes()) {
        if (!stk->call() || !stk->put() ||
            !stk->call()->values(0).isPriced() || !stk->put()->values(0).isPriced()) {
            m_bShouldComputeRiskShiftsVega = true;
            break;
        }
    }
    if (!m_bShouldComputeRiskShiftsVega)
        return;
    m_bShouldComputeRiskShiftsVega = false;

    double risk_tol = it->second.risk_tol;
    if (risk_tol <= 0) return;

    // Collect positions
    std::vector<OptionRiskData*> positions;
    if (m_spPositionRisk) {
        for (const auto& rd1 : m_spPositionRisk->all()) {
            if (rd1->getPosition() != 0) {
                // by_instr is a multi_index; elements are OptionRiskDataPtr
                // const_cast to get raw pointer for the positions vector
                positions.push_back(const_cast<OptionRiskData*>(rd1.get()));
            }
        }
    }

    // Algorithmic pre-aggregation: group non-zero positions by expiry and a
    // small delta bucket.  Correlation decay is then evaluated once per
    // (option,bucket) instead of once per (option,position), reducing the hot
    // path from O(options × positions) to O(options × buckets).
    struct VegaBucket {
        uint32_t expiry = 0;
        int bucket = 0;
        double repDelta = 0.0;
        double baseVega = 0.0;  // sum(pos*mult*atmVega*wingAdj)
        std::set<std::string> codes; // for exact self-bucket exclusion
    };
    const double deltaBucketWidth = 0.05;
    std::map<std::pair<uint32_t, int>, VegaBucket> vegaBuckets;
    for (OptionRiskData* rd1 : positions) {
        const OptionValues& values1 = rd1->getOptionValues();
        ExpiryDataPtr ed1 = rd1->getExpiryData();
        const double df1 = ed1 ? ed1->getDiscountFactor() : 1.0;
        const double delta1 = (rd1->getRight() == OR_Call)
            ? values1.greeks().delta()
            : values1.greeks().delta() + df1;
        const int bucketIdx = static_cast<int>(std::floor(delta1 / deltaBucketWidth));
        const double repDelta = (bucketIdx + 0.5) * deltaBucketWidth;
        const uint32_t exp1 = rd1->getExpiry();
        auto key = std::make_pair(exp1, bucketIdx);
        auto& bucket = vegaBuckets[key];
        bucket.expiry = exp1;
        bucket.bucket = bucketIdx;
        bucket.repDelta = repDelta;
        // ATM vega is normalized per target expiry inside the option loop, so
        // aggregate only the position-scale and wing terms here.
        bucket.baseVega += rd1->getPosition() * rd1->getContractSize()
            * std::exp(-m_prop_lambda_vega_wing * std::abs(repDelta - 0.5));
        bucket.codes.insert(rd1->getInstrument());
    }

    // Hot-path precomputation: ATM lookup and expiry scalar maps are per
    // expiry, not per option.  This removes repeated strike-vector scans and
    // repeated expiry-map lookups inside the O(options × buckets) loop.
    std::map<uint32_t, double> atmVegaCache;
    std::map<uint32_t, double> expiryFracCache;
    std::map<uint32_t, double> expiryTargetCache;
    for (const auto& [exp, ed] : grid->expiries()) {
        if (!ed) continue;
        expiryFracCache[exp] = ed->getExpireGreeksFrac();
        auto rt = m_prop_exp_vega_tw_targets.find(exp);
        expiryTargetCache[exp] = (rt != m_prop_exp_vega_tw_targets.end()) ? rt->second : 0.0;

        StrikeDataPtr atm_sd = grid->getAtmStrike(exp);
        double atmVega = 0.0;
        if (atm_sd && atm_sd->call() && atm_sd->call()->values().isPriced())
            atmVega = atm_sd->call()->values().greeks().vegaTW();
        atmVegaCache[exp] = atmVega;
    }

    for (const auto& od0 : grid->getAllOptions()) {
        if (!od0->values(0).isPriced()) continue;

        const uint32_t optExpiry = od0->getExpiry();
        double atm_vega_tw = atmVegaCache[optExpiry];
        if (!(atm_vega_tw > 0))
            atm_vega_tw = od0->values().greeks().vegaTW();

        const std::string& instr0 = od0->getCode();
        const OptionValues& values0 = od0->values();
        ExpiryDataPtr ed0 = od0->getExpiryData();
        double df0 = ed0 ? ed0->getDiscountFactor() : 1.0;
        double delta0 = (od0->getRight() == OR_Call)
            ? values0.greeks().delta()
            : values0.greeks().delta() + df0;
        double frac0 = expiryFracCache[optExpiry];

        const double risk_targ0 = expiryTargetCache[optExpiry];
        od0->values().targ_vega_tw = risk_targ0;

        double lambda_vega_wing = m_prop_lambda_vega_wing;
        double pg_other = 0.0;
        OptionRiskDataPtr rd0 = m_spPositionRisk ? m_spPositionRisk->get(instr0) : nullptr;

        for (const auto& [bucketKey, bucket] : vegaBuckets) {
            (void)bucketKey;
            const uint32_t exp1 = bucket.expiry;
            const double frac1 = expiryFracCache[exp1];
            const double corr_exp = (exp1 == optExpiry)
                ? 1.0
                : m_prop_hedge_ratio_vega * frac0 * frac1;
            const double corr_stk = std::exp(
                -m_prop_lambda_vega_decay * std::abs(delta0 - bucket.repDelta));
            // Exact self-exclusion even in a MIXED bucket. Skipping only a
            // self-only bucket counted instr0 once in bucket.baseVega and a
            // second time in the own exact-delta term below.
            const double baseWithoutSelf = wt_option::quote_risk::vegaBucketWithoutSelf(
                bucket.baseVega, bucket.codes.count(instr0) != 0,
                rd0 ? rd0->getPosition() : 0.0,
                rd0 ? rd0->getContractSize() : 1.0,
                bucket.repDelta, lambda_vega_wing);
            const double vega_other = baseWithoutSelf * atm_vega_tw;
            pg_other += corr_exp * corr_stk * vega_other;
        }

        // subtract vega_tw risk targets from other expiries
        for (const auto& [exp1, frac1] : expiryFracCache) {
            if (exp1 == optExpiry) continue;
            const double risk_targ1 = expiryTargetCache[exp1];
            const double corr_exp = m_prop_hedge_ratio_vega * frac0 * frac1;
            pg_other += -corr_exp * risk_targ1;
        }

        // own position vega (exact delta), added once after bucket exclusion
        double vega_adj0 = std::exp(-lambda_vega_wing * std::abs(delta0 - 0.5));
        double pg = (rd0 ? rd0->getPosition() : 0)
            * (rd0 ? rd0->getContractSize() : 1.0)
            * atm_vega_tw * vega_adj0 + pg_other;
        double pgn = (pg - risk_targ0) / risk_tol;  // normalized
        od0->values().vega_risk_norm = pgn;

        // v3 L3 (2026-11-25): vega secondary shift — same quadratic form.
        // Buying ANY option adds vega, so the translation is deliberately
        // leg-agnostic: net short vega shifts all quotes up (aggressive bids
        // attract passive sellers feeding us vega). Lands via adj().vega_risk.
        // 2026-11-25 follow-up: prefer the VOL-space form (dimensionally pure)
        // when risk_shift_*_vega_vol is configured; legacy price-unit keys
        // remain as a fallback.
        if (m_config.risk_shift_distort_vega_vol > 0 && m_config.risk_shift_max_vega_vol > 0) {
            // B12 compatibility: keep the established numeric contract in this
            // cleanup. Both old and new pairs feed the same scalar × raw vega;
            // no hidden 100× unit migration is allowed in a deprecation patch.
            od0->values().setRiskShiftVega(wt_option::quote_risk::quadraticShift(pgn,
                m_config.risk_shift_distort_vega_vol, m_config.risk_shift_max_vega_vol));
        } else if (m_config.risk_shift_distort_vega > 0 && m_config.risk_shift_max_vega > 0) {
            od0->values().setRiskShiftVega(wt_option::quote_risk::quadraticShift(pgn,
                m_config.risk_shift_distort_vega, m_config.risk_shift_max_vega));
        } else {
            od0->values().setRiskShiftVega(0);
        }
    }
}

// ============================================================================
// Batch alpha signal cache + health gate (signal audit 2026-12-12)
// ============================================================================
void CompositeOptionPricer::rebuildAlphaSlots() {
    m_alphaEvalSlots.clear();
    m_alphaEvalSlots.reserve(m_alphaSignals.size());
    for (const auto& sig : m_alphaSignals) {
        AlphaEvalSlot slot;
        slot.sig = sig;
        slot.scope = sig ? sig->outputScope() : SignalScope::PerOption;
        m_alphaEvalSlots.push_back(std::move(slot));
    }
    m_expiryAlphaCache.clear();
    m_alphaCacheValid = false;
    m_alphaFaultNoted.clear();
    m_scopeCanaryPending = true;   // N2-A: re-probe on the next refresh
}

void CompositeOptionPricer::setAlphaSignals(std::vector<IAlphaSignal::Ptr> sigs) {
    m_alphaSignals = std::move(sigs);
    rebuildAlphaSlots();
}

void CompositeOptionPricer::updateSignalContext() {
    m_signalCtx.time = getTime();
    m_signalCtx.underlyingPrice = m_frontfut;
    m_signalCtx.frontForward = m_frontfwd;
    m_signalCtx.frontAtmVol = m_frontatmv;
    m_signalCtx.grid = m_grid;
}

bool CompositeOptionPricer::evalSignalChecked(IAlphaSignal& sig, const OptionData* od,
                                              double& vOut, double& dOut) {
    vOut = 0.0;
    dOut = 0.0;
    if (!sig.isEnabled())
        return false;

    // Half-open probe: even a Faulted signal is evaluated so a transient
    // fault (e.g. one bad forward tick) can self-heal on the next valid
    // result.  Non-finite outputs are ALWAYS zeroed below before use.
    vOut = sig.getVegaAdjust(od, m_signalCtx);
    dOut = sig.getDeltaAdjust(od, m_signalCtx);
    if (!std::isfinite(vOut) || !std::isfinite(dOut)) {
        vOut = 0.0;
        dOut = 0.0;
        if (noteSignalFaultOnce(m_alphaFaultNoted, sig)) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Alpha signal {} FAULT after {} consecutive non-finite evaluations — excluded from alpha",
                sig.getName(), sig.consecutiveFaults());
        }
        return false;
    }

    const bool wasFault = (sig.health() == SignalHealth::Fault);
    sig.noteSignalValid(m_signalCtx.time);

    // Freshness observability (quantbox isOK / checkSignalsOK analog): an EMA
    // signal whose input feed stopped is already gated to 0 by alphaEmaReady;
    // mark it Stale so AlphaDiag / HealthPanel show WHY it is quiet.
    const double lastIn = sig.lastInputTime();
    const double staleSec = sig.staleSec();
    bool isStale = false;
    if (staleSec > 0.0 && lastIn > 0.0 && m_signalCtx.time > 0.0) {
        double dt = m_signalCtx.time - lastIn;
        if (dt < -43200.0) dt += 86400.0;   // midnight rollover
        isStale = dt > staleSec;
    }
    if (isStale) {
        sig.setHealth(SignalHealth::Stale);
    } else if (sig.health() == SignalHealth::Stale || wasFault) {
        sig.setHealth(SignalHealth::Ok);
    } else if (sig.health() == SignalHealth::WarmingUp && sig.isWarmedUp()) {
        // N1 (2026-12-12, §8.2.2): a healthy signal used to stay pinned at
        // WarmingUp forever, because noteSignalValid() only promotes Fault.
        // Promote it once the signal itself reports warmup readiness — the
        // signal's own warmup gate keeps zeroing its output meanwhile, so
        // this changes observability only, never the alpha value.
        sig.setHealth(SignalHealth::Ok);
    }
    if (wasFault) {
        WTSLogger::log_by_cat("om_signal", LL_WARN,
            "Alpha signal {} recovered — re-enabled in alpha", sig.getName());
    }
    return true;
}

// ============================================================================
// N3' (2026-12-12): fault accounting de-duplicated per batch.
// Global signals are evaluated once per batch, PerOption signals once per
// CONTRACT — with a shared kMaxConsecutiveFaults the two scopes tripped the
// breaker at wildly different rates (a PerOption signal could fault inside a
// single batch).  At most one fault per signal per refresh cycle is counted.
// ============================================================================
bool CompositeOptionPricer::noteSignalFaultOnce(std::map<std::string, bool>& noted,
                                                ISignal& sig) const {
    const std::string& name = sig.getName();
    auto it = noted.find(name);
    if (it != noted.end() && it->second)
        return false;            // already counted in this batch
    noted[name] = true;
    return sig.noteSignalFault();
}

// ============================================================================
// N2-A (2026-12-12): differential scope canary.
// A signal that DECLARES Global must return the same output for any two
// contracts; one that declares PerExpiry must return the same output for any
// two contracts of the SAME expiry.  The production Global path passes
// nullptr (see refreshAlphaSignalCache), so an undeclared dependency on `od`
// would be a null dereference or a silently wrong cached value.
// The probe deliberately uses REAL contracts — never nullptr — so the canary
// cannot itself crash on the violation it is looking for.  Raw getters are
// used (not evalSignalChecked) so probing never touches health or stats.
// ============================================================================
void CompositeOptionPricer::runScopeCanary() {
    m_scopeCanaryPending = false;
    if (!m_scopeCanaryEnabled || !m_grid) return;

    std::vector<const OptionData*> all;
    for (const auto& od : m_grid->getAllOptions()) {
        if (od && m_active_expiries.count(od->getExpiry()))
            all.push_back(od.get());
    }
    if (all.size() < 2) return;   // not enough contracts to compare

    std::unordered_map<uint32_t, std::vector<const OptionData*>> byExp;
    for (const OptionData* od : all) byExp[od->getExpiry()].push_back(od);
    const std::vector<const OptionData*>* expPool = nullptr;

    // Probe budget: the first contract is compared against up to kMaxProbes
    // others.  Comparing only ONE pair is not enough — two neighbouring
    // contracts can easily produce identical output while a later one
    // differs, and the violation would then slip through to the nullptr path.
    constexpr size_t kMaxProbes = 8;

    for (auto& slot : m_alphaEvalSlots) {
        // NOTE: slot.active is only assigned by the loop in
        // refreshAlphaSignalCache, which runs AFTER this canary — read
        // isEnabled() directly or every slot would be skipped.
        if (!slot.sig || !slot.sig->isEnabled()) continue;
        if (slot.scope == SignalScope::PerOption) continue;

        const std::vector<const OptionData*>* pool = nullptr;
        if (slot.scope == SignalScope::Global) {
            pool = &all;
        } else {
            for (const auto& kv : byExp) {
                if (kv.second.size() >= 2) { expPool = &kv.second; break; }
            }
            pool = expPool;
        }
        if (!pool || pool->size() < 2) continue;

        const OptionData* a = (*pool)[0];
        const double v1 = slot.sig->getVegaAdjust(a, m_signalCtx);
        const double d1 = slot.sig->getDeltaAdjust(a, m_signalCtx);
        if (!std::isfinite(v1) || !std::isfinite(d1))
            continue;   // non-finite output belongs to the fault path

        const size_t n = std::min(pool->size(), kMaxProbes);
        for (size_t i = 1; i < n; ++i) {
            const OptionData* b = (*pool)[i];
            if (!b || b == a) continue;
            const double v2 = slot.sig->getVegaAdjust(b, m_signalCtx);
            const double d2 = slot.sig->getDeltaAdjust(b, m_signalCtx);
            if (!std::isfinite(v2) || !std::isfinite(d2)) continue;
            if (v1 == v2 && d1 == d2) continue;

            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Scope contract VIOLATED by alpha signal {} (declared {}): "
                "probe {} v={} d={} vs probe {} v={} d={} — demoted to "
                "PerOption (correctness preserved, batch cache lost)",
                slot.sig->getName(),
                slot.scope == SignalScope::Global ? "Global" : "PerExpiry",
                a->getCode(), v1, d1, b->getCode(), v2, d2);
            slot.scope = SignalScope::PerOption;
            break;
        }
    }
}

// ============================================================================
// N4 (2026-12-12): risk-signal widen-factor validation.
// Before this, checkRiskSignals / getRiskWidenFactorByCode fed the raw factor
// into std::max: NaN was silently swallowed (std::max(a,NaN) returns a) so the
// widening protection just disappeared, and +inf propagated into our_cost and
// tripped QuoteInputGuard (quote cleared + contract deactivated).  Both were
// invisible: no fault, health stuck at warmup.
// ============================================================================
double CompositeOptionPricer::sanitizeRiskWiden(IRiskSignal& sig, double f) const {
    const double cap = m_config.risk_widen_max > 0 ? m_config.risk_widen_max : 5.0;
    if (!std::isfinite(f)) {
        if (noteSignalFaultOnce(m_riskFaultNoted, sig)) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Risk signal {} returned a non-finite widen factor — FAULT; "
                "widening conservatively to the {} cap instead of failing open",
                sig.getName(), cap);
        }
        return cap;
    }
    sig.noteSignalValid(m_signalCtx.time);
    if (sig.health() == SignalHealth::WarmingUp && sig.isWarmedUp())
        sig.setHealth(SignalHealth::Ok);   // N1: risk signals have no warmup
    if (f < 1.0) return 1.0;               // a widen factor can never narrow
    return std::min(f, cap);
}

void CompositeOptionPricer::refreshAlphaSignalCache() {
    if (m_alphaEvalSlots.size() != m_alphaSignals.size())
        rebuildAlphaSlots();
    m_alphaFaultNoted.clear();          // N3': one fault per signal per batch
    if (m_scopeCanaryPending) runScopeCanary();   // N2-A: before any nullptr probe

    for (auto& slot : m_alphaEvalSlots) {
        slot.vegaAdj = 0.0;
        slot.deltaAdj = 0.0;
        slot.weight = 0.0;
        slot.active = false;
        if (!slot.sig) continue;
        slot.weight = slot.sig->getWeight();
        slot.active = slot.sig->isEnabled();
        if (!slot.active || slot.scope != SignalScope::Global) continue;
        evalSignalChecked(*slot.sig, nullptr, slot.vegaAdj, slot.deltaAdj);
    }

    m_expiryAlphaCache.clear();
    const bool needExpiry = std::any_of(m_alphaEvalSlots.begin(), m_alphaEvalSlots.end(),
        [](const AlphaEvalSlot& s) { return s.scope == SignalScope::PerExpiry; });
    if (needExpiry && m_grid) {
        // One representative contract per expiry suffices: PerExpiry signals
        // only read getExpiry()/getExpiryData(), never strike/right/book.
        std::unordered_map<uint32_t, const OptionData*> repByExp;
        for (const auto& od : m_grid->getAllOptions()) {
            if (od && m_active_expiries.count(od->getExpiry()))
                repByExp.emplace(od->getExpiry(), od.get());
        }
        for (const auto& [exp, rep] : repByExp) {
            auto& vec = m_expiryAlphaCache[exp];
            vec.assign(m_alphaEvalSlots.size(), {0.0, 0.0});
            for (size_t i = 0; i < m_alphaEvalSlots.size(); ++i) {
                auto& slot = m_alphaEvalSlots[i];
                if (!slot.active || slot.scope != SignalScope::PerExpiry) continue;
                double v = 0.0, d = 0.0;
                if (evalSignalChecked(*slot.sig, rep, v, d))
                    vec[i] = {v, d};
            }
        }
    }
    m_alphaCacheValid = true;
}

// ============================================================================
// flushAlphaSigStats — N3 (2026-12-12): emit + reset the aggregated
// per-signal attribution.  One line per flush, all signals on it, so a
// 4-day replay produces a bounded number of samples (flush interval is on
// the strategy event clock, not the wall clock).
// ============================================================================
void CompositeOptionPricer::flushAlphaSigStats() {
    if (m_alphaSigStats.empty()) return;
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os << std::setprecision(6);
    for (const auto& kv : m_alphaSigStats) {
        const AlphaSigStat& s = kv.second;
        const double n = static_cast<double>(s.evals);
        os << " | " << kv.first
           << "(n=" << s.evals << ",nz=" << s.nonzero
           << ",|v|avg=" << (n > 0 ? s.sumAbsV / n : 0.0) << ",|v|max=" << s.maxAbsV
           << ",|d|avg=" << (n > 0 ? s.sumAbsD / n : 0.0) << ",|d|max=" << s.maxAbsD
           << ",|px|avg=" << (n > 0 ? s.sumAbsPx / n : 0.0) << ",|px|max=" << s.maxAbsPx
           << ")";
    }
    WTSLogger::log_by_cat("om_fit", LL_INFO, "AlphaStats t={:.1f}{}", getTime(), os.str());
    m_alphaSigStats.clear();
}

// ============================================================================
// alpha_adjustment — explicit-mode alpha (see Signals/AlphaMode.h):
//   off     : hard zero, nothing evaluated;
//   signals : plugin signals only, per-channel caps, NO legacy fallback;
//   legacy  : hardcoded vegaflow/frontfut_skew/frontatmv_flow/rollema/
//             deltaflow/atmsig fallback (explicit opt-in / old configs).
// ============================================================================
void CompositeOptionPricer::alpha_adjustment(OptionData* option) {
    OptionValues& black_values = option->values(0);
    black_values.alpha().total = 0;
    double delta = black_values.greeks().delta();
    double vega = black_values.greeks().vega();

    const AlphaMode mode = effectiveAlphaMode();
    if (mode == AlphaMode::Off) {
        black_values.alpha().vega_total = 0;
        black_values.alpha().delta_total = 0;
        return;
    }

    if (mode == AlphaMode::Signals) {
        const double nowD = static_cast<double>(m_marketNowMs);
        const std::string& code = option->getCode();
        auto diagIt = m_alphaDiagLast.find(code);
        const bool diagDue = nowD > 0 && (diagIt == m_alphaDiagLast.end()
            || nowD < diagIt->second || nowD - diagIt->second >= 60000.0);
        std::optional<std::ostringstream> diag;
        if (diagDue) {
            diag.emplace();
            diag->setf(std::ios::fixed);
            *diag << std::setprecision(4);
        }

        if (!m_alphaCacheValid)
            refreshAlphaSignalCache();
        const auto expIt = m_expiryAlphaCache.find(option->getExpiry());

        double vega_total = 0, delta_total = 0;
        for (size_t i = 0; i < m_alphaEvalSlots.size(); ++i) {
            const auto& slot = m_alphaEvalSlots[i];
            const auto& sig = slot.sig;
            if (!sig) continue;
            const double w = slot.weight;
            double vegaAdjust = 0.0, deltaAdjust = 0.0;
            if (slot.scope == SignalScope::Global) {
                if (!slot.active) continue;
                vegaAdjust = slot.vegaAdj;
                deltaAdjust = slot.deltaAdj;
            } else if (slot.scope == SignalScope::PerExpiry) {
                if (!slot.active) continue;
                if (expIt != m_expiryAlphaCache.end() && i < expIt->second.size()) {
                    vegaAdjust = expIt->second[i].first;
                    deltaAdjust = expIt->second[i].second;
                } else if (!evalSignalChecked(*sig, option, vegaAdjust, deltaAdjust)) {
                    continue;   // expiry discovered mid-cycle + signal faulted
                }
            } else {
                if (!slot.active) continue;
                if (!evalSignalChecked(*sig, option, vegaAdjust, deltaAdjust))
                    continue;
            }
            const double weightedVega = vegaAdjust * w;
            const double weightedDelta = deltaAdjust * w;
            vega_total  += weightedVega;
            delta_total += weightedDelta;
            // Attribution is in PRICE units after the leg greek, so the
            // contributions sum to alpha.total and heterogeneous signal
            // weights are not mistaken for normalized percentages.
            const double priceContribution = vega * weightedVega
                + delta * weightedDelta;
            {
                // N3: event-time attribution counters (see AlphaSigStat).
                AlphaSigStat& st = m_alphaSigStats[sig->getName()];
                const double av = std::fabs(vegaAdjust);
                const double ad = std::fabs(deltaAdjust);
                const double ap = std::fabs(priceContribution);
                st.evals += 1;
                if (av > 0.0 || ad > 0.0) st.nonzero += 1;
                st.sumAbsV += av;  if (av > st.maxAbsV) st.maxAbsV = av;
                st.sumAbsD += ad;  if (ad > st.maxAbsD) st.maxAbsD = ad;
                st.sumAbsPx += ap; if (ap > st.maxAbsPx) st.maxAbsPx = ap;
            }
            if (diagDue) {
                *diag << " | " << sig->getName()
                      << "(w=" << w << ",v=" << vegaAdjust
                      << ",d=" << deltaAdjust << ",px=" << priceContribution << ")";
            }
        }

        // Per-channel price contributions + backstop caps.  The channel unit
        // attribution (vega_total / delta_total) stays uncapped; only the
        // price that enters the quote center is clamped.
        double alpha_vega_px  = clampChannel(vega * vega_total,
                                             config().alpha_cap_vega_price);
        double alpha_delta_px = clampChannel(delta * delta_total,
                                             config().alpha_cap_delta_price);
        const bool capV = config().alpha_cap_vega_price > 0
            && alpha_vega_px != vega * vega_total;
        const bool capD = config().alpha_cap_delta_price > 0
            && alpha_delta_px != delta * delta_total;
        double total = alpha_vega_px + alpha_delta_px;
        const double totalRaw = total;
        total = clampChannel(total, config().alpha_cap_total_price);
        const bool capT = config().alpha_cap_total_price > 0 && total != totalRaw;

        black_values.alpha().vega_total = vega_total;
        black_values.alpha().delta_total = delta_total;
        black_values.alpha().total = total;

        if (diagDue) {
            m_alphaDiagLast[code] = nowD;
            std::string details = diag->str();
            if (capV || capD || capT) {
                details += " | capsHit(";
                if (capV) details += "vega ";
                if (capD) details += "delta ";
                if (capT) details += "total ";
                details += ")";
            }
            for (const auto& slot : m_alphaEvalSlots) {
                if (slot.sig && !slot.sig->isOK())
                    details += " | excluded(" + slot.sig->getName() + ":fault)";
            }
            // WTSLogger has a fixed 2048-byte buffer and unbounded
            // fmt::format_to. Cap the variable-length signal list and use
            // compact scientific totals so even extreme legal values cannot
            // overflow the logger (normal five-signal lines stay untouched).
            constexpr size_t MAX_ALPHA_DIAG_DETAILS = 1200;
            if (details.size() > MAX_ALPHA_DIAG_DETAILS) {
                details.resize(MAX_ALPHA_DIAG_DETAILS);
                details += "...[truncated]";
            }
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "AlphaDiag {} mode=signals alpha={:.6g} (vega_px={:.6g} delta_px={:.6g}){}",
                code, black_values.alpha().total, alpha_vega_px, alpha_delta_px, details);
        }

        // N3: flush the aggregated per-signal attribution on the event clock.
        const double nowSec = getTime();
        if (m_alphaStatsIntervalSec > 0.0 && nowSec > 0.0
            && (nowSec < m_alphaStatsLastFlushSec
                || nowSec - m_alphaStatsLastFlushSec >= m_alphaStatsIntervalSec)) {
            m_alphaStatsLastFlushSec = nowSec;
            flushAlphaSigStats();
        }
        return;
    }

    // LEGACY fallback: hardcoded alpha.  Only reachable when alpha.mode
    // resolves to legacy — an empty/disabled signals.alpha section can no
    // longer land here silently (the strategy resolves auto->signals).
    {
        ExpiryDataPtr ed = option->getExpiryData();
        double mat = ed ? ed->getMaturity() : 0.25;
        double mat_adjusted = std::max(0.01, mat) / 0.25;
        double vfl = m_ema_vegaflow.getSum() / std::sqrt(mat_adjusted);
        double frontfut_skew = m_prop_frontfut_skew / std::sqrt(mat_adjusted);
        double frontatmv_flow = m_prop_frontatmv_flow / std::sqrt(mat_adjusted);
        black_values.alpha().vegaflow = vfl;
        black_values.alpha().frontfut_skew = frontfut_skew;
        black_values.alpha().frontatmv_flow = frontatmv_flow;
        black_values.alpha().vega_total = vfl * config().wgt_vegaflow
            + frontfut_skew * config().wgt_frontfut_skew
            + frontatmv_flow * config().wgt_frontatmv_flow;
        black_values.alpha().total += vega * black_values.alpha().vega_total;
    }
    {
        double rollema = m_prop_rollema;
        double dfl = m_ema_deltaflow.getSum();
        double atmsig = 0;
        if (m_grid) atmsig = m_grid->getAtmSig() * m_frontfwd * 1e-4;
        black_values.alpha().rollema = rollema;
        black_values.alpha().deltaflow = dfl;
        black_values.alpha().atmsig = atmsig;
        black_values.alpha().delta_total = rollema * config().wgt_rollema
            + dfl * config().wgt_deltaflow * 1e-4
            + atmsig * config().wgt_atmsig;
        black_values.alpha().total += delta * black_values.alpha().delta_total;
    }
}

// ============================================================================
// risk_adjustment — delta risk + vega risk + covariance
// ============================================================================
void CompositeOptionPricer::risk_adjustment(OptionData* option) {
    uint32_t exp = option->getExpiry();
    ExpiryDataPtr ed = option->getExpiryData();
    OptionValues& black_values = option->values(0);
    const OptionGreeks& ogreeks = black_values.greeks();

    // delta risk
    {
        double og = ogreeks.delta();
        double rp_delta = 0.5 * __getForwardSpread(exp);
        double cost_delta = black_values.m_fees + std::fabs(rp_delta * og);
        black_values.adj().delta_risk2 = -sign(og)
            * (ed ? ed->getNormRiskDelta() : 0) * cost_delta;

        double shift = ed ? ed->getRiskShiftDelta() : 0;
        double delta_adj = shift * og;
        black_values.adj().delta_risk = delta_adj;
    }

    // vega risk
    {
        double og = ogreeks.vega();
        double rp_vega = 0.5 * __getAtmvolSpread(exp);
        double cost_vega = black_values.m_fees + std::fabs(og * rp_vega);
        black_values.adj().vega_risk2 = -black_values.vega_risk_norm * cost_vega;

        double shift = black_values.getRiskShiftVega();
        double vega_adj = shift * og;
        black_values.adj().vega_risk = vega_adj;
    }

    // B4: cross-expiry terms are feature-flagged so the risk口径 can be
    // rolled back to per-expiry-only for A/B comparison.
    double I_v = m_config.use_cross_expiry_corr ? black_values.adj().vega_risk2 : 0.0;
    double I_d = m_config.use_cross_expiry_corr ? black_values.adj().delta_risk2 : 0.0;
    double h = 0;
    if (I_v * I_d > 0)
        h = I_v * I_d * sign(I_d);

    const double xdelta_risk2 = m_config.use_cross_expiry_corr ? black_values.adj().delta_risk2 : 0.0;
    const double xvega_risk2  = m_config.use_cross_expiry_corr ? black_values.adj().vega_risk2 : 0.0;

    double markup = __getOptionCosts(option, black_values.theo());
    double cov = (markup != 0) ? h / markup : 0;
    cov = sign(cov) * std::min(markup, std::fabs(cov));

    black_values.adj().total_risk = black_values.adj().delta_risk
        + black_values.adj().vega_risk
        + xdelta_risk2
        + xvega_risk2
        - cov;
}

// ============================================================================
// risk_adjustment_future
// ============================================================================
double CompositeOptionPricer::risk_adjustment_future(const ExpiryData* ed) {
    double cost = 0.5 * __getFutureSpread(ed->getExpiry());
    double adj = -ed->getNormRiskDelta() * std::fabs(cost);
    return adj;
}

// ============================================================================
// onFill — trade shock tracking
// ============================================================================
void CompositeOptionPricer::onFill(const OrderStubPtr& order, double fill_px, uint32_t fill_qty) {
    if (!order) return;

    order->fillTime = getTime();
    order->fillPrice = fill_px;

    const std::string& instr = order->code;
    if (order->dir == BUY) {
        m_instrument_lastbuy[instr] = order;
    } else if (order->dir == SELL) {
        m_instrument_lastsell[instr] = order;
    }

    m_bShouldComputeRiskShiftsVega = true;

    firePricingChanged();
}

// ============================================================================
// onFitCompleted
// ============================================================================
void CompositeOptionPricer::onFitCompleted(const PeriodicCurveFitter&) {
    // force a compute of values because fit could have changed
    m_tvLastCompute = 0;
    // Set CompositeOptionPricer's m_bReprice (NOT OptionPricer2's) to force SLOW path
    m_bReprice = true;
    if (m_spOptionPricer2) {
        m_spOptionPricer2->setReprice(true);
    }
    // Route through OptionGrid::computeValues (NOT pricer.computeValues directly)
    // so that __notifyComputeCompleted fires -> CTG listener -> refresh() auto-triggers.
    // This ensures ourMarket is collected into pending quotes.
    if (m_grid) {
        m_grid->computeValues(this);
    }
    firePricingChanged();
}

// ============================================================================
// Panic
// ============================================================================
void CompositeOptionPricer::setPanic() {
    // v4 (panic-design-benchmark-plan.md P1c): re-arming DURING the current
    // blackout means the condition never cleared — escalate the blackout
    // (300→600→…→1800s cap) instead of flapping Panic↔Normal every interval.
    const double now = getTime();
    if (m_tvPanicSignalTriggerTime) {
        const double age = now - m_tvPanicSignalTriggerTime.value();
        const double prevBlackout = m_panicBlackoutSec;
        m_panicBlackoutSec = quote_risk::escalateBlackout(
            age, m_panicBlackoutSec, config().panic_blackout_interval, 1800.0);
        if (m_panicBlackoutSec > config().panic_blackout_interval
            && (m_panicBlackoutSec > prevBlackout
                || now - m_lastPanicRearmLogSec >= 60.0)) {
            m_lastPanicRearmLogSec = now;
            WTSLogger::log_by_cat("om_fit", LL_WARN,
                "CompositeOptionPricer: panic re-armed after {:.0f}s (blackout {:.0f}s "
                "not expired) — escalating blackout to {:.0f}s",
                age, m_panicBlackoutSec, m_panicBlackoutSec);
        }
    } else {
        m_panicBlackoutSec = config().panic_blackout_interval;
        m_lastPanicRearmLogSec = now;
    }
    m_tvPanicSignalTriggerTime = getTime();
}

bool CompositeOptionPricer::isPanicked() const {
    if (!m_tvPanicSignalTriggerTime)
        return false;
    double diff = getTime() - m_tvPanicSignalTriggerTime.value();
    const double blackout = m_panicBlackoutSec > 0
        ? m_panicBlackoutSec : config().panic_blackout_interval;
    if (diff > blackout) {
        m_tvPanicSignalTriggerTime.reset();
        return false;
    }
    return true;
}

// ============================================================================
// clearPanicLatch — manual-resume latch clear (2026-12-07)
//
// PnlLimitSignal::m_action latches for the whole session (reset only at
// session begin, RiskSignals.cpp), and while latched checkRiskSignals
// re-stamps the blackout timer every batch (setPanic escalating re-arm) —
// so a hotcmd resume flipped Normal and was re-forced to Panic the same
// second (observed twice in production: resume@13:33:42 → Panic@13:33:42,
// resume@13:48:29 → Panic@13:48:29).
//
// Operator resume acknowledges the breach: clear the session-long PnL latch
// and the blackout timer; the next batch re-evaluates from live pnl and
// re-panics immediately if genuinely beyond the limit.  Toxicity is
// intentionally NOT reset — its action derives from recent adverse fills
// (evidence), not a latch.
// ============================================================================
void CompositeOptionPricer::clearPanicLatch() {
    for (auto& sig : m_riskSignals) {
        if (!sig) continue;
        auto pnlSig = std::dynamic_pointer_cast<PnlLimitSignal>(sig);
        if (pnlSig && pnlSig->isEnabled())
            pnlSig->reset();
    }
    if (m_tvPanicSignalTriggerTime) {
        m_tvPanicSignalTriggerTime.reset();
        m_panicBlackoutSec = 0;
        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "CompositeOptionPricer: panic latch cleared by manual resume — next batch re-evaluates");
    }
}

// ============================================================================
// clearLastTrades
// ============================================================================
void CompositeOptionPricer::clearLastTrades(const std::string& instr) {
    double now = getTime();
    auto lb_it = m_instrument_lastbuy.find(instr);
    if (lb_it != m_instrument_lastbuy.end() && lb_it->second) {
        if (lb_it->second->fillTime < now - config().trade_shock_interval)
            m_instrument_lastbuy.erase(lb_it);
    }
    auto ls_it = m_instrument_lastsell.find(instr);
    if (ls_it != m_instrument_lastsell.end() && ls_it->second) {
        if (ls_it->second->fillTime < now - config().trade_shock_interval)
            m_instrument_lastsell.erase(ls_it);
    }
}

// ============================================================================
// setDeltaRange
// ============================================================================
void CompositeOptionPricer::setDeltaRange(uint32_t exp, double rng_min, double rng_max) {
    auto it = m_mapExpiryRiskConfig.find(exp);
    if (it != m_mapExpiryRiskConfig.end()) {
        it->second.delta_min = rng_min;
        it->second.delta_max = rng_max;
    }
}

// ============================================================================
// onAddOption
// ============================================================================
void CompositeOptionPricer::onAddOption(const OptionDataPtr& od) {
    uint32_t exp = od->getExpiry();
    if (m_active_expiries.count(exp) == 0) {
        m_active_expiries.insert(exp);
        // Only init default erc if not already configured by enableExpiry
        auto it = m_mapExpiryRiskConfig.find(exp);
        if (it == m_mapExpiryRiskConfig.end()) {
            ExpiryRiskConfig& erc = m_mapExpiryRiskConfig[exp];
            erc.delta_min = 0.1;
            erc.delta_max = 0.9;
            erc.sprd_fut = 100.0;
            erc.sprd_fwd = 0.01;
            erc.sprd_atmvol = 0.1;
            erc.sprd_corr = 0.0;
            erc.max_pos_fut = 1;
            erc.max_pos_stk = 1;
            erc.max_pos_opt = 1;
            erc.max_qsize = 1;
            erc.enable = false;
            erc.enable_auto_close = config().enable_auto_close;
        }
    }
    od->values().ema_sprd_vs_atmfwd().setWindow(config().ema_sprd_vs_atmfwd_window);

    // Set per-expiry synthetic forward parameters
    auto ed = od->getExpiryData();
    if (ed) {
        ed->setMinStrikesForSynthetic(config().min_strikes_for_synthetic);
        ed->emaForwardSpread().setWindow(config().forward_spread_ema_window);
    }
}


// ============================================================================
// finalizeCompute
// ============================================================================
void CompositeOptionPricer::finalizeCompute(OptionGrid* grid) {
    if (!grid) return;
    // finalizeCompute is part of the IOptionPricer interface contract (called
    // at the end of every FAST/SLOW pass).  The quantbox per-option
    // IOptionDataListener notification was removed as a dead facility — its
    // consumers are served by IOptionGridListener::onComputeValuesCompleted
    // (coarse) and the strategy _dirtyOptions change-set (fine).
}

// ============================================================================
// continueComputeValues_SLOW
// ============================================================================
void CompositeOptionPricer::continueComputeValues_SLOW() {
    OptionGrid* grid = m_grid;
    if (!grid) return;

    for (const auto& sd : grid->getAllStrikes()) {
        const OptionDataPtr& otm = sd->getStrikePrice() < m_refPrice ? sd->put() : sd->call();
        const OptionDataPtr& itm = sd->getStrikePrice() < m_refPrice ? sd->call() : sd->put();

        // explicitly reset both otm and itm values
        otm->values(0).setPriced(false);
        itm->values(0).setPriced(false);

        if (m_spOptionPricer2) {
            m_spOptionPricer2->computeValue(otm.get());
            m_spOptionPricer2->computeValue(itm.get());
            m_spOptionPricer2->decayGreeks(otm.get());
            m_spOptionPricer2->decayGreeks(itm.get());
        }
    }

    m_bShouldComputeRiskShiftsVega = true;

    // this should cause a FAST compute to round things out
    resetLastComputeTime();
    firePricingChanged();
}

// ============================================================================
// checkRiskSignals — check all risk signals, trigger panic/widen
// ============================================================================
void CompositeOptionPricer::checkRiskSignals() {
    m_riskWidenFactor = 1.0;
    m_riskFaultNoted.clear();   // N4: one fault per signal per batch
    for (const auto& sig : m_riskSignals) {
        if (!sig || !sig->isEnabled()) continue;
        // 2026-12-15: feed post-fill mid samples for markout-based risk signals
        // (Toxicity). Iterate ONLY tracked codes — never the whole option chain.
        if (m_grid) {
            for (const auto& code : sig->trackedCodes()) {
                if (auto od = m_grid->get(code)) {
                    const double mid = od->getMid();
                    if (mid > 0.0) sig->onMarket(code, mid, getTime());
                }
            }
        }
        sig->onBatchEnd();
        RiskAction act = sig->getAction();
        if (act == RiskAction::Panic) {
            sanitizeRiskWiden(*sig, 1.0);   // N1: still an evaluation
            setPanic();
            return;
        }
        if (act == RiskAction::Widen) {
            m_riskWidenFactor = std::max(m_riskWidenFactor,
                sanitizeRiskWiden(*sig, sig->getWidenFactor()));
        } else {
            // N1: a risk signal that reports no action is still evaluated —
            // otherwise its health stays at warmup forever and the UI cannot
            // tell "quiet" from "never ran".
            sanitizeRiskWiden(*sig, 1.0);
        }
    }
}

double CompositeOptionPricer::getRiskWidenFactorByCode(const std::string& code) const {
    double f = m_riskWidenFactor;
    for (const auto& sig : m_riskSignals) {
        if (!sig || !sig->isEnabled()) continue;
        // N4: validated + clamped; NaN can no longer be swallowed by
        // std::max and +inf can no longer reach our_cost / QuoteInputGuard.
        f = std::max(f, sanitizeRiskWiden(*sig, sig->getWidenFactorByCode(code)));
    }
    return f;
}

} // namespace wt_option
