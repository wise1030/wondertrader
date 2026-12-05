/*!
 * \file ListedStrikeFinder.h
 * \brief Data-driven strike-grid finder (P3, framework-alignment-upgrade-
 *        plan-20261204 §1.7/§P3: cross-exchange generalization of the strike
 *        finder beyond the CFFEX/DCE rule specializations).
 *
 * Instead of encoding per-exchange interval RULES (CffexIOStrikeFinder:
 * monthly 50 / quarterly 100; DceMOStrikeFinder: tiered 25/50/100), this
 * finder is built from the ACTUAL listed contracts (discovered option codes):
 * getStrike() snaps to the nearest LISTED strike, getStrikeInterval() returns
 * the local gap between adjacent listed strikes.  Ground truth by
 * construction — immune to rule changes, special series and new listings,
 * and works for every exchange/product without per-exchange code.
 *
 * CFFEX/DCE keep their production-proven rule finders; this finder covers
 * everything else (SHFE/INE/GFEX/CZCE 4-digit-month products today).
 */
#pragma once

#include "IStrikeFinder.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace wt_option {

class ListedStrikeFinder : public IStrikeFinder
{
public:
    /// `strikes` need not be sorted/unique — normalized on construction.
    explicit ListedStrikeFinder(std::vector<double> strikes)
    {
        std::sort(strikes.begin(), strikes.end());
        strikes.erase(std::unique(strikes.begin(), strikes.end(),
                                  [](double a, double b) { return std::abs(a - b) < 1e-9; }),
                      strikes.end());
        m_strikes = std::move(strikes);
    }

    bool empty() const { return m_strikes.size() < 2; }
    size_t size() const { return m_strikes.size(); }

    /// Snap a reference price to the nearest LISTED strike.
    double getStrike(double price) const override
    {
        if (m_strikes.empty()) return price;
        auto it = std::lower_bound(m_strikes.begin(), m_strikes.end(), price);
        if (it == m_strikes.begin()) return *it;
        if (it == m_strikes.end()) return m_strikes.back();
        const double hi = *it;
        const double lo = *(it - 1);
        return (price - lo < hi - price) ? lo : hi;
    }

    /// Listed interval at this price level: the gap between the adjacent
    /// listed strikes bracketing the price (nearest edge gap outside the
    /// listed range).
    uint32_t getStrikeInterval(double price) const override
    {
        if (m_strikes.size() < 2) return 0;
        auto it = std::lower_bound(m_strikes.begin(), m_strikes.end(), price);
        if (it == m_strikes.begin())
            return static_cast<uint32_t>(m_strikes[1] - m_strikes[0]);
        if (it == m_strikes.end())
            return static_cast<uint32_t>(m_strikes.back() - m_strikes[m_strikes.size() - 2]);
        return static_cast<uint32_t>(*it - *(it - 1));
    }

    /// Parse an option code into (YYMM month digits, strike).  Accepts both
    /// the raw exchange form ("cu2607C100000", "IO2607-C-4000") and the WT
    /// std dot form ("cu2607.C.110000" / "SHFE.cu2607.C.110000") — dots are
    /// stripped before parsing (the 2026-12-05 replay review found the std
    /// form silently failed every code, so no finder ever wired).  Handles
    /// SHFE/DCE/INE/GFEX/CFFEX 4-digit months; returns false for 3-digit
    /// CZCE months ("SR701C5800" — decade-ambiguous) and anything
    /// unparseable.
    static bool parseRawOptionCode(const std::string& rawIn,
                                   uint32_t& yymmOut, double& strikeOut)
    {
        std::string raw;
        raw.reserve(rawIn.size());
        for (char c : rawIn)
            if (c != '.') raw.push_back(c);   // std dot form -> raw form
        // Locate the right marker: the LAST 'C' or 'P' followed by digits
        // (CFFEX dashes tolerated: "IO2607-C-4000").
        size_t marker = std::string::npos;
        for (size_t i = raw.size(); i-- > 0; ) {
            const char c = raw[i];
            if ((c == 'C' || c == 'P')) {
                size_t j = i + 1;
                if (j < raw.size() && raw[j] == '-') ++j;
                if (j < raw.size() && std::isdigit(static_cast<unsigned char>(raw[j]))) {
                    marker = i;
                    break;
                }
            }
        }
        if (marker == std::string::npos) return false;

        size_t strikeBegin = marker + 1;
        if (strikeBegin < raw.size() && raw[strikeBegin] == '-') ++strikeBegin;
        const std::string strikeStr = raw.substr(strikeBegin);
        if (strikeStr.empty()) return false;
        for (char c : strikeStr)
            if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.') return false;

        // Month digits: the digit run immediately before the marker
        // (CFFEX inserts a dash: "IO2607-C-4000" — skip it first).
        size_t monthEnd = marker;
        if (monthEnd > 0 && raw[monthEnd - 1] == '-') --monthEnd;
        size_t monthBegin = monthEnd;
        while (monthBegin > 0 &&
               std::isdigit(static_cast<unsigned char>(raw[monthBegin - 1])))
            --monthBegin;
        const size_t monthLen = monthEnd - monthBegin;
        if (monthLen != 4) return false;   // CZCE 3-digit / others: unsupported

        try {
            yymmOut = static_cast<uint32_t>(std::stoul(raw.substr(monthBegin, 4)));
            strikeOut = std::stod(strikeStr);
        } catch (...) {
            return false;
        }
        return strikeOut > 0;
    }

private:
    std::vector<double> m_strikes;
};

} // namespace wt_option
