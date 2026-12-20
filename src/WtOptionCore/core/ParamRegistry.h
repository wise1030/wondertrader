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

#include <algorithm>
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

    const std::vector<ParamDesc>& entries() const { return m_entries; }
    /// T8.5 (remediation): setup-time registration — the only sanctioned way
    /// to grow the registry. The old mutable `entries()` vector allowed
    /// post-setup structural mutation from anywhere.
    void addEntry(ParamDesc d) { m_entries.push_back(std::move(d)); }
    /// T8.5: `param_ranges` range override — scoped mutation replacing the
    /// publicly-mutable entries vector. Returns false when no entry matches.
    bool applyParamRange(const std::string& base, double lo, double hi) {
        bool matched = false;
        for (auto& d : m_entries) {
            if (d.base != base) continue;
            d.min = lo;
            d.max = hi;
            matched = true;
        }
        return matched;
    }

    const std::map<std::string, hotparam::HotParamStamp>& stamps() const { return m_stamps; }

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
            // T8.5 (remediation): strict YYYYMM parse. std::stoul alone
            // accepts garbage suffixes ("202607x" -> 202607) and wraps
            // negatives ("-5" -> a huge unsigned) — both must be rejected,
            // not silently matched to a wrong expiry.
            const std::string s = key.substr(colon + 1);
            // YYYYMM is exactly six digits.
            if (s.size() != 6 ||
                !std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                exp = 0;
                return nullptr;
            }
            const unsigned mm = static_cast<unsigned>(s[4] - '0') * 10 + static_cast<unsigned>(s[5] - '0');
            if (mm < 1 || mm > 12) { exp = 0; return nullptr; }
            exp = static_cast<uint32_t>(std::stoul(s));
            return &d;
        }
        return nullptr;
    }

    // ------------------------------------------------------------------
    // Persistence (§3.1 increment 1b) — generated/hot_params.json v2.
    // The session date and the strategy-specific replay actions (expiry
    // pruning, the actual setParam routing) are injected so the component
    // stays strategy-agnostic.
    // ------------------------------------------------------------------
    /// Record a UI-originated value and rewrite the file (no-op during replay
    /// or for non-persist keys).
    void persistHotParam(const std::string& key, double value, uint32_t sessionDate);
    /// Full-file rewrite from the stamps.  dropKey erases one key first;
    /// a session-boundary call with empty stamps must NOT create a file
    /// (P1 recovery rule), but dropping the LAST key rewrites to empty.
    void writeHotParams(uint32_t sessionDate, bool dropKey = false,
                        const std::string& dropKeyName = "");
    /// Session normalization: stamp carried-over values "session", rewrite
    /// tdate + prune expired keys.
    void persistHotParamsForSession(uint32_t sessionDate);
    /// Replay persisted values through the injected setParam (the same hooks
    /// the UI SETPARAM uses).  isExpiredMonth prunes stale per-expiry keys.
    /// Adopts file stamps as provenance; rolls back stamps for failed sets.
    size_t replayHotParams(
        const std::function<bool(const std::string&)>& isExpiredMonth,
        const std::function<bool(const std::string&, double, std::string&)>& setParam);

    // ------------------------------------------------------------------
    // Engine (§3.1 increment 1c) — audit trail + PARAMRESET.
    // ------------------------------------------------------------------
    /// Append one operator-action row to generated/param_audit.log
    /// (size-capped rotation at 5MB, single generation).
    void appendParamAudit(const std::string& key, double oldV, double newV);
    /// PARAMRESET: drop one per-expiry hot override and re-push the config
    /// default.  Global keys are refused (their baseline follows config at
    /// restart).  onParamChanged marks the strategy's hot-update pending;
    /// uiAlert surfaces the change (suppressed during replay).
    bool resetHotParam(const std::string& key, std::string& err, uint32_t sessionDate,
                       const std::function<void()>& onParamChanged,
                       const std::function<void(uint8_t, const std::string&)>& uiAlert);

    // ------------------------------------------------------------------
    // Engine (§3.1 increment 1d) — SETPARAM validation + routing.
    // ------------------------------------------------------------------
    /// Strategy-side dependencies of the SETPARAM route, injected so the
    /// component stays strategy-agnostic.  All callbacks are required except
    /// where noted; they mirror the pre-extraction hook's behavior exactly.
    struct SetParamHooks {
        std::function<bool(uint32_t)> expiryConfigured;   // expiry in config?
        std::function<double(uint32_t)> minQuoteQty;      // obligation floor (expiry configured)
        std::function<std::string(const ParamDesc&, uint32_t, double)> sanityMsg;  // C1 warn-only
        std::function<double(uint32_t)> futuresTick;      // impact estimate (0=unknown)
        std::function<void()> onParamChanged;             // hot-update pending
        std::function<void(uint8_t, const std::string&)> uiAlert;         // echo/sanity toast
        uint32_t sessionDate = 0;                         // for persistHotParam
    };
    /// SETPARAM: validate (finite/known/in-range/obligation-floor), apply via
    /// the entry's write, mark changed, persist, audit, echo.  Behavior is
    /// verbatim the pre-extraction hook (replay suppresses sanity/echo).
    bool setHotParam(const std::string& key, double value, std::string& err,
                     const SetParamHooks& hooks);

private:
    std::vector<ParamDesc> m_entries;
    std::map<std::string, hotparam::HotParamStamp> m_stamps;
    bool m_replaying = false;   // P2: suppress alert toasts on replay
};

} // namespace wt_option
