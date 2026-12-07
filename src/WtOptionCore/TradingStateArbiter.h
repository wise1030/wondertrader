namespace wt_option {

/*!
 * \file TradingStateArbiter.h
 * \brief Downgrade guard for the trading-mode state machine (P1 batch-3.1).
 *
 * Audit follow-up (2026-11-20): the original design also carried an
 * "evaluateTradingState" input-collector that derived the effective mode
 * from signal inputs.  Only the transition guard half was ever wired
 * (setState consumes shouldAllowTransition); the evaluator sat dead, so
 * it was removed — git history keeps the design record.  The guard below
 * is the production facility: priority-ranked upgrades always pass, and
 * downgrades are honoured only for an explicit (origin, reason) recovery
 * whitelist — the generalised fix for the channel_ready/stale-event
 * overwrite incidents.
 */

// ---------------------------------------------------------------------------
// Transition guard — single deterministic downgrade policy used by
// HftOptionStrategy::setState. Priority ranks below; a downgrade is honoured
// only for an explicit recovery reason.
// ---------------------------------------------------------------------------
inline int tradingModeRank(TradingStateType m) {
    switch (m) {
    case TradingStateType::Disabled:       return 6;
    case TradingStateType::Panic:          return 5;
    case TradingStateType::SessionStopped: return 4;
    case TradingStateType::Recovering:     return 3;
    case TradingStateType::GetFlat:        return 2;
    case TradingStateType::Normal:         return 1;
    }
    return 0;
}

inline bool shouldAllowTransition(TradingStateType prev, TradingStateType next,
                                  const std::string& reason,
                                  const std::string& prevReason = "") {
    if (tradingModeRank(next) >= tradingModeRank(prev)) return true;  // upgrade/same
    // Operator hot-commands are ALWAYS honoured regardless of origin — the
    // switch below must never swallow them.  (Bug fixed 11-20: the per-origin
    // switch made this trailing check unreachable, so RESUME after a STOP
    // stayed Disabled forever — observed live in the night session.)
    if (reason.rfind("hotcmd_", 0) == 0) return true;
    // Downgrades are matched on (origin, reason) — a reason that is a legal
    // recovery from ONE mode must not unlock an unrelated downgrade from
    // another (e.g. "channel_ready" is Disabled->Recovering only; it must
    // not flip SessionStopped back to Recovering).
    switch (prev) {
    case TradingStateType::Disabled:
        if (reason == "channel_ready") return true;
        // 2026-12-07 (session-stop display fix): a channel_lost Disabled can
        // precede the session stop (SimNow channel died 14:55, stop fired
        // 14:59:30 on 2026-12-07) — the session scheduler must still own the
        // stopped state, otherwise the reconnect lands in Recovering and the
        // whole closed interval displays "Recovering" instead of
        // SessionStopped.  Restricted to channel_lost-origin Disabled: an
        // operator STOP (hotcmd_stop) keeps persisting.
        if (reason == "session_stop" && prevReason == "channel_lost") return true;
        // P0-1d (framework-alignment-upgrade-plan-20261204): EOD auto-disable
        // recovers at the NEXT session begin — session_end sets Disabled
        // (:3445) and without this the arbiter rejected the session_begin
        // downgrade, leaving every CONTINUOUS multi-day run (replay, or a
        // live process crossing the 01:00 night close into the 09:00 day
        // session without a restart) stuck Disabled forever.  Only an
        // EOD-entered Disabled recovers this way: an operator STOP
        // (hotcmd_stop) or channel_lost must persist across sessions.
        return reason == "session_begin" && prevReason == "session_end";
    case TradingStateType::SessionStopped:
        return reason == "session_resume";
    case TradingStateType::Panic:
        return reason == "blackout_expired";
    case TradingStateType::Recovering:
        return reason == "recovery_first_underlying_tick";
    case TradingStateType::GetFlat:
        return reason == "close_flatten_disarmed";
    case TradingStateType::Normal:
        return false;
    }
    // Operator hot-commands are always honoured regardless of origin.
    return reason.rfind("hotcmd_", 0) == 0;
}

} // namespace wt_option
