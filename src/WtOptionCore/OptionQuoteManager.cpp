/*!
 * \file OptionQuoteManager.cpp
 * \brief Per-contract order lifecycle manager implementation
 *
 * Enhanced with incremental diffing, cancel throttle, cautious flipping,
 * scale factor, wait-for-cancels, PositionGuard/PositionOffsetMgr integration.
 */
#include "OptionQuoteManager.h"
#include "PositionOffsetMgr.h"
#include "PositionGuard.h"
#include "WTSLogger.h"

#include <algorithm>
#include <cmath>
#include <fstream>

namespace wt_option {

OptionQuoteManager::OptionQuoteManager(const std::string& code, const Config& cfg)
    : m_code(code), m_cfg(cfg)
{
    m_runtimeScale = m_cfg.scale_factor;
}

// ============================================================================
// updateOrders - core: incremental desired -> cancel old -> send new
// ============================================================================

int32_t OptionQuoteManager::updateOrders(const MultiMarket& desired, bool cancel_only)
{
    const double now = m_getTime ? m_getTime() : 0.0;
    m_lastUpdateCycleTime = now;
    scanCancelTimeouts(now);
    if (cancel_only) {
        // 2026-12-04 multilayer review: stop/GetFlat must be evaluated BEFORE
        // the stuck guard and BEFORE the per-day cancel gate.  A exhausted or
        // polluted local mirror must not silently leave orders resting during
        // SessionStopped.  The exchange may reject an over-cap cancel; that
        // rejection is safer than silently not attempting it.
        int32_t cancels = cancelSide(true, true) + cancelSide(false, true);

        // If previous contract-wide swept ids are still presumed-dead, a
        // per-order stop path cannot retry them (they are intentionally
        // excluded).  Periodically re-request the contract-wide sweep; with
        // the sent=0 fix this cannot manufacture cancel count or ghosts.
        if (presumedDeadCount() > 0) {
            const double intervalSec = std::max(1.0,
                m_cfg.cancel_ack_timeout_ms / 1000.0);
            if (now - m_lastEmergencySweepTime >= intervalSec) {
                m_lastEmergencySweepTime = now;
                sendCancelAll();
            }
        }
        return cancels;
    }

    if (m_cancelStuck) {
        if (now - m_lastCancelStuckLog > 30.0) {
            m_lastCancelStuckLog = now;
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "OQM: {} cancel ack stuck (retries exhausted), suppressing new orders", m_code);
        }
        return 0;
    }

    // Enhancement: Min intra-update period - rate limit updateOrders calls
    if (!cancel_only && m_cfg.min_intra_update_period_ms > 0 && m_getTime) {
        // P2 (2026-12-12): the outer `now` was already read from the same
        // m_getTime() a few lines above, and this guard requires m_getTime to
        // be set — so the local re-declaration was both a -Wshadow hit and
        // redundant.
        double elapsedMs = (now - m_lastUpdateTime) * 1000.0;
        if (m_lastUpdateTime > 0 && elapsedMs < m_cfg.min_intra_update_period_ms) {
            return 0;
        }
        m_lastUpdateTime = now;
    }

    // Enhancement: PositionGuard - check before trading
    // 2026-12-08: cancel_only passes MUST proceed — cancelling is
    // risk-reducing and is exempt from the guard freeze.  The unconditional
    // return dropped the session-stop cancels for a guard-disabled contract,
    // leaving its orders live on the exchange through the whole break
    // (observed 2026-12-08 10:14:31: SHFE.cu2701.C.94000 diff=+6 → orders
    // 540/545 uncalled).
    if (m_positionGuard && !m_positionGuard->isOK() && !cancel_only) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: {} PositionGuard DISABLED, skipping updateOrders", m_code);
        return 0;
    }

    if (!m_active) return 0;

    // A3: reject-retry backoff. While a full rejection is pending its 400ms
    // backoff, suppress automatic resends (diffing alone would refill the
    // rejected level instantly, defeating the retry mechanism). When due,
    // consume the latch so this pass proceeds as the retry attempt.
    if (m_retryPending) {
        if (m_getTime && getRetryDelayRemaining() > 0)
            return 0;
        m_retryPending = false;
    }

    // Enhancement: Avoid-trade with per-side comparison (incremental)
    const PriceSize& curBid = m_orderMarketTracker.getBestBid();
    const PriceSize& curAsk = m_orderMarketTracker.getBestAsk();
    const PriceSize& newBid = desired.getBestBid();
    const PriceSize& newAsk = desired.getBestAsk();

    bool bidSame = (curBid.empty() == newBid.empty()) &&
                   (curBid.empty() || (curBid.px() == newBid.px() && curBid.sz() == newBid.sz()));
    bool askSame = (curAsk.empty() == newAsk.empty()) &&
                   (curAsk.empty() || (curAsk.px() == newAsk.px() && curAsk.sz() == newAsk.sz()));

    // S0-9 (hardened 2026-12-13): a raw send-fail latch must NEVER block a
    // normal requote/cancel pass for 400ms (unlike entrust-reject backoff).
    // The CTG maintenance pass already gates retry drives on
    // getSendFailDelayRemaining() <= 0.  A changed desired price/qty is a
    // fresh quoting intent and earns a fresh retry budget.
    m_currentDesiredSnapshot = desired;
    m_sendFailNotedThisUpdate = false;
    auto sameLevel = [](const PriceSize& a, const PriceSize& b) {
        return a.empty() == b.empty()
            && (a.empty() || (a.px() == b.px() && a.sz() == b.sz()));
    };
    // Compare against the desired snapshot at the LAST FAILURE, not against
    // the live tracker (which stays empty while sends fail and would reset
    // the streak on every retry).
    const bool sameAsFailed =
        sameLevel(desired.getBestBid(), m_lastFailedDesired.getBestBid())
        && sameLevel(desired.getBestAsk(), m_lastFailedDesired.getBestAsk());
    if (m_sendFailStreak > 0 && !sameAsFailed) {
        m_sendFailStreak = 0;
        m_sendFailExhausted = false;
    }
    if (m_sendFailExhausted && sameAsFailed) {
        // Budget exhausted for this exact desired quote: check_markets still
        // stages UT_NEW when the initial send produced txns==0 (no OTD mirror),
        // so the main drain loop would otherwise re-pierce the gateway every
        // batch.  Allow cancels of stale live orders, suppress new sends until
        // the desired price/qty actually changes.
        cancelSide(true);
        cancelSide(false);
        return 0;
    }
    if (m_sendFailPending && (!m_getTime || getSendFailDelayRemaining() <= 0))
        m_sendFailPending = false;

    // P1-2: TTL expiry must run BEFORE the avoid_trade early return —
    // otherwise time_in_force_ms is silently disabled whenever the book is
    // unchanged (a TTL cancel does not change any price, so it is not a
    // trade and must not be skipped by the avoid-trade short-circuit).
    int32_t ttlTxns = expireTtl(now);

    if (m_cfg.avoid_trade && bidSame && askSame) return ttlTxns;

    // STP: prevent self-crossing
    if (!newBid.empty() && !newAsk.empty() && is_crossed(newBid.px(), newAsk.px())) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM STP: {} bid {} >= ask {}, skip", m_code, newBid.px(), newAsk.px());
        return 0;
    }

    // Enhancement: Apply scale factor to quantities
    uint32_t bidQty = newBid.empty() ? 0 :
        static_cast<uint32_t>(std::max(1.0, newBid.sz() * m_runtimeScale));
    uint32_t askQty = newAsk.empty() ? 0 :
        static_cast<uint32_t>(std::max(1.0, newAsk.sz() * m_runtimeScale));

    // Enhancement: Cautious flipping - block orders that would flip position
    bool blockBid = false, blockAsk = false;
    if (m_cfg.cautious_flipping) {
        if (m_position < 0 && bidQty > 0) {
            int32_t after = m_position + static_cast<int32_t>(bidQty);
            if (after > 0) blockBid = true;  // would flip from short to long
        }
        if (m_position > 0 && askQty > 0) {
            int32_t after = m_position - static_cast<int32_t>(askQty);
            if (after < 0) blockAsk = true;  // would flip from long to short
        }
    }

    // Potential position check
    int32_t potentialPos = m_position;
    if (!newBid.empty() && !blockBid) potentialPos += static_cast<int32_t>(bidQty);
    if (!newAsk.empty() && !blockAsk) potentialPos -= static_cast<int32_t>(askQty);

    if (m_cfg.check_potential_position && std::abs(potentialPos) > static_cast<int32_t>(m_cfg.max_position)) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: {} potential position {} > max {}", m_code, potentialPos, m_cfg.max_position);
        cancelSide(true);
        cancelSide(false);
        return 0;
    }

    // Hard flat after N fills
    if (m_cfg.hard_flat_after_n_fills > 0 && m_numFill >= m_cfg.hard_flat_after_n_fills) {
        if (!m_hardFlatMode) {
            m_hardFlatMode = true;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: {} HARD FLAT triggered (fills={})", m_code, m_numFill);
        }
    }

    // P1 batch-4.4, SEMANTICS CORRECTED (audit 11-20 night session): the
    // ladder originally keyed on m_numNewOrders — the count of EVERY new
    // order sent.  A market maker reprices constantly, so with
    // reject_max_new_orders=3 every contract froze into REJECT-ONLY 45s
    // after open and stale quotes got filled adversely (58 OQMs hit on
    // 2026-11-20).  quantbox intent is "stop re-quoting after N ENTRUST
    // REJECTS" — key the ladder on m_numReject (entrust failures only;
    // normal repricing never increments it).
    //  Tier 2 (hard flat): rejects >= hard_flat_after_n_new_orders ->
    //    cancel BOTH sides and latch hard-flat — only cancel_only calls do
    //    anything until resetCounters() (session begin).
    //  Tier 1 (reject-only): rejects >= reject_max_new_orders -> skip
    //    new/changed orders (cancels still flow via the cancel_only path
    //    above); logged ONCE on entry so a stuck ladder is visible.
    if (m_cfg.hard_flat_after_n_new_orders > 0
        && m_numReject >= m_cfg.hard_flat_after_n_new_orders) {
        if (!m_hardFlatMode) {
            m_hardFlatMode = true;
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "OQM: {} HARD FLAT after {} entrust rejects — cancelling both sides",
                m_code, m_numReject);
        }
        return cancelSide(true) + cancelSide(false);
    }
    if (m_hardFlatMode) return 0;   // latched until session reset
    if (m_cfg.reject_max_new_orders >= 0 && m_numReject >= m_cfg.reject_max_new_orders) {
        // P0 fix (2026-11-24): release the latch after a quiet window so a
        // recovered account / transient reject storm self-heals within the
        // session instead of staying dead until the next process restart.
        // Any new entrust reject re-latches (and re-logs, because the logged
        // flag resets below).
        const double quiet = (m_getTime && m_lastRejectTime > 0)
            ? (m_getTime() - m_lastRejectTime) : 0.0;
        if (!(m_cfg.reject_release_sec > 0 && quiet >= m_cfg.reject_release_sec)) {
            if (!m_rejectOnlyLogged) {
                m_rejectOnlyLogged = true;
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: {} REJECT-ONLY entered (entrust rejects={} >= {}); new orders suppressed",
                    m_code, m_numReject, m_cfg.reject_max_new_orders);
            }
            m_rejectOnlyMode = true;
            return 0;
        }
        m_numReject = 0;
        m_rejectRetryCount = 0;
        m_rejectOnlyLogged = false;
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "OQM: {} REJECT-ONLY released after {:.0f}s without new rejects",
            m_code, quiet);
    }
    m_rejectOnlyMode = false;

    // Enhancement: Cancel throttle - soft warn (once per excursion to avoid
    // the 70k/day warning storm observed on 2026-12-04)
    if (isCancelSoftWarn()) {
        if (!m_cancelSoftLogged) {
            m_cancelSoftLogged = true;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: {} cancel soft warn (cancels={})", m_code, m_numCancel);
        }
    } else {
        m_cancelSoftLogged = false;
    }

    // Enhancement: Wait-for-cancels - don't send new orders if cancels pending
    bool hasPendingCancels = false;
    for (const auto& o : m_bidOrders) if (o.cancelPending) { hasPendingCancels = true; break; }
    if (!hasPendingCancels)
        for (const auto& o : m_askOrders) if (o.cancelPending) { hasPendingCancels = true; break; }

    // Enhancement: Risk filter chain
    // A2: pre-trade limit checker (RiskLimitsEx) runs BEFORE the filter chain
    if (m_preTradeCheck && !hasPendingCancels) {
        std::string reason;
        if (!newBid.empty() && !blockBid) {
            uint32_t q = bidQty;
            if (!m_preTradeCheck(m_code, true, newBid.px(), q, m_position, reason)) {
                blockBid = true;
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: {} bid blocked by pre-trade limits: {}", m_code, reason);
            } else if (q != bidQty) {
                bidQty = q;   // checker truncated
            }
        }
        if (!newAsk.empty() && !blockAsk) {
            uint32_t q = askQty;
            if (!m_preTradeCheck(m_code, false, newAsk.px(), q, m_position, reason)) {
                blockAsk = true;
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: {} ask blocked by pre-trade limits: {}", m_code, reason);
            } else if (q != askQty) {
                askQty = q;
            }
        }
    }

    if (m_filterChain && !hasPendingCancels) {
        if (!newBid.empty() && !blockBid) {
            FilterContext fctx;
            fctx.code = m_code;
            fctx.isBuy = true;
            fctx.price = newBid.px();
            fctx.qty = bidQty;
            fctx.currentPosition = m_position;
            fctx.potentialPosition = potentialPos;  // B34a: pass computed potential, not raw current
            fctx.numCancels = m_numCancel;
            fctx.numNewOrders = m_numNewOrders;
            fctx.numReject = m_numReject;
            fctx.numFills = m_numFill;
            fctx.rightFlag = m_cfg.right_flag;      // B3
            if (m_filterChain->execute(fctx) == FilterResult::REJECTED) {
                blockBid = true;
            } else {
                bidQty = fctx.qty;  // B08 fix: adopt MODIFIED (truncated) qty
            }
        }
        if (!newAsk.empty() && !blockAsk) {
            FilterContext fctx;
            fctx.code = m_code;
            fctx.isBuy = false;
            fctx.price = newAsk.px();
            fctx.qty = askQty;
            fctx.currentPosition = m_position;
            fctx.potentialPosition = potentialPos;  // B34a
            fctx.numCancels = m_numCancel;
            fctx.numNewOrders = m_numNewOrders;
            fctx.numReject = m_numReject;
            fctx.numFills = m_numFill;
            fctx.rightFlag = m_cfg.right_flag;      // B3
            if (m_filterChain->execute(fctx) == FilterResult::REJECTED) {
                blockAsk = true;
            } else {
                askQty = fctx.qty;  // B08 fix
            }
        }
    }

    // A1: SHFE/INE close-side offset guard — cap close-direction quantity by
    // the closeable total so we never try to close more than we hold.
    if (m_cfg.enable_offset_guard && m_positionOffset) {
        if (!blockAsk && askQty > 0 && m_position > 0)
            applyOffsetGuard(askQty, false);   // selling to reduce longs
        if (!blockBid && bidQty > 0 && m_position < 0)
            applyOffsetGuard(bidQty, true);    // buying to reduce shorts
    }

    // === Incremental per-side update ===
    // Instead of cancel-all-then-resend, only cancel/send what changed.
    // TTL cancels were already issued above the avoid-trade short-circuit
    // (P1-2); carry their txn count so the TPS budget sees them.
    int32_t txns = ttlTxns;

    // Bid side
    if (blockBid) {
        txns += cancelSide(true);
    } else if (!bidSame) {
        PriceSize scaledBid(newBid.px(), static_cast<int32_t>(bidQty));
        txns += updateSide(true, scaledBid);
    }

    // Ask side
    if (blockAsk) {
        txns += cancelSide(false);
    } else if (!askSame) {
        PriceSize scaledAsk(newAsk.px(), static_cast<int32_t>(askQty));
        txns += updateSide(false, scaledAsk);
    }

    m_lastDesired = desired;
    return txns;
}

// ============================================================================
// S0-9 maintenance helpers (TTL expiry as a standalone pass)
// ============================================================================

int32_t OptionQuoteManager::expireTtl(double now)
{
    if (m_cfg.time_in_force_ms <= 0 || !m_getTime) return 0;

    int32_t ttlTxns = 0;
    const double ttl = m_cfg.time_in_force_ms / 1000.0;
    for (int i = 0; i < 2; ++i) {
        auto& orders = i == 0 ? m_bidOrders : m_askOrders;
        for (auto& o : orders) {
            if (o.active && !o.cancelPending && (now - o.issueTime) > ttl) {
                // L2 (live-pressure-test-review 12-01): the TTL expiry was the
                // one cancel path that never consulted canCancel() — the
                // requote paths gate (cancelSide), this loop did not, so ATM
                // strikes kept cycling "send -> TTL-cancel" straight through
                // the daily gate. Gate here like every other path: the order
                // simply rests one more cycle. Warn once per session.
                if (!canCancel()) {
                    if (!m_ttlGateLogged) {
                        m_ttlGateLogged = true;
                        WTSLogger::log_by_cat("om_quote", LL_WARN,
                            "OQM: {} TTL cancel blocked by canCancel gate "
                            "(numCancel={} >= trueMax={}) — order left resting",
                            m_code, m_numCancel, getTrueMaxCancels());
                    }
                    continue;
                }
                sendCancelById(o.localid);
                o.cancelPending = true;
                ++ttlTxns;
            }
        }
    }
    return ttlTxns;
}

// ============================================================================
// updateSide - incremental per-side update (diff desired vs current)
// ============================================================================

// ============================================================================
// trackOrder - record a newly sent order, superseding any active order at the
// same price. B21 fix: in quote-API mode the exchange replaces the resting
// quote and sendQuote returns a NEW localid — the old OrderState used to stay
// active under its stale id, desynchronizing the market tracker and
// avoid_trade logic.
// ============================================================================

void OptionQuoteManager::trackOrder(bool isBuy, double px, uint32_t sz, uint32_t localid)
{
    if (localid == 0) return;
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    // B21 fix applies ONLY to a native replacing quote API.  In buy/sell mode
    // a same-price submission does not replace the resting order; marking the
    // old id dead here would hide a real exchange layer and let later layers
    // stack (2026-12-04 multilayer review).
    const bool native_replace = m_cfg.enable_quote_api
        && m_cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED;
    if (native_replace) {
        for (auto& o : orders) {
            if (o.active && o.localid != localid &&
                std::abs(o.price - px) < 1e-6) {
                o.active = false;  // superseded (late acks for this id are ignored)
                o.phase = OrderState::Phase::Dead;
            }
        }
    }
    double now = m_getTime ? m_getTime() : 0;
    OrderState st;
    st.localid = localid; st.isBuy = isBuy; st.price = px; st.qty = sz;
    st.filled = 0; st.active = true; st.cancelPending = false;
    st.issueTime = now; st.acknowledged = false;
    st.phase = OrderState::Phase::New;   // C4: Live on first ack
    orders.push_back(std::move(st));
    m_numNewOrders++;
    if (m_orderIssued)
        m_orderIssued(isBuy, px, sz, localid);
}

int32_t OptionQuoteManager::updateSide(bool isBuy, const PriceSize& desired)
{
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    int32_t txns = 0;

    // If desired is empty: cancel all on this side
    if (desired.empty()) {
        if (canCancel()) txns += cancelSide(isBuy);
        return txns;
    }

    // Check if there's already an active order at the desired price
    int32_t missing = getMissingPriceLevelSize(desired.px(), static_cast<uint32_t>(desired.sz()), isBuy);

    if (missing == 0) {
        // Already have the right size at this price -> nothing to do
        return 0;
    }

    if (missing > 0) {
        // Need to add size - but with single-level quote API, we cancel and resend
        // (exchange quote API replaces the previous quote)

        // Wait-for-cancels: don't send new if cancels still pending
        bool hasPending = false;
        for (const auto& o : orders) {
            if (o.cancelPending) { hasPending = true; break; }
        }

        if (m_cfg.wait_for_cancels && hasPending) {
            // Skip for now, will retry next cycle
            return 0;
        }

        // Standard path: cancel old + send new quote
        if (canCancel()) {
            // Cancel orders at different prices
            for (auto& o : orders) {
                if (o.active && !o.cancelPending &&
                    std::abs(o.price - desired.px()) > 1e-6) {
                    sendCancelById(o.localid);
                    o.cancelPending = true;
                    ++txns;
                }
            }

            // If quote API replaces automatically, no need to cancel same-price orders
            if (!m_cfg.enable_quote_api) {
                // Non-quote API: need to cancel same-price orders too for size change
                for (auto& o : orders) {
                    if (o.active && !o.cancelPending) {
                        sendCancelById(o.localid);
                        o.cancelPending = true;
                        ++txns;
                    }
                }
            }
        }

        // Send new quote/order (A4: style-aware single leg)
        {
            // P0 fix (2026-11-25): enforce max_side_orders — parsed but never
            // checked, so with wait_for_cancels=false replacements went out
            // before cancel acks landed and one side could hold several live
            // orders (multi-layer ordBid/ordAsk in the UI was REAL backend
            // state). cancelPending still counts: until the ack lands the
            // venue may hold it. Cancels above stay unblocked (excess-size
            // reduction must never deadlock on this gate).
            // A native same-price quote replacement does not add a second
            // layer, so max_side_orders must not wait for a cancel ack that
            // was intentionally never requested. Any other-price live order
            // still forces the conservative cancel/ack path.
            bool nativeSamePriceReplace = false;
            if (m_cfg.enable_quote_api) {
                bool hasSame = false, hasOther = false;
                for (const auto& o : orders) {
                    if (!o.active) continue;
                    if (std::abs(o.price - desired.px()) <= 1e-6) hasSame = true;
                    else hasOther = true;
                }
                nativeSamePriceReplace = hasSame && !hasOther;
            }
            if (!nativeSamePriceReplace && m_cfg.max_side_orders > 0
                && activeSideCount(isBuy) >= m_cfg.max_side_orders)
                return txns;   // wait for acks; retry next cycle
            const uint32_t id = sendTracked(isBuy, desired.px(), static_cast<uint32_t>(desired.sz()));
            if (id != 0) {
                ++txns;
            }
        }
    } else {
        // missing < 0: too much size at this price -> need to cancel some
        if (m_cfg.enable_quote_api && m_cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED) {
            // Paired quote API on a replacing exchange: just resend with new
            // size (auto-replaces) — B21: track the NEW localid
            // This branch is already a native same-price replacement; it
            // cannot create an additional live layer, so no side-count gate.
            const uint32_t id = sendTracked(isBuy, desired.px(), static_cast<uint32_t>(desired.sz()));
            if (id != 0) {
                ++txns;
            }
        } else if (canCancel()) {
            // Buy/Sell mode or non-replacing venue: cancel same-price orders,
            // then resend with correct size
            for (auto& o : orders) {
                if (o.active && !o.cancelPending &&
                    std::abs(o.price - desired.px()) < 1e-6) {
                    sendCancelById(o.localid);
                    o.cancelPending = true;
                    ++txns;
                }
            }
            if (m_cfg.max_side_orders > 0 && activeSideCount(isBuy) >= m_cfg.max_side_orders)
                return txns;   // wait for the cancel acks before resending
            const uint32_t id = sendTracked(isBuy, desired.px(), static_cast<uint32_t>(desired.sz()));
            if (id != 0) {
                ++txns;
            }
        }
    }
    return txns;
}

// ============================================================================
// activeSideCount - P0 fix (2026-11-25): live orders on one side, including
// cancel-pending ones (the venue may still hold them until the ack lands).
// ============================================================================
uint32_t OptionQuoteManager::activeSideCount(bool isBuy) const
{
    const auto& orders = isBuy ? m_bidOrders : m_askOrders;
    uint32_t n = 0;
    for (const auto& o : orders)
        if (o.active) ++n;
    return n;
}

// ============================================================================
// getMissingPriceLevelSize - incremental diff: desired - current at price
// ============================================================================

int32_t OptionQuoteManager::getMissingPriceLevelSize(
    double price, uint32_t desiredSize, bool isBuy) const
{
    const auto& orders = isBuy ? m_bidOrders : m_askOrders;
    uint32_t currentSize = 0;
    for (const auto& o : orders) {
        if (o.active && !o.cancelPending && !o.presumedDead &&
            std::abs(o.price - price) < 1e-6) {
            currentSize += (o.qty - o.filled);
        }
    }
    return static_cast<int32_t>(desiredSize) - static_cast<int32_t>(currentSize);
}

// ============================================================================
// onOrderStatusChange - from strategy on_order callback
// ============================================================================

void OptionQuoteManager::onOrderStatusChange(uint32_t localid, bool isLong,
    double totalQty, double leftQty, double price, bool isCanceled)
{
    auto& orders = isLong ? m_bidOrders : m_askOrders;
    bool found = false;
    bool wasNewOrder = false;
    bool wasCancelPending = false;

    for (auto& o : orders) {
        if (o.localid == localid) {
            // B24 fix: qty is initialized with the target size at send time, so
            // `o.qty == 0` never fired — onOrderSent/latency stats were dead.
            wasNewOrder = !o.acknowledged;
            o.acknowledged = true;
            if (o.phase == OrderState::Phase::New)
                o.phase = OrderState::Phase::Live;   // C4

            if (isCanceled || leftQty == 0) {
                wasCancelPending = o.cancelPending;
                o.active = false;
                o.cancelPending = false;
                o.cancelRetry = 0;
                o.cancelSentTime = 0;
                o.phase = OrderState::Phase::Dead;   // C4
                o.presumedDead = false;
                o.unknownLiveAlerted = false;
                // ④ (live-pressure-test): day cancel counting moved to
                // send-time (sendCancelById / sendCancelAll) — the exchange
                // counts requests, and confirm-time counting under-counted
                // whenever acks were delayed or lost.
            } else if (o.cancelPending) {
                o.phase = OrderState::Phase::CancelPending;  // C4
            }
            o.qty = static_cast<uint32_t>(totalQty);
            o.filled = static_cast<uint32_t>(totalQty - leftQty);
            found = true;
            break;
        }
    }

    if (!found) {
        // A late terminal for a TTL-erased old id only proves that id is dead.
        // Keep frozen if other swept ids are still unknown-live.
        if (m_cancelStuck && presumedDeadCount() == 0)
            clearCancelStuck();
    }

    if (found) {
        orders.erase(std::remove_if(orders.begin(), orders.end(),
            [](const OrderState& o) { return !o.active; }),
            orders.end());
        // Only unfreeze when every swept/unknown-live id has reached a
        // terminal.  An UnTrd ack for one id must not expose remaining layers.
        if (presumedDeadCount() == 0)
            clearCancelStuck();
        rebuildOrderMarketTracker();

        // QuoteStatistics: all stats driven by callbacks (no hot-path overhead)
        if (m_quoteStats) {
            // New order confirmed (first ack from exchange)
            if (wasNewOrder) {
                m_quoteStats->onOrderSent(m_code);

                // Quote latency: tick -> order confirmed
                if (m_tickTimestampUs > 0) {
                    uint64_t now = m_getTime ? static_cast<uint64_t>(m_getTime() * 1000000) : 0;
                    if (now > m_tickTimestampUs) {
                        m_quoteStats->onQuoteLatency(m_code, now - m_tickTimestampUs);
                    }
                }
            }

            // Cancel confirmed
            if (isCanceled) {
                m_quoteStats->onCancel(m_code);
            }

            // Reject: canceled with no fill at all
            if (isCanceled && leftQty == totalQty) {
                m_quoteStats->onReject(m_code);
            }
        }

        // Enhancement: Reject retry - detect full rejection (canceled with no fill).
        // 2026-12-16: skip INTENTIONAL cancels (wasCancelPending — repricing /
        // TTL / stale-purge initiated by OQM itself). Their zero-fill ack is
        // expected and the next updateOrders diff already drives the new quote;
        // arming m_retryPending here caused 400ms suppression + 3x re-send churn.
        if (isCanceled && leftQty == totalQty && !wasCancelPending
            && m_rejectRetryCount < m_rejectMaxRetries) {
            m_rejectRetryCount++;
            m_lastRejectTime = m_getTime ? m_getTime() : 0;
            m_retryPending = true;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM reject retry: {} attempt {}/{} pending",
                m_code, m_rejectRetryCount, m_rejectMaxRetries);
        }

        // Push actual posted market to QuoteStatistics
        pushQuoteStats();
    }
}

// ============================================================================
// onOrderRejected - P1-1: WT on_entrust(bSuccess=false) has NO subsequent
// on_order terminal report.  Without this the OrderState stays active forever:
// getMissingPriceLevelSize counts it as live size at the level (missing==0,
// never re-sent), the reject-retry trigger never fires, and cancel-timeout
// scans ignore it.  Mirrors the terminal branch of onOrderStatusChange.
// Returns true when this OQM owned the localid.
// ============================================================================
bool OptionQuoteManager::onOrderRejected(uint32_t localid)
{
    bool found = false;
    for (int i = 0; i < 2; ++i) {
        auto& orders = i == 0 ? m_bidOrders : m_askOrders;
        for (auto& o : orders) {
            if (o.localid == localid && o.active) {
                o.active = false;
                o.cancelPending = false;
                o.cancelRetry = 0;
                o.cancelSentTime = 0;
                o.phase = OrderState::Phase::Dead;
                found = true;
            }
        }
    }
    if (!found) return false;

    for (int i = 0; i < 2; ++i) {
        auto& orders = i == 0 ? m_bidOrders : m_askOrders;
        orders.erase(std::remove_if(orders.begin(), orders.end(),
            [](const OrderState& o) { return !o.active; }), orders.end());
    }
    if (presumedDeadCount() == 0)
        clearCancelStuck();
    rebuildOrderMarketTracker();

    if (m_quoteStats)
        m_quoteStats->onReject(m_code);
    m_numReject++;   // P2-3: previously never incremented anywhere
    // P0 fix (2026-11-24): record the reject time unconditionally — the
    // reject-release window (reject_release_sec) keys on it, and the retry
    // pacing below only updated it while retry budget remained (after
    // exhaustion the window would have been measured from a stale stamp).
    m_lastRejectTime = m_getTime ? m_getTime() : 0;

    // Same retry policy as a zero-fill cancel: the level must come back.
    if (m_rejectRetryCount < m_rejectMaxRetries) {
        m_rejectRetryCount++;
        m_retryPending = true;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM reject retry (entrust): {} attempt {}/{} pending",
            m_code, m_rejectRetryCount, m_rejectMaxRetries);
    }

    pushQuoteStats();
    return true;
}

// ============================================================================
// onFill - from strategy on_trade callback
// ============================================================================

void OptionQuoteManager::onFill(uint32_t localid, bool isLong,
    double fill_px, uint32_t fill_qty)
{
    bool lateFill = false;
    if (m_getTime && m_lastUpdateCycleTime > 0) {
        double now = m_getTime();
        if ((now - m_lastUpdateCycleTime) > LATE_FILL_THRESHOLD) {
            lateFill = true;
            // Audit 2026-11-13 (v2 T1-7): late-fill detection is computed
            // but not yet consumed downstream (no behavioral change here);
            // void-cast to keep the instrumentation explicit.
            (void)lateFill;
            m_numLateFills++;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM late fill: {} {}@{} ({}s after update cycle #{})",
                m_code, fill_qty, fill_px,
                now - m_lastUpdateCycleTime, m_numLateFills);
        }
    }

    auto& orders = isLong ? m_bidOrders : m_askOrders;
    for (auto& o : orders) {
        if (o.localid == localid) {
            o.filled += fill_qty;
            // ③: a fill proves the swept order is alive (or was) — the
            // remaining size is real live size again.
            if (o.presumedDead) {
                o.presumedDead = false;
                o.presumedDeadTime = 0;
                o.unknownLiveAlerted = false;
            }
            break;
        }
    }

    m_position += (isLong ? 1 : -1) * static_cast<int32_t>(fill_qty);
    m_numFill++;

    // QuoteStatistics: only record fill count here.
    // Posted market snapshot (pushQuoteStats) is handled by the subsequent
    // onOrderStatusChange callback (WT calls on_trade then on_order with
    // updated leftQty), so we don't duplicate the work here.
    if (m_quoteStats) m_quoteStats->onFill(m_code);

    // Enhancement: Reset reject retry counter on successful fill
    m_rejectRetryCount = 0;
    m_retryPending = false;
}

// ============================================================================
// Cancel throttle
// ============================================================================

int32_t OptionQuoteManager::getTrueMaxCancels() const {
    if (m_cfg.max_cancels_allowed <= 0) return 0;  // unlimited
    int32_t trueMax = m_cfg.max_cancels_allowed;
    if (m_cfg.cancel_buffer > 0 && m_cfg.cancel_buffer < trueMax) {
        trueMax -= m_cfg.cancel_buffer;
    }
    return trueMax;
}

bool OptionQuoteManager::canCancel() const {
    if (m_cfg.max_cancels_allowed <= 0) return true;  // unlimited
    int32_t trueMax = getTrueMaxCancels();
    return m_numCancel < trueMax;
}

bool OptionQuoteManager::isCancelSoftWarn() const {
    return m_cfg.cancel_soft_max > 0 && m_numCancel >= m_cfg.cancel_soft_max;
}

// ============================================================================
// PositionGuard
// ============================================================================

bool OptionQuoteManager::isGuardOK() const {
    if (!m_positionGuard) return true;
    return m_positionGuard->isOK();
}

// ============================================================================
// Scale factor
// ============================================================================

void OptionQuoteManager::setScaleFactor(double scale) {
    m_runtimeScale = std::max(0.0, std::min(1.0, scale));
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OQM: {} scale factor set to {:.2f}", m_code, m_runtimeScale);
}

// ============================================================================
// Reject retry
// ============================================================================

double OptionQuoteManager::getRetryDelayRemaining() const {
    if (!m_retryPending || m_lastRejectTime <= 0 || !m_getTime) return 0;
    double elapsed = m_getTime() - m_lastRejectTime;
    double delay = m_rejectRetryDelayMs / 1000.0;
    if (elapsed >= delay) return 0;
    return delay - elapsed;
}

double OptionQuoteManager::getSendFailDelayRemaining() const {
    if (!m_sendFailPending || m_lastSendFailTime <= 0 || !m_getTime) return 0;
    const double elapsed = m_getTime() - m_lastSendFailTime;
    const double baseMs = m_cfg.send_fail_retry_delay_ms > 0 ? m_cfg.send_fail_retry_delay_ms : 400.0;
    const uint32_t shift = (m_sendFailStreak > 0) ? std::min(m_sendFailStreak - 1, 4u) : 0u;
    const double delay = (baseMs / 1000.0) * static_cast<double>(1u << shift);
    if (elapsed >= delay) return 0;
    return delay - elapsed;
}

void OptionQuoteManager::noteSendFailure() {
    const double now = m_getTime ? m_getTime() : 0.0;
    ++m_sendFailCount;
    if (!m_cfg.enable_send_fail_retry || m_cfg.send_fail_max_retries == 0)
        return;
    // Deterministic local blocks (channel down / forbidden backoff / price
    // limit) are already logged at the gateway — arming a 400ms retry loop
    // here would only spam WARN logs without ever reaching the wire.
    if (m_sendBlockedFn && m_sendBlockedFn(m_code))
        return;

    // Count ONE failed round per updateOrders pass even when both bid and ask
    // legs fail (consistent with N3' per-batch fault dedup).
    if (!m_sendFailNotedThisUpdate) {
        m_sendFailNotedThisUpdate = true;
        ++m_sendFailStreak;
        if (m_sendFailStreak > m_cfg.send_fail_max_retries) {
            m_sendFailPending = false;
            if (!m_sendFailExhausted) {
                m_sendFailExhausted = true;
                WTSLogger::log_by_cat("om_quote", LL_ERROR,
                    "OQM: {} send-fail retries exhausted (max={}) — auto retry paused until desired price/qty changes",
                    m_code, m_cfg.send_fail_max_retries);
            }
            return;
        }
    } else if (m_sendFailExhausted) {
        return;
    }
    if (!m_sendFailPending) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: {} new-order send FAILED (id=0) — level unrealized while the "
            "OTD mirror claims it is live; retry pending (count={}, streak={}/{})",
            m_code, m_sendFailCount, m_sendFailStreak, m_cfg.send_fail_max_retries);
    }
    m_sendFailPending = true;
    m_lastSendFailTime = now;
    m_lastFailedDesired = m_currentDesiredSnapshot;
}

uint32_t OptionQuoteManager::sendTracked(bool isBuy, double price, uint32_t qty) {
    const uint32_t id = sendSingle(isBuy, price, qty);
    if (id != 0) {
        trackOrder(isBuy, price, qty, id);
        m_sendFailPending = false;
        m_sendFailStreak = 0;
        m_sendFailExhausted = false;
    } else if (qty > 0 && price > 0) {
        // qty == 0 / price <= 0 is a local short-circuit in sendSingle, not a
        // gateway failure — do not arm the retry latch for it.
        noteSendFailure();
    }
    return id;
}

// ============================================================================
// resetCounters - B07: session lifecycle must clear lifetime counters,
// otherwise MaxCancel/MaxNewOrders/hard_flat thresholds permanently lock
// quoting after a few hours of market making.
// ============================================================================

void OptionQuoteManager::resetCounters() {
    m_numCancel = 0;
    m_numFill = 0;
    m_numNewOrders = 0;
    m_numReject = 0;
    m_numLateFills = 0;
    m_hardFlatMode = false;
    m_rejectOnlyMode = false;
    m_rejectOnlyLogged = false;
    m_rejectRetryCount = 0;
    m_retryPending = false;
    m_sendFailPending = false;
    m_sendFailCount = 0;
    m_sendFailStreak = 0;
    m_sendFailExhausted = false;
    m_ttlGateLogged = false;   // L2: re-arm the one-shot TTL gate warn per session
    m_cancelSoftLogged = false;
    m_stopCancelGateLogged = false;
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OQM: {} counters reset (session begin)", m_code);
}

// ============================================================================
// resetGuards — ④c: channel-ready guard-only reset (analysis/
// live-pressure-test-review-20261130.md ④). The 11-24 REJECT-ONLY lock fix
// put a FULL counter reset on channel_ready, which also zeroed the per-day
// exchange-cancel mirror on every mid-session reconnect (10:16 let P.86000
// reach 684 vs the 470 gate). Re-arm the run-state guards, keep the day.
// ============================================================================
void OptionQuoteManager::resetGuards() {
    m_rejectOnlyMode = false;
    m_rejectOnlyLogged = false;
    m_rejectRetryCount = 0;
    m_retryPending = false;
    m_sendFailPending = false;
    m_sendFailStreak = 0;
    m_sendFailExhausted = false;
    clearCancelStuck();
    m_cancelSoftLogged = false;
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OQM: {} guards reset (channel ready) — day counters kept (cancels={}, newOrders={})",
        m_code, m_numCancel, m_numNewOrders);
}

// ============================================================================
// notePermanentReject — ⑩: position/funds insufficiency (CTP 50/31…) is
// permanent for the rejected order; burning retries on it stretched
// REJECT-ONLY and fed the reject storm (269 OQM retries on 11-30).
// ============================================================================
void OptionQuoteManager::notePermanentReject() {
    if (m_rejectRetryCount < m_rejectMaxRetries || m_retryPending) {
        m_rejectRetryCount = m_rejectMaxRetries;
        m_retryPending = false;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: {} permanent reject — retry budget exhausted, no re-send", m_code);
    }
}

size_t OptionQuoteManager::presumedDeadCount() const {
    size_t n = 0;
    for (const auto& o : m_bidOrders)
        if (o.presumedDead) ++n;
    for (const auto& o : m_askOrders)
        if (o.presumedDead) ++n;
    return n;
}

// ============================================================================
// Private helpers
// ============================================================================

std::pair<uint32_t, uint32_t> OptionQuoteManager::sendQuote(
    double bidP, uint32_t bidQ, double askP, uint32_t askQ)
{
    if (!m_sendQuote) return {0, 0};
    return m_sendQuote(bidP, bidQ, askP, askQ);
}

// A4: style-aware single-leg issuer
// 2026-12-09: the style check happens HERE (OQM semantics), while the
// venue/interface choice happens in the gateway at send time:
//   paired  -> a one-sided PAIR intent (gateway routes to the quote API when
//              the venue/style allows, else splits into an order leg)
//   buy_sell -> a plain order leg (gateway submitLeg)
uint32_t OptionQuoteManager::sendSingle(bool isBuy, double price, uint32_t qty)
{
    if (qty == 0 || price <= 0) return 0;
    if (m_cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED) {
        auto ids = sendQuote(isBuy ? price : 0.0, isBuy ? qty : 0,
                             isBuy ? 0.0 : price, isBuy ? 0 : qty);
        return isBuy ? ids.first : ids.second;
    }
    if (m_sendSingle)
        return m_sendSingle(isBuy, price, qty);
    return 0;
}

// A1: close-side offset guard — cap by closeable total (today+prev combined;
// WT on_position does not expose the today/prev split, so we guard against the
// conservative combined figure and let the framework's action policy split).
void OptionQuoteManager::applyOffsetGuard(uint32_t& qty, bool isBuy)
{
    int32_t closeable = m_positionOffset->getCloseableTotal(isBuy);
    if ((int32_t)qty <= closeable) return;

    uint32_t capped = closeable > 0 ? (uint32_t)closeable : 0;
    WTSLogger::log_by_cat("om_quote", LL_WARN,
        "OQM offset-guard {}: close-direction {} {} -> capped to closeable {}",
        m_code, isBuy ? "buy" : "sell", qty, capped);
    qty = capped;
}

// C5: session-end counter dump for exchange-report reconciliation
void OptionQuoteManager::dumpCountersCsv(const std::string& path) const
{
    std::ofstream ofs(path, std::ios::app);
    if (!ofs.is_open()) {
        // 2026-11-27: this used to fail silently — the production directory
        // did not exist, so every "OQM counters dumped" log line for days
        // corresponded to NO file on disk.  Surface the failure.
        static std::atomic<uint64_t> s_dumpFail{0};
        const uint64_t n = ++s_dumpFail;
        if (n <= 20 || n % 100 == 0)
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: counter dump FAILED to open {} (count={}) — per-day "
                "cancel/order statistics are NOT being persisted", path, n);
        return;
    }
    // code,cancels,newOrders,fills,rejects,lateFills,position
    ofs << m_code << ',' << m_numCancel << ',' << m_numNewOrders << ','
        << m_numFill << ',' << m_numReject << ',' << m_numLateFills << ','
        << m_position << '\n';
}

uint32_t OptionQuoteManager::cancelPendingCount() const {
    uint32_t n = 0;
    for (const auto& o : m_bidOrders) if (o.active && o.cancelPending) ++n;
    for (const auto& o : m_askOrders) if (o.active && o.cancelPending) ++n;
    return n;
}

bool OptionQuoteManager::sendCancelById(uint32_t localid) {
    if (!m_cancelOrder) return false;
    const bool sent = m_cancelOrder(localid);
    if (sent) {
        // ④ (live-pressure-test): count on SEND — the exchange counts
        // requests. Confirm-time counting let in-flight acks jump past the
        // daily cap (P.86000 hit 684 vs the 470 gate on 11-30).
        m_numCancel++;
    }
    return sent;
}

void OptionQuoteManager::scanCancelTimeouts(double now)
{
    // 2026-12-04 multilayer review: presumed-dead orders are NOT purged back
    // into a quote-eligible state.  After the configured TTL they become
    // "unknown-live": they remain in activeSideCount (so max_side_orders keeps
    // blocking), stay excluded from missing-size math, and alert once.  Only
    // a terminal callback or explicit reconcile may clear them.
    if (m_cfg.presumed_dead_ttl_sec > 0) {
        for (auto* orders : {&m_bidOrders, &m_askOrders}) {
            for (auto& o : *orders) {
                if (!o.presumedDead || o.unknownLiveAlerted) continue;
                if (now - o.presumedDeadTime > m_cfg.presumed_dead_ttl_sec) {
                    o.unknownLiveAlerted = true;
                    WTSLogger::log_by_cat("om_quote", LL_ERROR,
                        "OQM: {} swept order id={} still unknown-live after {:.0f}s; "
                        "side remains blocked until terminal/reconcile",
                        m_code, o.localid, m_cfg.presumed_dead_ttl_sec);
                }
            }
        }
    }

    if (m_cfg.cancel_ack_timeout_ms <= 0) return;

    const double timeout = m_cfg.cancel_ack_timeout_ms / 1000.0;
    bool any_pending = false;
    bool sweep_needed = false;
    for (auto* orders : {&m_bidOrders, &m_askOrders}) {
        for (auto& o : *orders) {
            if (!o.active || !o.cancelPending) continue;
            any_pending = true;
            if (o.cancelSentTime == 0) {
                o.cancelSentTime = now;   // bootstrap for cancels sent before this watchdog
                continue;
            }
            if (now - o.cancelSentTime < timeout) continue;

            if (o.cancelRetry < m_cfg.cancel_max_retries && canCancel()) {
                o.cancelRetry++;
                o.cancelSentTime = now;
                sendCancelById(o.localid);
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: {} cancel ack timeout ({:.0f}ms), retry #{}/{} id={}",
                    m_code, m_cfg.cancel_ack_timeout_ms, o.cancelRetry,
                    m_cfg.cancel_max_retries, o.localid);
            } else if (!m_cancelStuck) {
                m_cancelStuck = true;
                if (m_cancelStuckSince <= 0) m_cancelStuckSince = now;
                sweep_needed = true;
            }
        }
    }
    if (sweep_needed) {
        // Last resort: the exchange-side cancel may be silently lost. Ask the
        // engine for a contract-wide cancel sweep, then keep the instrument
        // frozen until a terminal callback arrives.
        sendCancelAll();
        m_cancelStuck = true;
        if (m_cancelStuckSince <= 0) m_cancelStuckSince = now;
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} cancel ack lost after {} retries, cancelAll sweep issued; instrument frozen",
            m_code, m_cfg.cancel_max_retries);
    }
    // A swept order can still be unknown-live after its cancelPending flag is
    // cleared.  Do not let a quiet cancel watchdog (or an UnTrd ack for one
    // order) unfreeze the contract while other swept ids lack terminals.
    if (!any_pending && presumedDeadCount() == 0) clearCancelStuck();
}

uint32_t OptionQuoteManager::sendCancelAll() {
    if (!m_cancelAll) return 0;
    // 2026-12-04 multilayer review: call the contract-wide cancel BEFORE
    // marking anything.  sent==0 means the gateway did not report any cancel
    // request, so we must NOT mark local orders dead and must NOT consume the
    // exchange-cancel mirror by `marked`.  The caller keeps m_cancelStuck set;
    // orders stay blocking until a terminal callback / explicit reconcile.
    const uint32_t sent = m_cancelAll();
    if (sent == 0) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} contract-wide cancel returned 0 — orders remain blocking; "
            "no presumed-dead marking and no cancel-count fallback",
            m_code);
        return 0;
    }

    const double now = m_getTime ? m_getTime() : 0;
    uint32_t marked = 0;
    for (auto* orders : {&m_bidOrders, &m_askOrders}) {
        for (auto& o : *orders) {
            if (o.active && !o.presumedDead) {
                o.presumedDead = true;
                o.presumedDeadTime = now;
                o.cancelPending = false;
                o.cancelRetry = 0;
                o.cancelSentTime = 0;
                o.unknownLiveAlerted = false;
                ++marked;
            }
        }
    }

    // Count actual requests, never the local book size.  This removes the old
    // "fall back to marked" path that manufactured cancel volume when the
    // engine returned 0 and let presumed-dead TTL hide real layers.
    m_numCancel += static_cast<int32_t>(sent);
    m_orderMarketTracker.clear();
    WTSLogger::log_by_cat("om_quote", LL_WARN,
        "OQM: {} cancelAll sweep issued, {} local orders presumed-dead, "
        "cancels sent {} (day total {})",
        m_code, marked, sent, m_numCancel);
    return sent;
}

int32_t OptionQuoteManager::cancelSide(bool isBuy, bool ignore_daily_gate) {
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    int32_t sent = 0;  // B22a: count cancels issued THIS call
    if (ignore_daily_gate && !canCancel() && !m_stopCancelGateLogged) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} stop/reconcile cancel bypasses exhausted day gate "
            "(cancels={}); exchange may reject, but attempting is safer than "
            "silently leaving orders resting",
            m_code, m_numCancel);
        m_stopCancelGateLogged = true;
    }
    for (auto& o : orders) {
        if (o.active && !o.cancelPending && !o.presumedDead) {
            if (ignore_daily_gate || canCancel()) {
                sendCancelById(o.localid);
                o.cancelPending = true;
                sent++;
            }
        }
    }
    return sent;
}

void OptionQuoteManager::cancelByPrice(bool isBuy, double price) {
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    for (auto& o : orders) {
        if (o.active && !o.cancelPending && !o.presumedDead &&
            std::abs(o.price - price) < 1e-6) {
            if (canCancel()) {
                sendCancelById(o.localid);
                o.cancelPending = true;
            }
        }
    }
}

void OptionQuoteManager::rebuildOrderMarketTracker() {
    m_orderMarketTracker.clear();

    // Best bid = highest price among active buy orders
    double bestBidPx = -1;
    uint32_t bestBidRem = 0;
    for (const auto& o : m_bidOrders) {
        if (o.active && !o.presumedDead && o.filled < o.qty) {
            uint32_t rem = o.qty - o.filled;
            if (o.price > bestBidPx) {
                bestBidPx = o.price;
                bestBidRem = rem;
            }
        }
    }
    if (bestBidPx > 0) {
        m_orderMarketTracker.setBest(0, PriceSize(bestBidPx, static_cast<int32_t>(bestBidRem)));
    }

    // Best ask = lowest price among active sell orders
    double bestAskPx = 1e18;
    uint32_t bestAskRem = 0;
    for (const auto& o : m_askOrders) {
        if (o.active && !o.presumedDead && o.filled < o.qty) {
            uint32_t rem = o.qty - o.filled;
            if (o.price < bestAskPx) {
                bestAskPx = o.price;
                bestAskRem = rem;
            }
        }
    }
    if (bestAskPx < 1e18) {
        m_orderMarketTracker.setBest(1, PriceSize(bestAskPx, static_cast<int32_t>(bestAskRem)));
    }
}

bool OptionQuoteManager::is_crossed(double bidP, double askP) const {
    return bidP >= askP;
}

// ============================================================================
// pushQuoteStats - push actual posted market to QuoteStatistics
// Called from onOrderStatusChange/onFill callbacks (worker thread, not hot path)
// ============================================================================

void OptionQuoteManager::pushQuoteStats() {
    if (!m_quoteStats) return;

    // Extract actual posted market from order tracker
    const PriceSize& bid = m_orderMarketTracker.getBestBid();
    const PriceSize& ask = m_orderMarketTracker.getBestAsk();

    double bidPrice = bid.empty() ? 0 : bid.px();
    double bidQty   = bid.empty() ? 0 : bid.sz();
    double askPrice = ask.empty() ? 0 : ask.px();
    double askQty   = ask.empty() ? 0 : ask.sz();

    // Check if our quote is at market best
    // (simplified: assume best order is at best if it exists)
    bool isAtBest = (!bid.empty() && !ask.empty());

    m_quoteStats->onPostedMarket(m_code, bidPrice, bidQty,
                                  askPrice, askQty,
                                  m_cfg.tick_size,
                                  m_timeHHMM, m_secInMin,
                                  isAtBest);
}

} // namespace wt_option
