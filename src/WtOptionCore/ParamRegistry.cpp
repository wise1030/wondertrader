/*!
 * \file ParamRegistry.cpp
 * \brief ParamRegistry persistence implementation (§3.1 increment 1b).
 *        Logic moved verbatim from HftOptionStrategy (behavior-preserving).
 */
#include "ParamRegistry.h"

#include "WTSLogger.h"

#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <fmt/format.h>

namespace wt_option {

void ParamRegistry::appendParamAudit(const std::string& key, double oldV, double newV)
{
    // Batch 3 (§E): size-capped rotation — param_audit.log.1 keeps the
    // previous generation (single generation is enough for an operator-
    // action trail; the SETPARAM cadence is seconds apart at most).
    std::error_code fsEc;
    if (std::filesystem::exists("generated/param_audit.log", fsEc)) {
        const auto sz = std::filesystem::file_size("generated/param_audit.log", fsEc);
        if (!fsEc && sz > 5 * 1024 * 1024)
            std::filesystem::rename("generated/param_audit.log",
                "generated/param_audit.log.1", fsEc);
    }
    std::ofstream out("generated/param_audit.log", std::ios::app);
    if (!out.is_open()) return;
    const std::time_t t = std::time(nullptr);
    char buf[32] = {0};
    std::strftime(buf, sizeof buf, "%F %T", std::localtime(&t));
    out << buf << "," << key << "," << oldV << "," << newV << "\n";
}

bool ParamRegistry::resetHotParam(const std::string& key, std::string& err, uint32_t sessionDate,
                                  const std::function<void()>& onParamChanged,
                                  const std::function<void(uint8_t, const std::string&)>& uiAlert)
{
    uint32_t exp = 0;
    const ParamDesc* d = find(key, exp);
    if (!d) { err = "key not hot-adjustable: " + key; return false; }
    if (!d->perExpiry || !d->erase) {
        // Global keys: the baseline (fallback member) is restored at restart
        // anyway; without a PARAMRESET channel they simply keep the tuned
        // value — documented in the plan §D-3.
        err = "PARAMRESET supports per-expiry keys only (globals follow config at restart)";
        return false;
    }
    const double oldV = d->read(exp);
    d->erase(exp);
    m_stamps.erase(key);
    if (onParamChanged) onParamChanged();
    const double newV = d->read(exp);   // config default (hot map entry gone)
    if (d->persist) writeHotParams(sessionDate);   // key already erased from stamps
    appendParamAudit("RESET:" + key, oldV, newV);
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "PARAMRESET: {} {} -> {} (config default)", key, oldV, newV);
    if (!m_replaying && uiAlert)
        uiAlert(0, fmt::format("PARAMRESET {}: {} -> {} (config default)",
            key, oldV, newV));
    return true;
}

bool ParamRegistry::setHotParam(const std::string& key, double value, std::string& err,
                                const SetParamHooks& H)
{
    if (!std::isfinite(value)) { err = "value not finite"; return false; }
    uint32_t exp = 0;
    const ParamDesc* d = find(key, exp);
    if (!d) {
        // differentiate "unknown key" from "known base, bad :suffix"
        const size_t colon = key.find(':');
        if (colon != std::string::npos) {
            const std::string base = key.substr(0, colon);
            for (const auto& dd : m_entries)
                if (dd.perExpiry && dd.base == base) {
                    err = "bad expiry suffix in " + key;
                    return false;
                }
        }
        err = "key not hot-adjustable: " + key;
        return false;
    }
    if (key == "risk_shift_distort_vega" || key == "risk_shift_max_vega")
        WTSLogger::log_by_cat("om_cmd", LL_WARN,
            "SETPARAM {} is deprecated; use {}_vol", key, key.c_str());
    if (d->perExpiry && !H.expiryConfigured(exp)) {
        err = "expiry not configured: " + std::to_string(exp);
        return false;
    }
    if (value < d->min || value > d->max) {
        err = fmt::format("{} out of range [{},{}]", key, d->min, d->max);
        return false;
    }
    // C1 (hot-params-alignment-plan §C, 2026-11-28): dimensional sanity
    // warning — warn-only, the value still applies below.  Replay is
    // exempt here: persisted values were operator-approved when set,
    // ctx/tick lookups may be unbound during startup, and toasts are
    // suppressed anyway — replay only range-clamps.
    if (!m_replaying) {
        const std::string warn = H.sanityMsg(*d, exp, value);
        if (!warn.empty()) {
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "hot-param sanity: {}", warn);
            H.uiAlert(0, "hot-param sanity: " + warn);
        }
        // C1 hard reject (batch 2, plan §C): the ONE hard-reject case —
        // quote size may never drop below the obligation floor.
        // (Replay-exempt: persisted values were operator-approved when
        // set, under the same rule.)
        if (d->base == "max_qsize") {
            const double minQ = H.minQuoteQty(exp);
            if (minQ > 0 && value < minQ) {
                err = fmt::format("max_qsize {} < min_quote_qty {} "
                    "(obligation floor) — rejected",
                    value, minQ);
                WTSLogger::log_by_cat("om_cmd", LL_WARN,
                    "hot-param reject: {} — {}", key, err);
                return false;
            }
        }
    }
    const double oldValue = d->read(exp);
    d->write(exp, value);
    if (H.onParamChanged) H.onParamChanged();
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "{}: {} = {} (was {})",
        m_replaying ? "hot-param replay" : "UI SETPARAM",
        key, value, oldValue);
    if (d->persist) persistHotParam(key, value, H.sessionDate);   // P1 batch-5.4
    appendParamAudit(key, oldValue, value);
    // P2: explicit UI回显 — toast via the existing alert frame (startup
    // replay stays silent to avoid a burst of stale notifications).
    if (!m_replaying) {
        // C4 (batch 3, plan §C4): coarse impact estimate in the echo —
        // spread params in FUTURES ticks (口径约定见方案 §B).
        std::string impact;
        if (d->perExpiry && exp != 0
            && (d->base == "sprd_fwd" || d->base == "sprd_fut")) {
            const double tick = H.futuresTick(exp);
            if (tick > 0)
                impact = fmt::format(" [={:.2f} fut ticks]", value / tick);
        }
        H.uiAlert(0, fmt::format("SETPARAM {}: {} -> {}{}",
            key, oldValue, value, impact));
    }
    return true;
}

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
    // A5 (2026-12-07 fallback audit): a missing file is normal on first run
    // (silent); a file that exists but cannot be DECODED means operator-tuned
    // values are being lost — that must be observable, not silent.
    auto f = hotparam::decodeHotParams(ss.str());
    if (!f.ok) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "hot_params.json exists but failed to decode — hot params NOT restored (operator-tuned values lost this restart)");
        return 0;
    }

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
