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
#include "WTSLogger.h"
#include <atomic>
#include <chrono>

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
        // 2026-12-16: day-rollover window guard. A genuine rollover only moves
        // from an afternoon/evening close (>= 14:00) to an early-morning open
        // (<= 12:00 next day). An intra-day regression (e.g. 10:35 -> 10:14
        // from a delayed timer/snapshot sample) must NEVER add 86400s — doing
        // so jumped nowSeconds +24h and falsely expired volcurve_max_age(900s),
        // flipping curvesReady=false until the next fit publish.
        const bool rolloverWindow =
            m_lastRawSecOfDay >= 14.0 * 3600.0 && raw <= 12.0 * 3600.0;
        if (m_haveRaw && backwards && !nightWindowRegression && rolloverWindow) {
            m_dayOffsetSec += 24.0 * 3600.0;
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "OptionTimeService: day rollover applied (last={:.1f}s raw={:.1f}s offset={:.0f}s)",
                m_lastRawSecOfDay, raw, m_dayOffsetSec);
        } else if (m_haveRaw && backwards && !nightWindowRegression && !rolloverWindow) {
            // Preserve the legacy non-clamping return value (pinned by
            // test_time_service_midnight_rollover), but surface intra-day
            // regressions at most once per 60s wall time.
            static std::atomic<uint64_t> s_lastWarnMs{0};
            const uint64_t nowMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            if (nowMs - s_lastWarnMs.load(std::memory_order_relaxed) >= 60000) {
                s_lastWarnMs.store(nowMs, std::memory_order_relaxed);
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "OptionTimeService: intra-day backward step ignored (last={:.1f}s raw={:.1f}s, no +86400s)",
                    m_lastRawSecOfDay, raw);
            }
        }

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
