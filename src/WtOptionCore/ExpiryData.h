/*!
 * \file ExpiryData.h
 * \brief Per-expiry data: calendar, forward, vol curve, maturity
 * 
 * Migrated from quantbox optioncore/ExpiryData.h (177 lines).
 * Business logic preserved: maturity calc, forward theo, intraday fraction.
 * Framework deps replaced: ExchangeCalendar → IBaseDataMgr, ClockMonitor → TimeUtils,
 * IPriceProvider → double, MarketDataContext → deleted.
 */
#pragma once

#include "optioncoretypes.h"
#include "OptionGreeks.h"
#include <map>
#include <memory>
#include <string>
#include <set>
#include <utility>
#include <vector>
#include <cmath>
#include <cstdint>

// Forward declarations for WT types
namespace wtp {
    class WTSSessionInfo;
}

// EMAFilter is defined in OptionValues.h — must include BEFORE namespace
#include "OptionValues.h"

namespace wt_option {

class IVolCurve;
using IVolCurvePtr = std::shared_ptr<IVolCurve>;
class UnderlyingTradingData;  // forward declare — hedge trading data

class ExpiryData {
public:
    ExpiryData(uint32_t expiry, const std::string& optionProduct);

    // Expiry
    uint32_t getExpiry() const { return m_expiry; }
    const std::string& getOptionProduct() const { return m_optionProduct; }

    // Trading calendar — single static source: weekends + holidays.json (m_holidays).
    // 2026-12-15: IBaseDataMgr dynamic path removed (was always null in production).
    void setSessionInfo(wtp::WTSSessionInfo* sessInfo) { m_sessionInfo = sessInfo; }
    void setStdPID(const std::string& pid) { m_stdPID = pid; }
    void setHolidays(const std::set<uint32_t>* holidays) { m_holidays = holidays; }

    void updateDaysToExpiration(uint32_t currentDate, uint32_t expirationDate);

    int32_t daysToExpiry() const { return m_daysToExpiration; }
    int32_t bdaysToExpiry() const { return m_bdaysToExpiration; }
    uint32_t getExpirationDate() const { return m_expirationDate; }

    // Rates
    void setRiskFreeRate(double r);
    double getRiskFreeRate() const { return m_riskFreeRate; }
    double getDiscountFactor() const { return m_discountFactor; }
    void setRepoRate(double r) { m_repoRate = r; }
    double getRepoRate() const { return m_repoRate; }

    // Forward
    double getForwardTheo(double spot) const;
    void setForward(double fwd) { m_fwd = fwd; }
    double getForward() const { return m_fwd; }

    // Synthetic forward (from put-call parity) + forward spread signal
    void setSyntheticForward(double synFwd, double underlyingPrice, double time);
    double getForwardSpread() const { return m_forwardSpread; }
    EMAFilter& emaForwardSpread() { return m_emaForwardSpread; }

    // P1-c: per-strike parity synthetic forwards {strike, synForward}, sorted
    // by strike, refreshed each __getBestSyntheticPrice pass.  OptionPricer2
    // interpolates them for a per-strike forward instead of the single-point
    // ATM-forward approximation (use_sprd_vs_atmfwd primary path).
    void setSynForwardPoints(std::vector<std::pair<double, double>> pts)
    { m_synFwdPoints = std::move(pts); }
    const std::vector<std::pair<double, double>>& synForwardPoints() const
    { return m_synFwdPoints; }

    // Min strikes for put-call parity (configurable, default 1 to match quantbox:
    // only needs 1 valid contributor (option pair OR future) to compute forward)
    void setMinStrikesForSynthetic(int n) { m_minStrikesForSynthetic = n; }
    int getMinStrikesForSynthetic() const { return m_minStrikesForSynthetic; }
    /// P1 (2026-11-18): when m_minStrikesForSynthetic < 0 the synthetic-forward
    /// gate LINKS to the vol-fit good-points gate (same {days: points} table),
    /// so a 1-point forward can no longer race ahead of a 15-point fit and
    /// price on the degenerate seed curve.
    void setGoodPointsTable(const std::map<int32_t, double>& t) { m_goodPointsTable = t; }
    int effectiveMinStrikes() const;

    // Include future mid in synthetic forward (quantbox design: SHFE/DCE/CZCE/INE = true)
    void setIncludeFuture(bool b) { m_includeFuture = b; }
    bool getIncludeFuture() const { return m_includeFuture; }

    // Future market data (set by OptionGrid from underlying tick)
    void setFutureMid(double mid, double spread) { m_futureMid = mid; m_futureSpread = spread; m_futureValid = (mid > 0 && spread > 0); }
    bool isFutureValid() const { return m_futureValid; }
    double getFutureMid() const { return m_futureMid; }
    double getFutureSpread() const { return m_futureSpread; }

    // Maturity = (bdays + intradayFraction) / 252
    double getIntradayFraction() const;
    double getSettlementFraction() const;
    double getPremiumFadeFraction() const;
    double getMaturity() const;

    // Vol curve
    void setVolCurve(IVolCurvePtr curve) { m_volCurve = std::move(curve); }
    IVolCurvePtr getVolCurve() const { return m_volCurve; }

    // Underlying type
    enum class UnderlyingType { Future, Index };
    void setUnderlyingType(UnderlyingType t) { m_underlyingType = t; }
    UnderlyingType getUnderlyingType() const { return m_underlyingType; }

    // Per-expiry underlying price (set by onTick when this expiry's underlying receives a tick)
    // setUnderlyingPrice now also records the receive timestamp (epoch ms) so
    // the grid-level freshness gate can be derived from the front expiry's
    // price feed (2026-11-26: grid-level m_underlyingPrice state removed).
    // updateTimeMs == 0 keeps the previous timestamp (legacy/test callers).
    void setUnderlyingPrice(double px, uint64_t updateTimeMs = 0) {
        m_underlyingPrice = px;
        m_underlyingPriceValid = (px > 0);
        if (updateTimeMs != 0) m_underlyingUpdateTime = updateTimeMs;
    }
    double getUnderlyingPrice() const { return m_underlyingPrice; }
    bool isUnderlyingPriceValid() const { return m_underlyingPriceValid; }
    uint64_t underlyingUpdateTime() const { return m_underlyingUpdateTime; }

    // Hedge instrument
    void setHedgeCode(const std::string& code) { m_hedgeCode = code; }
    const std::string& getHedgeCode() const { return m_hedgeCode; }
    void setUnderlyingCode(const std::string& code) { m_underlyingCode = code; }
    const std::string& getUnderlyingCode() const { return m_underlyingCode; }
    void setOptionVsFutureRatio(int32_t ratio) { m_optionVsFutureRatio = ratio; }
    int32_t getOptionVsFutureRatio() const { return m_optionVsFutureRatio; }

    // Hedge trading data (set by OTG, read by pricer)
    void setHedgeUTD(UnderlyingTradingData* utd) { m_hedgeUTD = utd; }
    UnderlyingTradingData* getHedgeUTD() { return m_hedgeUTD; }
    const UnderlyingTradingData* getHedgeUTD() const { return m_hedgeUTD; }

    // Risk parameters
    void setRiskMultiplier(double m) { m_riskMultiplier = m; }
    double getRiskMultiplier() const { return m_riskMultiplier; }
    void setRiskShiftDelta(double s) { m_riskShiftDelta = s; }
    double getRiskShiftDelta() const { return m_riskShiftDelta; }
    void setNormRiskDelta(double p) { m_normRiskDelta = p; }
    double getNormRiskDelta() const { return m_normRiskDelta; }

    // Expiration fractions for Greeks decay
    void setExpireGreeksFrac(double s) { m_expireGreeksFrac = s; }
    double getExpireGreeksFrac() const { return m_expireGreeksFrac; }
    void setExpireDeltaFrac(double s) { m_expireDeltaFrac = s; }
    double getExpireDeltaFrac() const { return m_expireDeltaFrac; }

    // Readiness
    void setForwardReady(bool ready) { m_forwardReady = ready; }
    bool isForwardReady() const { return m_forwardReady; }

    // Sticky forward: track last time forward was valid.
    // When validCount drops, we keep forwardReady=true until timeout expires.
    void setLastValidForwardTime(uint64_t t) { m_lastValidForwardTime = t; }
    uint64_t getLastValidForwardTime() const { return m_lastValidForwardTime; }
    void setFitReady(bool ready) { m_fitReady = ready; }
    bool isFitReady() const { return m_fitReady; }
    /// Curve-side readiness (2026-11-26 L4, default true for backward
    /// compatibility): OptionPricer2 clears/raises it from the DYNAMIC
    /// check — required-curves-available for the CURRENT blend weight &&
    /// startup-confirm && publish-freshness.  The market-readiness drought
    /// flag (fitReady) stays strategy-owned and orthogonal.
    void setCurvesReady(bool ready) { m_curvesReady = ready; }
    bool isCurvesReady() const { return m_curvesReady; }
    bool isValuesReady() const { return m_forwardReady && m_fitReady && m_curvesReady; }

    /// 2026-12-16: unified single `fit` gate for UI Ready (session/drought latch
    /// && pricer curve availability) + single block-reason string.
    bool isFitGateReady() const { return m_fitReady && m_curvesReady; }
    const std::string& getFitBlockReason() const { return m_fitBlockReason; }
    void setFitBlockReason(const std::string& r) { m_fitBlockReason = r; }

    // EMA roll vs front
    EMAFilter& emaRollVsFront() { return m_emaRollVsFront; }

    // Option count in this expiry
    int32_t& numOptions() { return m_numOptions; }

private:
    // Trading calendar helper (static holidays.json + weekends)
    uint32_t countTradingDays(uint32_t fromDate, uint32_t toDate) const;
    uint32_t countCalendarDays(uint32_t fromDate, uint32_t toDate) const;
    /// Signed calendar-day difference: negative once currentDate is past expiry.
    int32_t daysBetween(uint32_t fromDate, uint32_t toDate) const;

    uint32_t m_expiry;          // YYYYMM
    std::string m_optionProduct;
    std::string m_stdPID;       // for isHoliday (e.g. "SHFE.cu")
    std::string m_underlyingCode;  // pricing reference (index or future)
    std::string m_hedgeCode;    // tradeable hedge instrument (may differ from underlying)
    UnderlyingType m_underlyingType = UnderlyingType::Future;
    double m_underlyingPrice = 0;
    bool m_underlyingPriceValid = false;
    uint64_t m_underlyingUpdateTime = 0;  // epoch ms, 0 = unknown

    UnderlyingTradingData* m_hedgeUTD = nullptr;  // set by OTG (raw ptr, non-owning)

    wtp::WTSSessionInfo* m_sessionInfo = nullptr;
    const std::set<uint32_t>* m_holidays = nullptr;  // holiday calendar (from holidays.json)

    /// Simulated seconds-of-day injected per tick by the strategy (timer
    /// payload). Anchors getIntradayFraction() to the replay/sim clock
    /// instead of the wall clock — see the function comment (audit
    /// 2026-11-13 v2 T1-4). 0 = unset (fraction degrades to the clamped
    /// floor until the first tick arrives).
    uint32_t m_curSecOfDay = 0;
public:
    void setCurSecOfDay(uint32_t s) { m_curSecOfDay = s; }
private:

    int32_t m_numOptions = 0;
    int32_t m_daysToExpiration = 0;    // calendar days
    int32_t m_bdaysToExpiration = 0;   // business (trading) days
    // 2026-12-07 calendar-unification visibility (bdays vs calendar log)
    int32_t m_lastLoggedCal = -1;
    int32_t m_lastLoggedBdays = -1;
    uint32_t m_expirationDate = 0;     // YYYYMMDD
    uint32_t m_currentDate = 0;

    double m_riskFreeRate = 0;
    double m_discountFactor = 1.0;
    double m_repoRate = 0;
    double m_dividendCumsum = 0;

    IVolCurvePtr m_volCurve;

    double m_expireGreeksFrac = 1.0;
    double m_expireDeltaFrac = 1.0;
    double m_riskMultiplier = 1.0;
    double m_riskShiftDelta = 0;
    double m_normRiskDelta = 0;

    double m_fwd = NAN;
    bool m_forwardReady = false;
    bool m_fitReady = false;
    bool m_curvesReady = true;   // L4 dynamic; sole writer: OptionPricer2::refreshCurvesReady
    std::string m_fitBlockReason;   // unified fit-gate reason (empty = ready)
    uint64_t m_lastValidForwardTime = 0;  // last time forwardReady was set to true (for sticky semantics)

    // Synthetic forward spread (from put-call parity)
    double m_forwardSpread = 0;       // syntheticForward - underlyingPrice

    // P1-c: per-strike parity synthetic forwards {strike, synForward}
    std::vector<std::pair<double, double>> m_synFwdPoints;
    EMAFilter m_emaForwardSpread;    // forward spread EMA (signal)
    int m_minStrikesForSynthetic = 1; // min valid contributors (1 = any single source, matches quantbox);
                                      // < 0 links to the vol-fit good-points table (P1 2026-11-18)
    std::map<int32_t, double> m_goodPointsTable;  // {days -> min fit points}, empty = default 15

    // Future market data for synthetic forward (quantbox: future mid participates in weighted avg)
    bool m_includeFuture = true;       // include future mid in forward calculation (default true for commodity options)
    double m_futureMid = 0;           // future mid price
    double m_futureSpread = 0;        // future bid-ask spread
    bool m_futureValid = false;        // future market data valid

    EMAFilter m_emaRollVsFront;

    int32_t m_optionVsFutureRatio = 1;
};

using ExpiryDataPtr = std::shared_ptr<ExpiryData>;

} // namespace wt_option
