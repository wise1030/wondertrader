/*!
 * \file AlphaMode.h
 * \brief Explicit alpha architecture mode + config parsing helpers.
 *
 * Design: analysis/alpha-dimension-design-revision-20261204.md (P1).
 *
 * Before this refactor the pricer silently fell back to the hardcoded legacy
 * alpha whenever `m_alphaSignals` was empty — including the "signals.alpha[]
 * present but every entry enable:false" case, which operators read as
 * "alpha off".  The mode is now explicit:
 *
 *   Off     — alpha is hard-zeroed, no signal evaluation, no fallback.
 *   Signals — only plugin alpha signals contribute; an empty/disabled signal
 *             set means alpha == 0 (never fall back).
 *   Legacy  — the hardcoded fallback alpha (top-level wgt_*) is allowed.
 *             Must be selected explicitly (or by auto-resolution when the
 *             config has no signals.alpha section at all).
 *
 * Config encoding: `alpha.mode: off | signals | legacy` (string).  The int
 * form is used inside CompositeOptionPricerConfig: 0=auto (unresolved),
 * 1=off, 2=signals, 3=legacy.  The strategy resolves auto before building
 * the pricer because only it knows whether a signals.alpha section exists.
 */
#pragma once

#include <cstring>
#include <string>

namespace wt_option {

enum class AlphaMode : int {
    Off = 1,
    Signals = 2,
    Legacy = 3,
};

inline const char* alphaModeName(AlphaMode m) {
    switch (m) {
        case AlphaMode::Off:     return "off";
        case AlphaMode::Signals: return "signals";
        case AlphaMode::Legacy:  return "legacy";
    }
    return "unknown";
}

/// Case-insensitive ASCII compare (portable; avoids strcasecmp/_stricmp
/// platform split).  P0-4: "Signals"/"oFF" must parse — an exact-case-only
/// parser silently treats a mixed-case config as junk -> alpha off.
inline bool alphaModeIequals(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
        ++a; ++b;
    }
    return *a == *b;
}

/// Parse "off"/"signals"/"legacy" (case-insensitive). Returns false on junk.
inline bool parseAlphaMode(const char* s, AlphaMode& out) {
    if (!s || !*s) return false;
    if (alphaModeIequals(s, "off"))     { out = AlphaMode::Off; return true; }
    if (alphaModeIequals(s, "signals")) { out = AlphaMode::Signals; return true; }
    if (alphaModeIequals(s, "legacy"))  { out = AlphaMode::Legacy; return true; }
    return false;
}

/// Resolve an auto (0) config value from the presence of a signals.alpha
/// section.  Explicit values pass through.  Auto rules:
///  - signals.alpha section present (even if every entry is disabled)
///        -> Signals: all-disabled MUST mean alpha off, no legacy fallback;
///  - no signals.alpha section at all
///        -> Legacy (old-style configs that only carry top-level wgt_*),
///           the caller logs a recommendation to set alpha.mode explicitly.
inline AlphaMode resolveAlphaMode(int configured, bool hasAlphaSignalsSection) {
    switch (configured) {
        case 0: return hasAlphaSignalsSection ? AlphaMode::Signals : AlphaMode::Legacy;
        case 1: return AlphaMode::Off;
        case 2: return AlphaMode::Signals;
        case 3: return AlphaMode::Legacy;
    }
    return hasAlphaSignalsSection ? AlphaMode::Signals : AlphaMode::Legacy;
}

} // namespace wt_option
