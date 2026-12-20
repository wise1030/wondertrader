#pragma once

#include "trading/PositionBook.h"

#include <cstdint>
#include <string>
#include <functional>
#include <memory>

namespace wt_option {

class PositionGuard {
public:
    struct Config {
        // Default 5 lots: covers the fill-report latency window (backtest:
        // one async batch; live: exchange/broker ack latency) during which
        // internal position is already adjusted but the broker snapshot is
        // not. |diff| beyond this still triggers the fail-safe path.
        int32_t tolerance = 5;
        double alertCooldownSec = 10.0;
        bool disableOnBreach = true;
        // C1: broker staleness — freeze new-opening trades when the broker
        // position feed is older than this (0 = disabled).
        // P1 (2026-11-18): default 0. The stale gate assumed a pushing
        // broker feed (ATP/Futu); CTP has no position push — snapshots only
        // arrive via query — so "snapshot aging" is normal operation there,
        // and td disconnect is already covered by channel_lost -> Disabled.
        // The breach gate stays active; TraderCTP now refreshes snapshots
        // every 30s (m_thrdPosQry) to feed its auto re-enable.
        double staleFreezeSec = 0;
        // C1: clamp internal position to broker when |diff| exceeds this
        // (0 = disabled; broker wins, discrepancy still alerted)
        int32_t clampLimit = 0;
        // C2: optimistic-reconciliation undo window (quantbox PositionTracker).
        // A broker-vs-internal adjustment made here is rolled back if a fill
        // arrives within this window. DEFAULT 0 = DISABLED: with 0, any
        // |diff| > tolerance keeps the legacy fail-safe behavior (alert +
        // disableOnBreach). Opt in explicitly once SimNow-validated.
        double undoWindowSec = 0.0;
        Config() = default;
    };

    using GetTimeFn = std::function<double()>;
    using DiscrepancyCallback = std::function<void(const std::string&, int32_t diff)>;

    PositionGuard() : m_cfg() {}
    explicit PositionGuard(const Config& cfg) : m_cfg(cfg) {}

    void onFill(bool isBuy, uint32_t qty);
    void onBrokerPosition(bool isLong, double vol);
    /// Full long/short snapshot entry point.  The current discrepancy model is
    /// net-based; this overload preserves that contract while accepting the
    /// authoritative PositionBook view.
    void onBrokerPosition(const PositionBook::InstrumentPosition& pos);

    bool isOK() const { return !m_disabled && !isBrokerStale(); }
    /// C1: true when broker feed went quiet beyond staleFreezeSec
    bool isBrokerStale() const;
    int32_t getDiff() const { return m_internalPos - m_brokerPos; }
    int32_t getInternalPos() const { return m_internalPos; }
    int32_t getBrokerPos() const { return m_brokerPos; }

    void reconcile();

    // P0 fix (2026-11-25): session/reconnect boundary reset — UN-initialize
    // the guard so the next broker snapshot re-baselines internal=broker
    // cleanly.  reconcile() is NOT usable at a boundary when no snapshot has
    // arrived yet: it would stamp brokerPos=0 as the basis and the first
    // real snapshot would read as a huge discrepancy (observed 00:35:22
    // 2026-11-25: 24+ contracts disabled right after restart).  Use reset()
    // there; reconcile() stays for callers that hold a fresh snapshot.
    void reset();

    void setGetTimeFn(GetTimeFn fn) { m_getTime = std::move(fn); }
    void setDiscrepancyCallback(DiscrepancyCallback cb) { m_callback = std::move(cb); }

private:
    Config m_cfg;
    int32_t m_internalPos = 0;
    int32_t m_brokerPos = 0;
    bool m_disabled = false;
    bool m_initialized = false;
    double m_lastAlertTime = 0;
    GetTimeFn m_getTime;
    DiscrepancyCallback m_callback;

    // C1/C2 state
    double m_lastBrokerUpdate = 0;      // timestamp of last broker report
    int32_t  m_pendingAdjust = 0;       // C2: adjustment awaiting undo window
    double   m_pendingAdjustTime = 0;

    // 2026-12-17 P1: CTP position snapshots arrive only on the periodic query
    // (~30s).  Internal position is updated immediately on fills, so comparing
    // it against the previous broker snapshot on every fill produced false
    // disables whenever a burst exceeded tolerance (observed 6-lot bursts on
    // 12-16 22:45 and 12-17 09:51).  Track fills since the last broker snapshot
    // and only confirm a real breach when the snapshot fails to absorb them
    // (or a mismatch persists past the confirmation grace).
    int32_t  m_fillsSinceBroker = 0;
    double   m_provisionalSince = 0;
    double   m_lastFillTime = 0;
    double   m_lastProvisionalLogTime = 0;

    void applyUndoIfDue(double now);
    void logProvisional(const char* why, int32_t diff, double now);
};

using PositionGuardPtr = std::shared_ptr<PositionGuard>;

} // namespace wt_option
