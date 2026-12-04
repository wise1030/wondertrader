/*!
 * \file OptionTimeService.h
 * \brief Per-strategy continuous event-time service.
 *
 * WonderTrader exposes seconds-of-day, which wraps at midnight.  Several
 * option-core modules use that value for durations (TPS window, TTL, EMA
 * decay, panic blackout, hedge cooldown), so a night session crossing 00:00
 * can freeze timers or make their deltas negative.
 *
 * This service keeps a per-instance day offset and detects only the normal
 * late-night → early-morning transition.  It deliberately does not try to be
 * a global clock: HftOptionStrategy owns one instance on the worker path and
 * resets it at session boundaries.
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

        // P0-1b (framework-alignment-upgrade-plan-20261204.md §3.4): WIDE
        // rollover window.  The old narrow rule (last > 23:00 && raw < 01:00)
        // missed the case where NO sample arrives between 00:00 and 01:00
        // (thin night session, or a product whose night session ends before
        // midnight, e.g. rb 23:00): the next sample is 09:00 of the NEW day,
        // the raw clock looks like a huge BACKWARDS jump, and every EMAFilter
        // (secs<0 -> drop) freezes for the entire day while flow signals keep
        // emitting their stale warmup-passed values.  New rule: a sample after
        // 20:00 followed by a sample before 20:00 is a rollover — within any
        // legal day (09-15) / night (21-01) session the seconds-of-day clock
        // never moves from >20:00 to <20:00 without crossing midnight.
        // Arbitrary in-session regressions (e.g. 23:59 -> 21:30) stay above
        // 20:00 on the raw side and do NOT advance the day.
        if (m_haveRaw && m_lastRawSecOfDay > 20.0 * 3600.0 && raw < 20.0 * 3600.0)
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
