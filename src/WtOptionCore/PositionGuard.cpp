#include "PositionGuard.h"
#include "WTSLogger.h"
#include <cmath>
#include <algorithm>

namespace wt_option {

namespace {
// Confirmation window for a fill-driven discrepancy.  CTP position queries
// are ~30s apart; if a fill burst leaves internal ahead of the last broker
// snapshot, the next snapshot should absorb it.  If the mismatch still
// persists with no new fills (or survives a full grace period under
// continuous fills), treat it as a real divergence and fail safe.
constexpr double kFillConfirmSec = 60.0;
}

// C2: roll back a pending optimistic adjustment once its undo window expires
void PositionGuard::applyUndoIfDue(double now) {
    if (m_pendingAdjust == 0) return;
    double elapsed = now - m_pendingAdjustTime;
    if (m_cfg.undoWindowSec > 0 && elapsed < m_cfg.undoWindowSec)
        return;   // still inside the window, keep waiting for a fill

    // Window expired without an explaining fill -> commit the adjustment
    WTSLogger::log_by_cat("om_risk", LL_INFO,
        "PositionGuard: optimistic adjustment committed ({:+d}), internal={}",
        m_pendingAdjust, m_internalPos);
    m_pendingAdjust = 0;
}

bool PositionGuard::isBrokerStale() const {
    if (m_cfg.staleFreezeSec <= 0 || !m_initialized || !m_getTime)
        return false;
    return (m_getTime() - m_lastBrokerUpdate) > m_cfg.staleFreezeSec;
}

void PositionGuard::logProvisional(const char* why, int32_t diff, double now) {
    if (now - m_lastProvisionalLogTime < std::max(m_cfg.alertCooldownSec, 1.0) &&
        m_lastProvisionalLogTime != 0)
        return;
    m_lastProvisionalLogTime = now;
    WTSLogger::log_by_cat("om_risk", LL_WARN,
        "PositionGuard PROVISIONAL ({}): internal={} broker={} diff={} "
        "fillsSinceBroker={} — waiting for broker snapshot (not disabling)",
        why, m_internalPos, m_brokerPos, diff, m_fillsSinceBroker);
}

void PositionGuard::onFill(bool isBuy, uint32_t qty) {
    // P0 fix (2026-11-25): before the first broker snapshot there is no
    // baseline — counting fills into internal=0 would make any early fill
    // read as a huge discrepancy and disable the contract (same family as
    // the reconcile-at-boundary poisoning). Re-baseline happens at the next
    // snapshot instead.
    if (!m_initialized) return;

    int32_t signedQty = isBuy ? static_cast<int32_t>(qty) : -static_cast<int32_t>(qty);
    m_internalPos += signedQty;
    m_fillsSinceBroker += signedQty;
    if (m_getTime) m_lastFillTime = m_getTime();

    // C2: a fill inside the undo window explains the discrepancy — roll back
    // the optimistic adjustment instead of letting it double-count.
    if (m_pendingAdjust != 0 && m_getTime) {
        double now = m_getTime();
        if ((now - m_pendingAdjustTime) < m_cfg.undoWindowSec) {
            m_internalPos -= m_pendingAdjust;
            WTSLogger::log_by_cat("om_risk", LL_INFO,
                "PositionGuard: UNDO optimistic adjust ({:+d}) on fill, internal={}",
                m_pendingAdjust, m_internalPos);
            m_pendingAdjust = 0;
        }
    }

    // 2026-12-17 P1: NEVER disable on the fill itself.  The broker position
    // feed is a periodic snapshot (CTP ~30s query), so internal position is
    // expected to run ahead of m_brokerPos between snapshots.  Confirmation
    // happens on onBrokerPosition() once the snapshot has had a chance to
    // absorb the fills.  Still emit a rate-limited provisional alert for
    // observability.
    int32_t diff = m_internalPos - m_brokerPos;
    if (std::abs(diff) > m_cfg.tolerance) {
        double now = m_getTime ? m_getTime() : 0;
        logProvisional("fill", diff, now);
    }
}

void PositionGuard::onBrokerPosition(const PositionBook::InstrumentPosition& pos) {
    // Guard's discrepancy engine is currently signed-net.  Feed the net of the
    // full long/short snapshot; side detail remains available to callers.
    onBrokerPosition(true, pos.net());
}

void PositionGuard::onBrokerPosition(bool isLong, double vol) {
    int32_t signedVol = isLong ? static_cast<int32_t>(vol) : -static_cast<int32_t>(vol);

    if (!m_initialized) {
        m_internalPos = signedVol;
        m_brokerPos = signedVol;
        m_initialized = true;
        m_disabled = false;
        m_lastBrokerUpdate = m_getTime ? m_getTime() : 0;
        m_fillsSinceBroker = 0;
        m_provisionalSince = 0;
        WTSLogger::log_by_cat("om_risk", LL_INFO,
            "PositionGuard: initialized from broker pos={}", signedVol);
        return;
    }

    double now = m_getTime ? m_getTime() : 0;
    applyUndoIfDue(now);
    m_lastBrokerUpdate = now;
    const int32_t fillsSince = m_fillsSinceBroker;
    m_fillsSinceBroker = 0;

    // C2 (quantbox optimistic reconciliation): when the broker reports a
    // position that differs from internal by exactly the pending adjustment,
    // accept it. Otherwise, if we previously made no adjustment and the diff
    // appears, stage it optimistically (clamped below via clampLimit).
    if (m_pendingAdjust != 0) {
        m_internalPos -= m_pendingAdjust;   // settle previous adjustment first
        m_pendingAdjust = 0;
    }

    m_brokerPos = signedVol;

    int32_t diff = m_internalPos - m_brokerPos;
    if (std::abs(diff) > std::max(m_cfg.tolerance, 0)) {
        // C1: clamp — broker wins when the divergence blows past clampLimit
        if (m_cfg.clampLimit != 0 && std::abs(diff) > m_cfg.clampLimit) {
            WTSLogger::log_by_cat("om_risk", LL_WARN,
                "PositionGuard CLAMP: internal={} -> broker={} (diff={} > limit={})",
                m_internalPos, m_brokerPos, diff, m_cfg.clampLimit);
            m_internalPos = m_brokerPos;
            diff = 0;
        } else if (m_cfg.undoWindowSec > 0 && !m_disabled) {
            // Stage optimistic adjustment with rollback window
            m_pendingAdjust = -diff;                 // adjustment that would align
            m_internalPos = m_brokerPos;             // apply optimistically
            m_pendingAdjustTime = now;
            WTSLogger::log_by_cat("om_risk", LL_WARN,
                "PositionGuard: optimistic adjust {:+d} (undo window {:.1f}s)",
                m_pendingAdjust, m_cfg.undoWindowSec);
            diff = 0;
        }
    }

    // Re-evaluate breach state after any clamping/adjustment
    diff = m_internalPos - m_brokerPos;
    if (std::abs(diff) > m_cfg.tolerance) {
        // If fills landed since the previous broker snapshot, the current
        // snapshot may have been queried before those fills reached the
        // broker.  Give it one confirmation window before disabling.  With
        // no fills to explain the difference, the mismatch is real.
        const bool explainedByFills = (fillsSince != 0);
        if (explainedByFills) {
            if (m_provisionalSince == 0) m_provisionalSince = now;
            if (now - m_provisionalSince < kFillConfirmSec) {
                logProvisional("broker update", diff, now);
                return;
            }
        }

        if (m_cfg.disableOnBreach && !m_disabled) {
            m_disabled = true;
            WTSLogger::log_by_cat("om_risk", LL_ERROR,
                "PositionGuard: TRADING DISABLED due to position discrepancy "
                "(internal={} broker={} diff={})",
                m_internalPos, m_brokerPos, diff);
        }
        if (now - m_lastAlertTime >= m_cfg.alertCooldownSec || m_lastAlertTime == 0) {
            m_lastAlertTime = now;
            WTSLogger::log_by_cat("om_risk", LL_ERROR,
                "PositionGuard DISCREPANCY (broker update): internal={} broker={} diff={}",
                m_internalPos, m_brokerPos, diff);
            if (m_callback) m_callback("position", diff);
        }
    } else {
        m_provisionalSince = 0;
        if (m_disabled) {
            m_disabled = false;
            WTSLogger::log_by_cat("om_risk", LL_INFO,
                "PositionGuard: discrepancy resolved (diff={}), trading re-enabled", diff);
        }
    }
}

void PositionGuard::reconcile() {
    m_internalPos = m_brokerPos;
    m_pendingAdjust = 0;
    m_disabled = false;
    m_initialized = true;
    m_lastBrokerUpdate = m_getTime ? m_getTime() : 0;
    m_fillsSinceBroker = 0;
    m_provisionalSince = 0;
    WTSLogger::log_by_cat("om_risk", LL_INFO,
        "PositionGuard: reconciled to broker pos={}", m_brokerPos);
}

// P0 fix (2026-11-25): see header — boundary reset re-baselines from the
// NEXT broker snapshot instead of stamping a possibly-stale broker basis.
void PositionGuard::reset() {
    m_initialized = false;
    m_internalPos = 0;
    m_brokerPos = 0;
    m_pendingAdjust = 0;
    m_pendingAdjustTime = 0;
    m_disabled = false;
    m_lastBrokerUpdate = 0;
    m_fillsSinceBroker = 0;
    m_provisionalSince = 0;
    m_lastFillTime = 0;
    m_lastProvisionalLogTime = 0;
}

} // namespace wt_option
