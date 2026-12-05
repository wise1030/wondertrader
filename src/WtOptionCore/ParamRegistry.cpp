/*!
 * \file ParamRegistry.cpp
 * \brief ParamRegistry persistence implementation (§3.1 increment 1b).
 *        Logic moved verbatim from HftOptionStrategy (behavior-preserving).
 */
#include "ParamRegistry.h"

#include "WTSLogger.h"

#include <ctime>
#include <fstream>
#include <sstream>

namespace wt_option {

void ParamRegistry::persistHotParam(const std::string& key, double value, uint32_t sessionDate) {
    // P1: the registry's persist flag replaces the handwritten whitelist.
    uint32_t exp = 0;
    const ParamDesc* d = find(key, exp);
    if (!d || !d->persist) return;
    // Replay fills stamps from the file itself (preserving the original
    // ts/by) and deliberately does NOT rewrite the disk copy here — the file
    // converts to v2 on the next explicit SETPARAM or session normalization.
    if (m_replaying) return;
    m_stamps[key] = {value, static_cast<int64_t>(std::time(nullptr)), "ui"};
    writeHotParams(sessionDate);
}

void ParamRegistry::writeHotParams(uint32_t sessionDate, bool dropKey, const std::string& dropKeyName) {
    // Full-file rewrite from stamps (adopted from disk at replay):
    // SETPARAM is an operator action (seconds apart at most), not a hot-path
    // event. Session normalization uses the same path so expired keys and
    // tdate cannot diverge between the two writers.
    const std::string path = "generated/hot_params.json";
    if (dropKey) m_stamps.erase(dropKeyName);
    if (m_stamps.empty()) {
        // Keep the P1 recovery rule: a session-boundary cleanup must not
        // create a new file, nor replace a malformed/foreign file with an
        // empty one. Dropping the LAST key intentionally rewrites to an
        // empty params object (explicit operator action).
        if (!dropKey) return;
    }
    const std::string text = hotparam::encodeHotParams(sessionDate, m_stamps);
    std::ofstream out(path, std::ios::trunc);
    if (out.is_open()) out << text;
}

void ParamRegistry::persistHotParamsForSession(uint32_t sessionDate) {
    // Batch 3: session normalization — stamp carried-over values "session"
    // so the UI can tell "still live from yesterday's tune" apart from a
    // fresh in-day SETPARAM, then rewrite tdate + prune expired keys.
    for (auto& [k, s] : m_stamps) {
        s.ts = static_cast<int64_t>(std::time(nullptr));
        s.by = "session";
    }
    writeHotParams(sessionDate);
}

size_t ParamRegistry::replayHotParams(
    const std::function<bool(const std::string&)>& isExpiredMonth,
    const std::function<bool(const std::string&, double, std::string&)>& setParam)
{
    std::ifstream in("generated/hot_params.json");
    if (!in.is_open()) return 0;
    std::stringstream ss; ss << in.rdbuf();
    // Batch 3 (§E): decode via HotParamStore — v1 bare numbers and v2
    // {"v","ts","by"} objects both feed the replay; the file's stamps are
    // adopted into stamps so provenance (ts/by) survives restarts.
    auto f = hotparam::decodeHotParams(ss.str());
    if (!f.ok) return 0;

    size_t applied = 0;
    m_replaying = true;   // P2: suppress alert toasts during replay
    for (auto& [key, stamp] : f.params) {
        // B2 (2026-11-25): prune expired per-expiry keys on replay so stale
        // months (e.g. targ_delta:202612) never replay into the hot maps.
        const auto colon = key.find(':');
        if (colon != std::string::npos && isExpiredMonth(key.substr(colon + 1))) {
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "hot-param replay: expired key dropped: {}", key);
            continue;
        }
        m_stamps[key] = stamp;   // batch 3: adopt provenance BEFORE the set
        const double value = stamp.v;
        uint32_t exp = 0;
        const ParamDesc* pd = find(key, exp);
        if (!pd || !pd->persist) continue;
        // B12: accept old persisted keys during the deprecation cycle, but
        // never drop them silently. Numeric behavior is intentionally unchanged.
        if (key == "risk_shift_distort_vega" || key == "risk_shift_max_vega")
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "hot-param replay: {} is deprecated; migrate to {}_vol",
                key, key.c_str());
        std::string err;
        // The injected setParam exposes the same hooks the UI SETPARAM uses.
        if (setParam(key, value, err)) {
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "hot-param replayed from disk: {} = {}", key, value);
            ++applied;
        } else {
            // Roll the stamp back out — the value is NOT live.
            m_stamps.erase(key);
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "hot-param replay FAILED: {} = {} ({})", key, value, err);
        }
    }
    m_replaying = false;
    return applied;
}

} // namespace wt_option
