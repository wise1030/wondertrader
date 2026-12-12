/*!
 * \file OptionTimeService.h
 * \brief Per-strategy continuous event-time service.
 *
 * WonderTrader exposes seconds-of-day, which wraps at midnight.  Several
 * option-core modules use that value for durations (TPS window, TTL, EMA
 * decay, panic blackout, hedge cooldown), so a night session crossing 00:00
 * can freeze timers or make their deltas negative.
 *
 * This service keeps a per-instance day offset and treats a backwards step of
 * the seconds-of-day clock as a day rollover, except for a regression that
 * stays inside the night window (> 20:00 on both ends), which is an in-session
 * glitch rather than midnight (P0, 2026-12-12 — the earlier narrow rule only
 * fired on > 20:00 -> < 20:00 and so froze every EMA for a full day on
 * day-session-only products).  It deliberately does not try to be a global
 * clock: HftOptionStrategy owns one instance on the worker path and resets it
 * at session boundaries.
 */
#pragma once

#include "optioncoretypes.h"

namespace wt_option {

class OptionTimeService {
public:
    OptionTimeService() = default;

    /// Session-boundary hook.  The monotonic timeline intentionally survives:
    /// EMA filters and other stateful consumers may persist across sessions,
    /// and an idle period around midnight must not hide the day rollover.
    void reset() {
        // Deliberately no state change.  Keep both m_lastRawSecOfDay and
        // m_dayOffsetSec so the next sample can still be classified correctly.
    }

    /// Continuous strategy event time in seconds.  The context only needs the
    /// same interface as ctxTimeSeconds().
    template<typename Ctx>
    double nowSeconds(Ctx* ctx) {
        if (!ctx) return m_dayOffsetSec;
        const double raw = ctxTimeSeconds(ctx);

        // P0 (2026-12-12): a backwards step of the seconds-of-day clock is a
        // day rollover, EXCEPT when BOTH samples sit in the night window
        // (> 20:00) — that is an in-session regression inside a night session
        // and must not advance the day (behaviour preserved from the previous
        // rule and pinned by test_enhancements test_time_service_midnight_rollover).
        //
        // The old rule fired only on (last > 20:00 && raw < 20:00), so a
        // day-session-only product (CFFEX index options, no night session)
        // going 15:00 -> next-day 09:30 — a backwards jump with BOTH ends
        // below 20:00 — was never classified as a rollover.  nowSeconds() then
        // went backwards and every EMAFilter (secs<0 -> drop) stayed frozen for
        // the whole trading day while flow signals kept emitting stale
        // warmup-passed values.
        //
        // A 1s tolerance absorbs engine-clock millisecond jitter: an ordinary
        // 09:00 -> 08:59:59.9 sample must stay in-day.
        const double kRolloverToleranceSec = 1.0;
        const double kNightWindowSec = 20.0 * 3600.0;
        const bool backwards = raw + kRolloverToleranceSec < m_lastRawSecOfDay;
        const bool nightWindowRegression =
            m_lastRawSecOfDay > kNightWindowSec && raw > kNightWindowSec;
        if (m_haveRaw && backwards && !nightWindowRegression)
            m_dayOffsetSec += 24.0 * 3600.0;

        m_lastRawSecOfDay = raw;
        m_haveRaw = true;
        return m_dayOffsetSec + raw;
    }

private:
    bool   m_haveRaw = false;
    double m_lastRawSecOfDay = 0.0;
    double m_dayOffsetSec = 0.0;
};

} // namespace wt_option
