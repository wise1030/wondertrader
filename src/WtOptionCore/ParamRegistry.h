/*!
 * \file ParamRegistry.h
 * \brief Hot-parameter registry component (§3.1 decomposition step 1,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * Extracted from HftOptionStrategy (increment 1a: storage + lookup).  The
 * registry is the SINGLE source of truth for hot-param validation, routing,
 * persistence, snapshot echo/schema and the audit trail.  The strategy
 * registers entries (lambdas capturing strategy state) and drives the
 * engine; this component owns the entries, the provenance stamps and the
 * replay flag, and provides the pure lookups.
 *
 * Behavior-preserving extraction: no logic change, only data ownership moves.
 */
#pragma once

#include "HotParamStore.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace wt_option {

class ParamRegistry {
public:
    struct ParamDesc {
        std::string base;                // "wgt_vegaflow" / "targ_delta"
        double min = 0, max = 0;
        bool perExpiry = false;          // key form "base:YYYYMM"
        bool persist = true;             // -> generated/hot_params.json
        const char* expField = nullptr;  // per-expiry echo field (targDelta/...)
        std::function<void(uint32_t exp, double)> write;  // global: exp ignored
        std::function<double(uint32_t exp)> read;         // effective value
        // Drop the hot override for one expiry (hot map erase, fallback to
        // the config default) and the config baseline itself (snapshot
        // defaults for the UI diff badge).  erase is null for global keys.
        std::function<void(uint32_t exp)> erase;
        std::function<double(uint32_t exp)> defaultRead;
    };

    std::vector<ParamDesc>& entries() { return m_entries; }
    const std::vector<ParamDesc>& entries() const { return m_entries; }

    std::map<std::string, hotparam::HotParamStamp>& stamps() { return m_stamps; }
    const std::map<std::string, hotparam::HotParamStamp>& stamps() const { return m_stamps; }

    bool& replaying() { return m_replaying; }
    bool replaying() const { return m_replaying; }

    /// Lookup by full key.  Global keys ("wgt_vegaflow") match a non-perExpiry
    /// entry; per-expiry keys ("targ_delta:202607") match a perExpiry entry and
    /// return the parsed expiry in `exp` (0 on parse failure / not found).
    const ParamDesc* find(const std::string& key, uint32_t& exp) const {
        const size_t colon = key.find(':');
        if (colon == std::string::npos) {
            exp = 0;
            for (const auto& d : m_entries)
                if (!d.perExpiry && d.base == key) return &d;
            return nullptr;
        }
        const std::string base = key.substr(0, colon);
        for (const auto& d : m_entries) {
            if (!d.perExpiry || d.base != base) continue;
            try { exp = std::stoul(key.substr(colon + 1)); }
            catch (...) { exp = 0; return nullptr; }
            return &d;
        }
        return nullptr;
    }

private:
    std::vector<ParamDesc> m_entries;
    std::map<std::string, hotparam::HotParamStamp> m_stamps;
    bool m_replaying = false;   // P2: suppress alert toasts on replay
};

} // namespace wt_option
