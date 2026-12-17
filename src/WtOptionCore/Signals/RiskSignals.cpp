#include "RiskSignals.h"
#include "SignalFactory.h"
#include "WTSVariant.hpp"
#include "WTSLogger.h"
#include <algorithm>
#include <cmath>

USING_NS_WTP;

namespace wt_option {

// ============================================================================
// ToxicitySignal
// ============================================================================
bool ToxicitySignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_maxAdverseFills = cfg->has("max_adverse_fills") ? cfg->getInt32("max_adverse_fills") : 3;
    m_windowSec       = cfg->has("window_sec") ? cfg->getDouble("window_sec") : 60.0;
    m_widenFactor     = cfg->has("widen_factor") ? cfg->getDouble("widen_factor") : 2.0;
    m_recoverySec     = cfg->has("recovery_sec") ? cfg->getDouble("recovery_sec") : 300.0;
    m_maxFillRatePerMin = cfg->has("max_fill_rate_per_min") ? cfg->getInt32("max_fill_rate_per_min") : 10;
    m_panicAdverseFills = cfg->has("panic_adverse_fills") ? cfg->getInt32("panic_adverse_fills") : 6;
    m_markoutSec      = cfg->has("markout_sec") ? cfg->getDouble("markout_sec") : 1.0;
    if (m_markoutSec < 0.0) m_markoutSec = 0.0;
    return true;
}

void ToxicitySignal::onFill(const std::string& code, bool isBuy, double qty, double price) {
    if (!m_enabled) return;
    (void)qty;
    auto& hist = m_fillHistory[code];
    FillRecord rec;
    rec.time = m_signalTime;
    rec.isBuy = isBuy;
    rec.price = price;
    hist.push_back(rec);

    // 2026-12-15 (mid markout): a fill is judged against the post-fill mid
    // once markout_sec has elapsed (resolved in onMarket / onBatchEnd via
    // resolveDue), NOT against the next fill's price.  Comparing consecutive
    // fills flagged every sell in a rising market (and every buy in a falling
    // market) as adverse even when executed at fair value.
    resolveDue();
}

void ToxicitySignal::onMarket(const std::string& code, double mid, double nowSec) {
    if (!m_enabled) return;
    m_signalTime = nowSec;
    if (mid > 0.0 && std::isfinite(mid))
        m_latestMid[code] = mid;
    resolveDue();
}

std::vector<std::string> ToxicitySignal::trackedCodes() const {
    std::vector<std::string> out;
    out.reserve(m_fillHistory.size());
    for (const auto& kv : m_fillHistory)
        out.push_back(kv.first);
    return out;
}

void ToxicitySignal::resolveDue() {
    const double now = m_signalTime;
    for (auto& [code, hist] : m_fillHistory) {
        const auto midIt = m_latestMid.find(code);
        const double mid = (midIt != m_latestMid.end()) ? midIt->second : 0.0;
        const bool midValid = mid > 0.0 && std::isfinite(mid);
        bool changed = false;
        for (auto& r : hist) {
            if (r.resolved) continue;
            const double age = now - r.time;
            if (age < m_markoutSec) continue;
            // If no valid mid is available, hold until window expiry, then
            // resolve non-adverse so missing quotes never wedge the streak.
            if (!midValid && age < m_windowSec) continue;
            r.adverse = midValid && (r.isBuy ? (mid < r.price - 1e-9)
                                              : (mid > r.price + 1e-9));
            r.resolved = true;
            changed = true;
        }
        if (!changed) continue;

        // Count consecutive adverse fills, newest first.  Unresolved records
        // (younger than markout_sec) are SKIPPED, never streak breakers.
        int32_t adverseCount = 0;
        for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
            if (!it->resolved) continue;
            if (it->adverse) adverseCount++;
            else break;
        }
        m_consecutiveAdverse[code] = adverseCount;

        if (adverseCount >= m_maxAdverseFills && now > 0) {
            m_lastAdverseTime[code] = now;
            WTSLogger::log_by_cat("om_signal", LL_WARN,
                "Toxicity {} adverse_fills={}", code, adverseCount);
        }
    }
}

void ToxicitySignal::checkExpiry(double now) {
    // Expire old fill records
    for (auto& [code, hist] : m_fillHistory) {
        while (!hist.empty() && (now - hist.front().time) > m_windowSec) {
            hist.pop_front();
        }
        if (hist.empty()) m_latestMid.erase(code);
    }
    // Expire adverse state
    for (auto it = m_lastAdverseTime.begin(); it != m_lastAdverseTime.end();) {
        if (now - it->second > m_recoverySec) {
            m_consecutiveAdverse.erase(it->first);
            it = m_lastAdverseTime.erase(it);
        } else {
            ++it;
        }
    }
}

void ToxicitySignal::onBatchEnd() {
    // B05 fix: use host-driven clock (was: checkExpiry(m_curTime) with
    // m_curTime stuck at 0 — windows/recovery never expired)
    const double now = m_signalTime;
    if (now <= 0) return;  // no clock yet, nothing to expire
    resolveDue();
    checkExpiry(now);

    // Check global fill rate
    int32_t totalRecentFills = 0;
    for (const auto& [code, hist] : m_fillHistory) {
        totalRecentFills += static_cast<int32_t>(hist.size());
    }
    if (totalRecentFills > m_maxFillRatePerMin) {
        m_globalWidenFactor = m_widenFactor;
        m_globalActionEndTime = now + m_recoverySec;
    }
    if (now > m_globalActionEndTime) {
        m_globalWidenFactor = 1.0;
    }
}

void ToxicitySignal::reset() {
    m_fillHistory.clear();
    m_lastAdverseTime.clear();
    m_consecutiveAdverse.clear();
    m_latestMid.clear();
    m_globalWidenFactor = 1.0;
    m_globalActionEndTime = 0;
}

RiskAction ToxicitySignal::getAction() const {
    // Escalate to Panic if any single contract has very high adverse fills
    for (const auto& [code, count] : m_consecutiveAdverse) {
        if (count >= m_panicAdverseFills)
            return RiskAction::Panic;
    }
    if (m_globalWidenFactor > 1.0) return RiskAction::Widen;
    return RiskAction::None;
}

double ToxicitySignal::getWidenFactor() const {
    return m_globalWidenFactor;
}

RiskAction ToxicitySignal::getActionByCode(const std::string& code) const {
    auto it = m_consecutiveAdverse.find(code);
    if (it != m_consecutiveAdverse.end() && it->second >= m_maxAdverseFills)
        return RiskAction::Widen;
    return RiskAction::None;
}

double ToxicitySignal::getWidenFactorByCode(const std::string& code) const {
    auto it = m_consecutiveAdverse.find(code);
    if (it != m_consecutiveAdverse.end() && it->second >= m_maxAdverseFills)
        return m_widenFactor;
    return 1.0;
}

// ============================================================================
// PnlLimitSignal
// ============================================================================
bool PnlLimitSignal::init(WTSVariant* cfg) {
    if (!cfg) return true;
    m_maxDailyLoss = cfg->has("max_daily_loss") ? cfg->getDouble("max_daily_loss") : 100000.0;
    return true;
}

void PnlLimitSignal::onBatchEnd() {
    if (!m_enabled) return;
    if (m_portfolioPnl < -m_maxDailyLoss) {
        if (m_action != RiskAction::Panic) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "PnlLimit BREACH pnl={:.2f} limit={:.2f} → PANIC", m_portfolioPnl, m_maxDailyLoss);
        }
        m_action = RiskAction::Panic;
    }
}

void PnlLimitSignal::reset() {
    // B20 fix: panic latch no longer survives across sessions
    m_action = RiskAction::None;
    m_portfolioPnl = 0;
}

// ============================================================================
// Registration
// ============================================================================
REGISTER_RISK_SIGNAL("Toxicity", ToxicitySignal)
REGISTER_RISK_SIGNAL("PnlLimit", PnlLimitSignal)

} // namespace wt_option
