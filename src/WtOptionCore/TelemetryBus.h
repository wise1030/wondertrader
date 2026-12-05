/*!
 * \file TelemetryBus.h
 * \brief Unified telemetry sequence domain (§2.10 落点 A,
 *        framework-alignment-upgrade-plan-20261204): the five telemetry
 *        exits — UiBridge (realtime), AttributePublisher (log),
 *        OptionValueWriter (CSV), AnalysisRecorder (CSV), pushUiAlert
 *        (via UiBridge) — stamp their emissions from ONE process-wide
 *        monotonic sequence and register per-channel watermarks.
 *
 * Design notes:
 *  - The bus seq gives a TOTAL ORDER across all exits (unknown-live
 *    observability: "the file channel advanced past the UI channel" vs
 *    "the whole strategy stopped").
 *  - Per-channel gap detection stays on each channel's OWN counter (the
 *    UiBridge eventSeq keeps its FIFO-overflow gap semantics — bus
 *    allocations by other channels must NOT pollute it).
 *  - File channels register watermarks WITHOUT changing their CSV formats
 *    (the full-rewrite series files are consumed by column name via
 *    /api/series; per-row seq would be rewritten away — the watermark is
 *    the observable, exposed in the snapshot perf section).
 *  - Watermarks are cheap: one atomic increment + a small mutex map update
 *    per emission (all channels are low-rate: events per batch, files ~1Hz).
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace wt_option {

class TelemetryBus {
public:
    struct Watermark {
        uint64_t seq = 0;        // last bus seq this channel emitted
        uint64_t wallMs = 0;     // wall clock of that emission
        uint64_t count = 0;      // total emissions this channel (process life)
    };

    /// Stamp an emission on `channel`: allocate the next global seq and
    /// update the channel watermark.  Returns the allocated seq.
    static uint64_t next(const char* channel) {
        const uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t nowMs = wallMs();
        std::lock_guard<std::mutex> lk(s_mtx);
        Watermark& w = s_marks[channel];
        w.seq = seq;
        w.wallMs = nowMs;
        ++w.count;
        return seq;
    }

    /// Current watermark for a channel (seq==0 when it never emitted).
    static Watermark watermark(const std::string& channel) {
        std::lock_guard<std::mutex> lk(s_mtx);
        auto it = s_marks.find(channel);
        return it != s_marks.end() ? it->second : Watermark{};
    }

    /// All channel watermarks (snapshot perf section).
    static std::vector<std::pair<std::string, Watermark>> watermarks() {
        std::lock_guard<std::mutex> lk(s_mtx);
        return std::vector<std::pair<std::string, Watermark>>(s_marks.begin(), s_marks.end());
    }

    /// The current global sequence value (last allocated).
    static uint64_t current() { return s_seq.load(std::memory_order_relaxed); }

    static uint64_t wallMs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }

private:
    inline static std::atomic<uint64_t> s_seq{0};
    inline static std::mutex s_mtx;
    inline static std::map<std::string, Watermark> s_marks;
};

} // namespace wt_option
