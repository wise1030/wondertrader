/*!
 * \file ConfigDiagnostics.h
 * \brief ParseDiagnostics + unknown/deprecated-key surface checks (Phase A).
 *
 * Motivation (2026-12-10): Lua def{} / PyYAML / WTSVariant all silently ignore
 * misspelled or shadowed keys unless someone checks.  Every component's
 * loadConfig reports through ParseDiagnostics so a config slip is visible in
 * the startup log (and countable by tests / strict mode) instead of silently
 * falling back to a default.
 */
#pragma once

#include "WTSVariant.hpp"
#include "WTSLogger.h"

#include <initializer_list>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace wt_option {

struct ParseDiagnostics {
    int unknownKeys = 0;
    int deprecatedKeys = 0;
    std::vector<std::string> warnings;

    void warnUnknown(const std::string& path, const std::string& key) {
        ++unknownKeys;
        std::string msg = path + "." + key + " (unknown key — ignored)";
        warnings.push_back(msg);
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "ConfigDiagnostics: {}", msg);
    }

    void warnDeprecated(const std::string& path, const std::string& key,
                        const std::string& replacement) {
        ++deprecatedKeys;
        std::string msg = path + "." + key + " (deprecated — use " + replacement + ")";
        warnings.push_back(msg);
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "ConfigDiagnostics: {}", msg);
    }

    void warn(const std::string& msg) {
        warnings.push_back(msg);
        WTSLogger::log_by_cat("om_recovery", LL_WARN, "ConfigDiagnostics: {}", msg);
    }
};

/// Report any key present in `node` (an object) that is not in `allowed`.
/// Non-object nodes are a no-op (array/scalar checks belong to the caller).
inline void checkUnknownKeys(WTSVariant* node, const std::string& path,
                             std::initializer_list<const char*> allowed,
                             ParseDiagnostics& diag)
{
    if (!node || !node->isObject()) return;
    const std::set<std::string> allow(allowed.begin(), allowed.end());
    for (const auto& name : node->memberNames()) {
        if (allow.find(name) == allow.end())
            diag.warnUnknown(path, name);
    }
}

inline void checkUnknownKeys(WTSVariant* node, const std::string& path,
                             const std::unordered_set<std::string>& allowed,
                             ParseDiagnostics& diag)
{
    if (!node || !node->isObject()) return;
    for (const auto& name : node->memberNames()) {
        if (allowed.find(name) == allowed.end())
            diag.warnUnknown(path, name);
    }
}

} // namespace wt_option
