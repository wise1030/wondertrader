/*!
 * \file MmMetrics.h
 * \brief Market-maker replay/live metrics (§1.5,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * Side-car metrics for the option MM (NOT a framework MatchEngine change):
 *  - markout (adverse selection): the mid movement AFTER our fill, signed by
 *    our side — a persistently negative markout means we are being adversely
 *    selected (filled right before the price moves against us);
 *  - fill quality: our fill price vs the mid at fill time (how far inside
 *    the spread we got filled).
 *
 * Both are in bps of the mid, signed so that POSITIVE = favorable.  Feeds the
 * alpha-calibration report (§2.7) and the AtmSig gray-release gate.
 */
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace wt_option {

class MmMetrics {
public:
    /// Record a fill with the mid at fill time.  Fill quality is computed
    /// immediately: sign * (mid - px) / mid (bps) — positive when we bought
    /// below mid / sold above mid.
    void onFill(const std::string& code, bool isBuy, double px, double mid, double nowSec) {
        if (mid <= 0 || px <= 0) return;
        const double sign = isBuy ? 1.0 : -1.0;
        m_sumFq += sign * (mid - px) / mid * 1e4;
        ++m_fillCount;
        Fill f;
        f.code = code;
        f.isBuy = isBuy;
        f.px = px;
        f.midAtFill = mid;
        f.fillSec = nowSec;
        m_fills.push_back(f);
    }

    /// Feed the current mid for a contract; resolves due markouts (5s/30s).
    void onMid(const std::string& code, double mid, double nowSec) {
        if (mid <= 0) return;
        for (auto& f : m_fills) {
            if (f.code != code) continue;
            const double sign = f.isBuy ? 1.0 : -1.0;
            if (!f.resolved5s && nowSec - f.fillSec >= H5) {
                f.resolved5s = true;
                m_sumMo5 += sign * (mid - f.midAtFill) / f.midAtFill * 1e4;
                ++m_n5;
            }
            if (!f.resolved30s && nowSec - f.fillSec >= H30) {
                f.resolved30s = true;
                m_sumMo30 += sign * (mid - f.midAtFill) / f.midAtFill * 1e4;
                ++m_n30;
            }
        }
        // Prune fully-resolved fills (front of the deque is oldest).
        while (!m_fills.empty() && m_fills.front().resolved5s && m_fills.front().resolved30s)
            m_fills.pop_front();
    }

    /// Contracts with unresolved markouts (the strategy feeds their mids).
    std::vector<std::string> pendingCodes() const {
        std::vector<std::string> out;
        for (const auto& f : m_fills)
            if (!f.resolved5s || !f.resolved30s) out.push_back(f.code);
        return out;
    }

    /// Mean markout (bps, signed by side; positive = favorable / negative =
    /// adverse selection).  0 when no fills resolved at that horizon yet.
    double markout5sBps() const { return m_n5 ? m_sumMo5 / m_n5 : 0.0; }
    double markout30sBps() const { return m_n30 ? m_sumMo30 / m_n30 : 0.0; }
    /// Mean fill quality (bps of mid; positive = inside the spread).
    double fillQualityBps() const { return m_fillCount ? m_sumFq / m_fillCount : 0.0; }

    uint32_t fillCount() const { return m_fillCount; }
    uint32_t resolved5s() const { return m_n5; }
    uint32_t resolved30s() const { return m_n30; }
    size_t pendingCount() const { return m_fills.size(); }

private:
    struct Fill {
        std::string code;
        bool isBuy = false;
        double px = 0;
        double midAtFill = 0;
        double fillSec = 0;
        bool resolved5s = false;
        bool resolved30s = false;
    };
    static constexpr double H5 = 5.0;
    static constexpr double H30 = 30.0;

    std::deque<Fill> m_fills;
    double m_sumMo5 = 0, m_sumMo30 = 0, m_sumFq = 0;
    uint32_t m_n5 = 0, m_n30 = 0, m_fillCount = 0;
};

} // namespace wt_option
