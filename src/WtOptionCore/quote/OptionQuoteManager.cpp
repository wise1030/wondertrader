/*!
 * \file OptionQuoteManager.cpp
 * \brief Per-contract order lifecycle manager implementation
 *
 * Enhanced with incremental diffing, cancel throttle, cautious flipping,
 * scale factor, wait-for-cancels, PositionGuard/PositionOffsetMgr integration.
 */
#include "OptionQuoteManager.h"
#include "risk/PositionOffsetMgr.h"
#include "risk/PositionGuard.h"
#include "WTSLogger.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>

namespace wt_option {

namespace {
bool isCffexContractCode(const std::string& code)
{
    static const char kEx[] = "CFFEX";
    const std::size_t dot = code.find('.');
    const std::size_t len = (dot == std::string::npos) ? code.size() : dot;
    if (len != 5) return false;
    for (std::size_t i = 0; i < 5; ++i) {
        if (std::toupper(static_cast<unsigned char>(code[i])) != kEx[i]) return false;
    }
    return true;
}
} // namespace

OptionQuoteManager::OptionQuoteManager(const std::string& code, const Config& cfg)
    : m_code(code), m_cfg(cfg)
{
    m_runtimeScale = m_cfg.scale_factor;
}

// ============================================================================
// updateOrders - core: incremental desired -> cancel old -> send new
// ============================================================================

int32_t OptionQuoteManager::updateOrders(const MultiMarket& desired, bool cancel_only,
                                         bool close_only)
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
        int32_t cancels = 0;
        if (m_cfg.quote_style == Config::QS_PAIRED) {
            // Pair-aware sweep covers every current AND old generation plus
            // ordinary orders, and marks only the legs actually sent.
            cancels = static_cast<int32_t>(sendCancelAll());
        } else {
            cancels = cancelSide(true, true) + cancelSide(false, true);
        }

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

    // An invalid quote configuration suppresses NEW pair submissions while
    // preserving all cancel/risk-reduction paths. It never silently changes
    // quoting_mode or falls back to ordinary buy/sell legs.
    if (!m_cfg.quoting_config_valid && !cancel_only && !close_only) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} quoting configuration invalid — new quotes suppressed; cancels remain active",
            m_code);
        return 0;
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

    if (m_cfg.quote_style == Config::QS_PAIRED) {
        // P3: RFQ 仲裁复用上方全部风控/持仓/价格带/自成交门禁（默认关闭时零行为变化）。
        if (m_cfg.enable_rfq_response && !close_only) {
            return processRfqArbitration(desired, newBid.px(), bidQty, blockBid,
                                         newAsk.px(), askQty, blockAsk, ttlTxns);
        }
        return updatePair(desired, close_only, newBid.px(), bidQty, blockBid,
                          newAsk.px(), askQty, blockAsk, ttlTxns);
    }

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
                if (sendCancelById(o.localid)) {
                    o.cancelPending = true;
                    o.cancelSentTime = now;
                    ++ttlTxns;
                }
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
    // Ordinary orders never replace an exchange order merely because a new
    // same-price request was sent. Native quote pairs use trackQuotePair and
    // conservatively cancel/wait before sending a replacement generation.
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

    if (desired.empty()) {
        if (canCancel()) txns += cancelSide(isBuy);
        return txns;
    }

    const int32_t missing = getMissingPriceLevelSize(
        desired.px(), static_cast<uint32_t>(desired.sz()), isBuy);
    if (missing == 0)
        return 0;

    bool hasPending = false;
    for (const auto& o : orders) {
        if (o.cancelPending) { hasPending = true; break; }
    }
    if (m_cfg.wait_for_cancels && hasPending)
        return 0;

    // buy_sell ordinary orders NEVER replace an exchange order. Cancel every
    // active same-side order and wait for the ack before sending the new size.
    // Native quote mode never enters updateSide (it uses updatePair).
    if (canCancel()) {
        for (auto& o : orders) {
            if (o.active && !o.cancelPending) {
                if (sendCancelById(o.localid)) {
                    o.cancelPending = true;
                    o.cancelSentTime = m_getTime ? m_getTime() : 0;
                    ++txns;
                }
            }
        }
    }

    if (m_cfg.max_side_orders > 0 && activeSideCount(isBuy) >= m_cfg.max_side_orders)
        return txns;   // cancel-pending layers still count until terminal

    const uint32_t id = sendTracked(isBuy, desired.px(),
                                    static_cast<uint32_t>(desired.sz()));
    if (id != 0)
        ++txns;
    return txns;
}

// ============================================================================
// Native quote pair — one complete two-leg submission, conservative
// cancel-before-requote, and explicit CloseOnly handling.
// ============================================================================

bool OptionQuoteManager::hasActiveCloseOrder() const
{
    for (const auto* orders : {&m_bidOrders, &m_askOrders})
        for (const auto& o : *orders)
            if (o.active && o.closeOrder)
                return true;
    return false;
}

bool OptionQuoteManager::hasUnresolvedPair() const
{
    for (const auto& item : m_pairs) {
        const PairState& pair = item.second;
        if (!pair.bidTerminal || !pair.askTerminal || pair.cancelInFlight
            || pair.cancelRetryPending || pair.rejectPending)
            return true;
    }
    return false;
}

bool OptionQuoteManager::hasUnresolvedQuoteState() const
{
    for (const auto* orders : {&m_bidOrders, &m_askOrders})
        for (const auto& o : *orders)
            if (o.active)
                return true;
    return hasUnresolvedPair();
}

void OptionQuoteManager::trackQuotePair(double bidPx, uint32_t bidQty, uint32_t bidId,
                                        double askPx, uint32_t askQty, uint32_t askId)
{
    const uint64_t key = bidId;
    const double now = m_getTime ? m_getTime() : 0;

    OrderState bid;
    bid.localid = bidId;
    bid.pairKey = key;
    bid.isBuy = true;
    bid.price = bidPx;
    bid.qty = bidQty;
    bid.active = true;
    bid.issueTime = now;
    bid.phase = OrderState::Phase::New;
    m_bidOrders.push_back(bid);

    OrderState ask;
    ask.localid = askId;
    ask.pairKey = key;
    ask.isBuy = false;
    ask.price = askPx;
    ask.qty = askQty;
    ask.active = true;
    ask.issueTime = now;
    ask.phase = OrderState::Phase::New;
    m_askOrders.push_back(ask);

    PairState pair;
    pair.key = key;
    pair.bidId = bidId;
    pair.askId = askId;
    pair.generation = ++m_pairGeneration;
    m_pairs[key] = pair;
    m_orderPairs[bidId] = key;
    m_orderPairs[askId] = key;
    m_currentPairKey = key;
    if (m_orderIssued) {
        m_orderIssued(true, bidPx, bidQty, bidId);
        m_orderIssued(false, askPx, askQty, askId);
    }

    // One physical quote request = one logical new order for risk ladders.
    ++m_numNewOrders;
    rebuildOrderMarketTracker();
}

uint32_t OptionQuoteManager::trackCloseOrder(bool isBuy, double price,
                                             uint32_t qty, uint32_t localid)
{
    if (localid == 0)
        return 0;
    trackOrder(isBuy, price, qty, localid);
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    for (auto& o : orders) {
        if (o.localid == localid) {
            o.closeOrder = true;
            break;
        }
    }
    return localid;
}

int32_t OptionQuoteManager::handleQuoteClose(const MultiMarket& desired,
                                             double bidPx, uint32_t bidQty,
                                             bool blockBid, double askPx,
                                             uint32_t askQty, bool blockAsk)
{
    // A close order already in flight owns the reducing flow. Never cancel it
    // here and never stack a second close generation.
    if (hasActiveCloseOrder()) {
        m_lastDesired = desired;
        return 0;
    }

    // Every unresolved NEW/OLD quote generation and ordinary order must reach
    // a safe terminal first. Only then may the reducing leg be sent.
    if (hasUnresolvedQuoteState()) {
        const uint32_t sent = sendCancelAll();
        m_lastDesired = desired;
        return static_cast<int32_t>(sent);
    }

    int32_t txns = 0;
    if (!blockBid && bidPx > 0 && bidQty > 0 && m_sendClose) {
        const uint32_t id = m_sendClose(true, bidPx, bidQty);
        if (id != 0) {
            trackCloseOrder(true, bidPx, bidQty, id);
            ++txns;
        } else {
            noteSendFailure(SendKind::Ordinary);
        }
    }
    if (!blockAsk && askPx > 0 && askQty > 0 && m_sendClose) {
        const uint32_t id = m_sendClose(false, askPx, askQty);
        if (id != 0) {
            trackCloseOrder(false, askPx, askQty, id);
            ++txns;
        } else {
            noteSendFailure(SendKind::Ordinary);
        }
    }
    m_lastDesired = desired;
    return txns;
}

int32_t OptionQuoteManager::updatePair(const MultiMarket& desired, bool closeOnly,
                                       double bidPx, uint32_t bidQty, bool blockBid,
                                       double askPx, uint32_t askQty, bool blockAsk,
                                       int32_t ttlTxns)
{
    if (closeOnly)
        return handleQuoteClose(desired, bidPx, bidQty, blockBid,
                                askPx, askQty, blockAsk) + ttlTxns;

    const bool bidValid = !blockBid && bidPx > 0 && bidQty > 0;
    const bool askValid = !blockAsk && askPx > 0 && askQty > 0;

    // Market-making is strictly two-sided. Any missing/blocked leg suppresses
    // the WHOLE pair; no zero-qty quote and no ordinary single-leg fallback.
    if (!bidValid || !askValid) {
        const uint32_t sent = hasUnresolvedQuoteState() ? sendCancelAll() : 0;
        m_lastDesired = desired;
        return static_cast<int32_t>(sent) + ttlTxns;
    }

    const PriceSize& curBid = m_orderMarketTracker.getBestBid();
    const PriceSize& curAsk = m_orderMarketTracker.getBestAsk();
    const bool same = curBid.px() == bidPx && curBid.sz() == static_cast<int32_t>(bidQty)
        && curAsk.px() == askPx && curAsk.sz() == static_cast<int32_t>(askQty);
    if (same && !hasActiveCloseOrder()) {
        m_lastDesired = desired;
        return ttlTxns;
    }

    // v1 does not assume native replacement. Cancel EVERY unresolved old
    // generation/ordinary order and wait for safe terminals before sending the
    // next pair. This may add latency, but it cannot stack two live pairs.
    if (hasUnresolvedQuoteState()) {
        const uint32_t sent = sendCancelAll();
        m_lastDesired = desired;
        return static_cast<int32_t>(sent) + ttlTxns;
    }

    const auto ids = sendQuote(bidPx, bidQty, askPx, askQty);
    if (ids.first == 0 || ids.second == 0) {
        noteSendFailure(SendKind::Quote);
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} native quote submission failed (ids={},{}) — no fallback",
            m_code, ids.first, ids.second);
        m_lastDesired = desired;
        return ttlTxns;
    }

    trackQuotePair(bidPx, bidQty, ids.first, askPx, askQty, ids.second);
    m_sendFailPending = false;
    m_sendFailStreak = 0;
    m_sendFailExhausted = false;
    m_lastDesired = desired;
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OQM: {} native quote pair sent gen={} bid={}x{} id={} ask={}x{} id={}",
        m_code, m_pairGeneration, bidPx, bidQty, ids.first,
        askPx, askQty, ids.second);
    return 1 + ttlTxns;
}

// ============================================================================
// P3: 单合约 RFQ 意图仲裁（复用 PairState / sendCancelAll / trackQuotePair）
// ============================================================================

bool OptionQuoteManager::submitRfq(const std::string& rfqKey, const std::string& rfqId, double recvTimeSec)
{
    if (!m_cfg.enable_rfq_response || m_cfg.quote_style != Config::QS_PAIRED || !m_sendRfqQuote)
        return false;
    if (rfqKey.empty() || rfqId.empty() || m_rfqQueue.size() >= OptionRfqLedger::kMaxPerContract)
        return false;
    if (rfqKey == m_activeRfqKey)
        return false;
    for (const auto& item : m_rfqQueue) {
        if (item.rfqKey == rfqKey)
            return false;
    }
    m_rfqQueue.push_back(RfqIntent{rfqKey, rfqId, recvTimeSec});
    return true;
}

bool OptionQuoteManager::prioritizeRfq(const std::string& rfqKey)
{
    if (rfqKey.empty() || rfqKey == m_activeRfqKey)
        return false;
    auto it = std::find_if(m_rfqQueue.begin(), m_rfqQueue.end(),
        [&](const RfqIntent& a) { return a.rfqKey == rfqKey; });
    if (it == m_rfqQueue.end())
        return false;
    std::rotate(m_rfqQueue.begin(), it, it + 1);
    return true;
}

bool OptionQuoteManager::ignoreRfq(const std::string& rfqKey)
{
    bool found = false;
    for (auto it = m_rfqQueue.begin(); it != m_rfqQueue.end(); ++it) {
        if (it->rfqKey == rfqKey) {
            m_rfqQueue.erase(it);
            found = true;
            break;
        }
    }
    if (m_activeRfqPairKey != 0 && m_activeRfqKey == rfqKey) {
        sendCancelAll();
        found = true;
    }
    if (found)
        notifyRfq(rfqKey, RfqState::Manual, 0, 0, "ignored by operator");
    return found;
}

void OptionQuoteManager::resetRfqPending()
{
    // 先收集 key，避免 notify 回调间接修改 m_rfqQueue 时迭代器失效
    std::vector<std::string> keys;
    for (const auto& item : m_rfqQueue) keys.push_back(item.rfqKey);
    m_rfqQueue.clear();
    m_rfqNextSendTime = 0.0;
    for (const auto& k : keys)
        notifyRfq(k, RfqState::Canceled, 0, 0, "rfq pending queue reset");
}

void OptionQuoteManager::notifyRfq(const std::string& key, RfqState st,
                                   uint32_t bidId, uint32_t askId, const char* reason)
{
    if (m_rfqStateNotify)
        m_rfqStateNotify(key, st, bidId, askId, reason);
}

int32_t OptionQuoteManager::processRfqArbitration(const MultiMarket& desired,
                                                  double bidPx, uint32_t bidQty, bool blockBid,
                                                  double askPx, uint32_t askQty, bool blockAsk,
                                                  int32_t ttlTxns)
{
    const double now = m_getTime ? m_getTime() : 0.0;
    const double windowSec = m_cfg.rfq_response_window_ms / 1000.0;
    checkActiveRfqCompletion();

    // 1. 过期询价禁发：逐笔出队并标记 Expired
    while (!m_rfqQueue.empty() && now - m_rfqQueue.front().recvTimeSec > windowSec) {
        notifyRfq(m_rfqQueue.front().rfqKey, RfqState::Expired, 0, 0, "response window elapsed");
        m_rfqQueue.pop_front();
    }

    const bool bidValid = !blockBid && bidPx > 0 && bidQty > 0;
    const bool askValid = !blockAsk && askPx > 0 && askQty > 0;
    const PriceSize& curBid = m_orderMarketTracker.getBestBid();
    const PriceSize& curAsk = m_orderMarketTracker.getBestAsk();
    const bool same = curBid.px() == bidPx && curBid.sz() == static_cast<int32_t>(bidQty)
        && curAsk.px() == askPx && curAsk.sz() == static_cast<int32_t>(askQty);

    // 2. 活跃 RFQ pair：minHold 内除风控硬触发外不撤；过 minHold 后按复用开关/窗口/目标偏离决定
    if (m_activeRfqPairKey != 0) {
        const double heldMs = (now - m_activeRfqSentTime) * 1000.0;
        if (!blockBid && !blockAsk && heldMs < m_cfg.rfq_min_hold_ms) {
            m_lastDesired = desired;
            return ttlTxns;   // P4.1: 最小留存时长保护（防刚回应即撤导致不被交易所认定）
        }
        if (!blockBid && !blockAsk && bidValid && askValid && same) {
            if (m_cfg.rfq_pair_counts_as_continuous || heldMs <= m_cfg.rfq_response_window_ms) {
                m_lastDesired = desired;
                return ttlTxns;
            }
        }
        const uint32_t sent = sendCancelAll();
        m_lastDesired = desired;
        return static_cast<int32_t>(sent) + ttlTxns;
    }

    // 3. 无待回应 RFQ：回落到既有连续报价逻辑
    if (m_rfqQueue.empty())
        return updatePair(desired, false, bidPx, bidQty, blockBid, askPx, askQty, blockAsk, ttlTxns);

    // P4.1: 通道未就绪时保持排队等待恢复（窗口到期由第 1 步判 Expired），绝不误标 Unsupported
    if (m_rfqChannelReady && !m_rfqChannelReady()) {
        m_lastDesired = desired;
        return ttlTxns;
    }

    // 4. RFQ 出队：风控硬拦截优先，绝不凑回应率突破风控
    const RfqIntent front = m_rfqQueue.front();
    if (blockBid || blockAsk) {
        notifyRfq(front.rfqKey, RfqState::BlockedByRisk, 0, 0, "risk/position/offset gate blocked");
        m_rfqQueue.pop_front();
        return ttlTxns;
    }
    // P4.1 (F8): RFQ 专属价差/最小数量义务校验——不满足则不发出违规回应，标记 BlockedByRisk
    if (m_cfg.rfq_max_spread > 0.0 && (askPx - bidPx) > m_cfg.rfq_max_spread + 1e-9) {
        notifyRfq(front.rfqKey, RfqState::BlockedByRisk, 0, 0, "spread exceeds rfq_max_spread");
        m_rfqQueue.pop_front();
        return ttlTxns;
    }
    if (m_cfg.rfq_min_qty > 0.0 && (bidQty < m_cfg.rfq_min_qty || askQty < m_cfg.rfq_min_qty)) {
        notifyRfq(front.rfqKey, RfqState::BlockedByRisk, 0, 0, "qty below rfq_min_qty");
        m_rfqQueue.pop_front();
        return ttlTxns;
    }
    if (!bidValid || !askValid || now < m_rfqNextSendTime) {
        m_lastDesired = desired;
        return ttlTxns;   // 等待有效双边行情 / RFQ 独立退避结束，窗口到期按 Expired 处理
    }

    // 4b. v6.3 (CFFEX): 交易所不依据 ForQuoteSysID 而按询价后时间窗内是否对该合约报价认定（CTP 指南 p.45）。
    // 若当前已有健康在场连续 pair（未在撤单/拒单处理中、未 presumedDead、价量满足义务），直接记
    // CoveredByContinuous 终态结清——不撤换连续 pair、不发新单、不占每秒发送预算、立即进账本完成环。
    // 若无合规连续 pair 在场，则落入第 5/6 步发送 ForQuoteSysID 留空的专用原生报价 pair，同样满足 CFFEX 窗口认定。
    if (m_cfg.rfq_cffex_continuous_covers && isCffexContractCode(m_code) && m_currentPairKey != 0) {
        auto pit = m_pairs.find(m_currentPairKey);
        if (pit != m_pairs.end()) {
            const PairState& ps = pit->second;
            auto legHealthy = [](const std::vector<OrderState>& orders, uint32_t id) {
                for (const auto& o : orders) {
                    if (o.localid == id)
                        return o.active && !o.presumedDead && !o.cancelPending && o.filled < o.qty;
                }
                return false;
            };
            const bool liveOk = !ps.bidTerminal && !ps.askTerminal
                && !ps.cancelInFlight && !ps.cancelRetryPending && !ps.rejectPending
                && legHealthy(m_bidOrders, ps.bidId) && legHealthy(m_askOrders, ps.askId)
                && curBid.px() > 0 && curAsk.px() > 0 && curBid.sz() > 0 && curAsk.sz() > 0
                && !hasActiveCloseOrder();
            const bool spreadOk = m_cfg.rfq_max_spread <= 0.0
                || (curAsk.px() - curBid.px()) <= m_cfg.rfq_max_spread + 1e-9;
            const bool qtyOk = m_cfg.rfq_min_qty <= 0.0
                || (curBid.sz() >= m_cfg.rfq_min_qty && curAsk.sz() >= m_cfg.rfq_min_qty);
            if (liveOk && spreadOk && qtyOk) {
                const uint32_t cBidId = ps.bidId, cAskId = ps.askId;
                m_rfqQueue.pop_front();
                m_lastDesired = desired;
                notifyRfq(front.rfqKey, RfqState::CoveredByContinuous, cBidId, cAskId,
                          "covered by live continuous quote (CFFEX window rule)");
                WTSLogger::log_by_cat("om_quote", LL_INFO,
                    "OQM: {} RFQ covered by live continuous pair key={} bidId={} askId={} (CFFEX window rule)",
                    m_code, front.rfqKey, cBidId, cAskId);
                return ttlTxns;
            }
        }
    }

    // 5. 旧连续 pair（或其他代次）未安全终态前，先撤旧等待，绝不叠加双 pair
    if (hasUnresolvedQuoteState()) {
        const uint32_t sent = sendCancelAll();
        m_lastDesired = desired;
        return static_cast<int32_t>(sent) + ttlTxns;
    }

    // 6. 发送带询价号的原生回应 pair（策略侧当前 theo 价量，经上方风控截断）
    // P4.1: 全局每秒发送预算在真正发单前检查；预算不足保留队列下一拍重试，不丢弃也不误标限流终态
    if (m_rfqSendBudget && !m_rfqSendBudget()) {
        m_lastDesired = desired;
        return ttlTxns;
    }
    const auto ids = m_sendRfqQuote(bidPx, bidQty, askPx, askQty, front.rfqId);
    if (ids.first == 0 || ids.second == 0) {
        if (ids.first != 0) sendCancelAll();
        if (m_rfqChannelReady && !m_rfqChannelReady()) {
            m_rfqNextSendTime = now + 0.5;   // 瞬态断链：保留队列，RFQ 独立退避
            m_lastDesired = desired;
            return ttlTxns;
        }
        notifyRfq(front.rfqKey, RfqState::Unsupported, 0, 0, "gateway quoteInsertRfq unsupported or failed");
        m_rfqQueue.pop_front();
        // P4.1 (F5): 不再调用 noteSendFailure，避免污染连续报价退避；改用 RFQ 独立退避
        m_rfqNextSendTime = now + 0.5;
        m_lastDesired = desired;
        return ttlTxns;
    }

    trackQuotePair(bidPx, bidQty, ids.first, askPx, askQty, ids.second);
    m_activeRfqKey = front.rfqKey;
    m_activeRfqPairKey = ids.first;
    m_activeRfqSentTime = now;
    m_activeRfqFilled = false;
    m_rfqQueue.pop_front();
    m_sendFailPending = false;
    m_sendFailStreak = 0;
    m_sendFailExhausted = false;
    m_lastDesired = desired;
    notifyRfq(front.rfqKey, RfqState::Quoted, ids.first, ids.second, "rfq response pair sent");
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OQM: {} RFQ pair sent key={} bid={}x{} id={} ask={}x{} id={}",
        m_code, front.rfqKey, bidPx, bidQty, ids.first, askPx, askQty, ids.second);
    return 1 + ttlTxns;
}

void OptionQuoteManager::checkActiveRfqCompletion()
{
    if (m_activeRfqPairKey == 0)
        return;
    auto it = m_pairs.find(m_activeRfqPairKey);
    if (it == m_pairs.end()) {
        m_activeRfqPairKey = 0;
        m_activeRfqKey.clear();
        m_activeRfqSentTime = 0.0;
        m_activeRfqFilled = false;
        return;
    }
    const PairState& pair = it->second;
    if (!pair.bidTerminal || !pair.askTerminal)
        return;

    const RfqState st = m_activeRfqFilled ? RfqState::Filled
        : (pair.rejectCounted ? RfqState::Rejected : RfqState::Canceled);
    notifyRfq(m_activeRfqKey, st, pair.bidId, pair.askId,
              m_activeRfqFilled ? "rfq filled" : (pair.rejectCounted ? "rfq rejected" : "rfq pair terminal"));
    m_activeRfqPairKey = 0;
    m_activeRfqKey.clear();
    m_activeRfqSentTime = 0.0;
    m_activeRfqFilled = false;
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
    bool wasPresumedDead = false;
    uint64_t pairKey = 0;

    for (auto& o : orders) {
        if (o.localid == localid) {
            // B24 fix: qty is initialized with the target size at send time, so
            // `o.qty == 0` never fired — onOrderSent/latency stats were dead.
            wasNewOrder = !o.acknowledged;
            pairKey = o.pairKey;
            o.acknowledged = true;
            if (o.phase == OrderState::Phase::New)
                o.phase = OrderState::Phase::Live;   // C4

            if (isCanceled || leftQty == 0) {
                wasCancelPending = o.cancelPending;
                wasPresumedDead = o.presumedDead;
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
        if (m_cancelStuck && presumedDeadCount() == 0
            && cancelPendingCount() == 0 && !hasUnresolvedPair())
            clearCancelStuck();
    }

    if (found) {
        orders.erase(std::remove_if(orders.begin(), orders.end(),
            [](const OrderState& o) { return !o.active; }),
            orders.end());
        if (pairKey != 0 && (isCanceled || leftQty == 0))
            markQuoteLegTerminal(localid);
        // Only unfreeze when every swept/unknown-live id has reached a
        // terminal.  An UnTrd ack for one id must not expose remaining layers.
        if (presumedDeadCount() == 0 && cancelPendingCount() == 0
            && !hasUnresolvedPair())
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

            // Reject: canceled with no fill and NOT initiated by OQM itself
            // (repricing / TTL / pair-cancel / cancelAll sweep).  Mirrors the
            // 2026-12-16 retry gate below: intentional zero-fill cancels are
            // normal buy_sell maintenance, not exchange/broker rejects.
            // Pair rejects are counted once per pair in finalizePairReject().
            if (isCanceled && leftQty == totalQty && !wasCancelPending
                && !wasPresumedDead && pairKey == 0) {
                m_quoteStats->onReject(m_code);
            }
        }

        // Enhancement: Reject retry - detect full rejection (canceled with no fill).
        // 2026-12-16: skip INTENTIONAL cancels (wasCancelPending — repricing /
        // TTL / stale-purge initiated by OQM itself). Their zero-fill ack is
        // expected and the next updateOrders diff already drives the new quote;
        // arming m_retryPending here caused 400ms suppression + 3x re-send churn.
        if (isCanceled && leftQty == totalQty && !wasCancelPending
            && pairKey == 0 && m_rejectRetryCount < m_rejectMaxRetries) {
            m_rejectRetryCount++;
            m_lastRejectTime = m_getTime ? m_getTime() : 0;
            m_retryPending = true;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM reject retry: {} attempt {}/{} pending",
                m_code, m_rejectRetryCount, m_rejectMaxRetries);
        }

        // Push actual posted market to QuoteStatistics
        pushQuoteStats();
        checkActiveRfqCompletion();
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
    uint64_t pairKey = 0;
    bool found = false;
    for (int i = 0; i < 2; ++i) {
        auto& orders = i == 0 ? m_bidOrders : m_askOrders;
        for (auto& o : orders) {
            if (o.localid == localid && o.active) {
                pairKey = o.pairKey;
                o.active = false;
                o.cancelPending = false;
                o.cancelRetry = 0;
                o.cancelSentTime = 0;
                o.phase = OrderState::Phase::Dead;
                found = true;
            }
        }
    }

    // A native quote leg remains owned after its OrderState was erased by an
    // earlier terminal callback. The session-lifetime localid->pair mapping is
    // the tombstone that prevents an unowned report or a second pair count.
    if (pairKey == 0) {
        auto mapping = m_orderPairs.find(localid);
        if (mapping != m_orderPairs.end())
            pairKey = mapping->second;
    }

    for (int i = 0; i < 2; ++i) {
        auto& orders = i == 0 ? m_bidOrders : m_askOrders;
        orders.erase(std::remove_if(orders.begin(), orders.end(),
            [](const OrderState& o) { return !o.active; }),
            orders.end());
    }

    if (pairKey != 0) {
        auto it = m_pairs.find(pairKey);
        if (it == m_pairs.end())
            return false;
        PairState& pair = it->second;
        if (pair.rejectCounted)
            return true;   // duplicate second-leg callback, already finalized
        pair.rejectPending = true;
        markQuoteLegTerminal(localid);
        rebuildOrderMarketTracker();
        if (!pair.rejectCounted) {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "OQM: {} pair={} first-leg reject id={} — retry frozen until sibling terminal",
                m_code, pairKey, localid);
        }
        if (presumedDeadCount() == 0 && cancelPendingCount() == 0
            && !hasUnresolvedPair())
            clearCancelStuck();
        return true;
    }

    if (!found)
        return false;

    if (presumedDeadCount() == 0 && cancelPendingCount() == 0
        && !hasUnresolvedPair())
        clearCancelStuck();
    rebuildOrderMarketTracker();

    if (m_quoteStats)
        m_quoteStats->onReject(m_code);
    ++m_numReject;
    m_lastRejectTime = m_getTime ? m_getTime() : 0;

    if (m_rejectRetryCount < m_rejectMaxRetries) {
        ++m_rejectRetryCount;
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

    if (m_activeRfqPairKey != 0) {
        auto pit = m_orderPairs.find(localid);
        if (pit != m_orderPairs.end() && pit->second == m_activeRfqPairKey)
            m_activeRfqFilled = true;
    }

    m_position += (isLong ? 1 : -1) * static_cast<int32_t>(fill_qty);
    m_numFill++;

    // QuoteStatistics: only record fill count here.
    // Posted market snapshot (pushQuoteStats) is handled by the subsequent
    // onOrderStatusChange callback (WT calls on_trade then on_order with
    // updated leftQty), so we don't duplicate the work here.
    if (m_quoteStats) m_quoteStats->onFill(m_code);

    // A fill never clears a pair reject that is still waiting for its sibling
    // terminal. Once the pair is fully resolved the normal fill reset applies.
    if (!hasUnresolvedPair()) {
        m_rejectRetryCount = 0;
        m_retryPending = false;
    }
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

void OptionQuoteManager::noteSendFailure(SendKind kind) {
    const double now = m_getTime ? m_getTime() : 0.0;
    ++m_sendFailCount;
    if (!m_cfg.enable_send_fail_retry || m_cfg.send_fail_max_retries == 0)
        return;
    // Deterministic local blocks (channel down / forbidden backoff / price
    // limit) are already logged at the gateway — arming a 400ms retry loop
    // here would only spam WARN logs without ever reaching the wire.
    if (m_sendBlockedFn && m_sendBlockedFn(m_code, kind))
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
    std::vector<uint32_t> ids;
    if (m_sendSingleIds) {
        // P1-7: full-id seam.  Keep sendSingle's guards (native quote mode
        // blocks single-leg sends; qty/price short-circuit is not a failure).
        if (m_cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED) {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "OQM: {} single-leg send attempted in native quote mode — blocked", m_code);
        } else if (qty != 0 && price > 0) {
            ids = m_sendSingleIds(isBuy, price, qty);
            ids.erase(std::remove(ids.begin(), ids.end(), 0u), ids.end());
        }
    } else {
        const uint32_t id = sendSingle(isBuy, price, qty);
        if (id != 0) ids.push_back(id);
    }

    if (!ids.empty()) {
        const uint32_t n = static_cast<uint32_t>(ids.size());
        if (n > 1)
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: {} one request split into {} localids — tracking ALL of them "
                "(qty {} divided evenly, remainder on the first)", m_code, n, qty);
        // Track EVERY id: an untracked leg is never cancelled and never
        // counted in live size.  The framework's own split rule is not visible
        // here, so the qty is divided evenly — an approximation that is
        // strictly better than dropping the legs.
        const uint32_t base = qty / n;
        const uint32_t rem = qty % n;
        for (uint32_t i = 0; i < n; ++i)
            trackOrder(isBuy, price, base + (i == 0 ? rem : 0), ids[i]);
        m_sendFailPending = false;
        m_sendFailStreak = 0;
        m_sendFailExhausted = false;
        return ids[0];
    }
    if (qty > 0 && price > 0) {
        // qty == 0 / price <= 0 is a local short-circuit, not a gateway
        // failure — do not arm the retry latch for it.
        noteSendFailure(SendKind::Ordinary);
    }
    return 0;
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
    if (m_activeRfqPairKey != 0 && !m_activeRfqKey.empty())
        notifyRfq(m_activeRfqKey, RfqState::Canceled, 0, 0, "session reset");
    resetRfqPending();
    m_activeRfqKey.clear();
    m_activeRfqPairKey = 0;
    m_activeRfqSentTime = 0.0;
    m_activeRfqFilled = false;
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

// A4: style-aware single-leg issuer. buy_sell uses the ordinary sender.
// Native quote mode NEVER enters this path: a single leg or a zero-qty pair
// is not a valid representation. CloseOnly uses the dedicated sendClose seam.
uint32_t OptionQuoteManager::sendSingle(bool isBuy, double price, uint32_t qty)
{
    if (qty == 0 || price <= 0) return 0;
    if (m_cfg.quote_style == OptionQuoteManager::Config::QS_PAIRED) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} single-leg send attempted in native quote mode — blocked", m_code);
        return 0;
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

// C5: write this contract's counter row to an open snapshot stream for
// exchange-report reconciliation.  File creation / atomic replacement is
// owned by OptionTradingGrid::dumpCountersCsv.
void OptionQuoteManager::dumpCountersCsv(std::ostream& os) const
{
    // code,cancels,newOrders,fills,rejects,lateFills,position
    os << m_code << ',' << m_numCancel << ',' << m_numNewOrders << ','
       << m_numFill << ',' << m_numReject << ',' << m_numLateFills << ','
       << m_position << '\n';
}

// ============================================================================
// onCancelRejected - 2026-12-20 (P0-2) cancel-reject seam
// ============================================================================
bool OptionQuoteManager::onCancelRejected(uint32_t localid, bool alreadyTerminal)
{
    const double now = m_getTime ? m_getTime() : 0;
    bool known = false;

    for (auto* orders : {&m_bidOrders, &m_askOrders}) {
        for (auto& o : *orders) {
            if (o.localid != localid) continue;
            known = true;
            if (!o.active) continue;   // already terminal here — nothing to release
            if (alreadyTerminal) {
                // The exchange refused because the order is ALREADY gone
                // (fully filled or already canceled).  Re-sending only
                // reproduces the same error, so stop the retry loop and keep
                // the leg presumed-dead: we do NOT know whether it filled, so
                // the side stays blocked until the terminal status push (or a
                // reconcile) resolves it, and the unknown-live TTL alert still
                // fires if that push never arrives.
                o.cancelPending = false;
                o.cancelRetry = 0;
                o.cancelSentTime = 0;
                o.presumedDead = true;
                o.presumedDeadTime = now;
                o.unknownLiveAlerted = false;
            } else {
                // Genuine cancel reject: the previous attempt failed.  Restart
                // the wait window so the watchdog opens a NEW attempt (its own
                // retry budget still bounds the loop).
                o.cancelSentTime = now;
            }
        }
    }

    auto mapping = m_orderPairs.find(localid);
    if (mapping != m_orderPairs.end()) {
        auto it = m_pairs.find(mapping->second);
        if (it != m_pairs.end()) {
            known = true;
            PairState& pair = it->second;
            if (!(pair.bidTerminal && pair.askTerminal)) {
                if (alreadyTerminal) {
                    // Stop duplicate quoteActions for this pair; the legs stay
                    // unresolved until their own terminal pushes arrive.
                    pair.cancelInFlight = false;
                    pair.cancelRetryPending = false;
                    pair.cancelSentTime = 0;
                } else {
                    // Release the in-flight latch so the watchdog may open a
                    // new attempt (design §4.6: CancelRejected 走撤单恢复).
                    pair.cancelInFlight = false;
                    pair.cancelRetryPending = true;
                    pair.cancelSentTime = now;
                }
            }
        }
    }

    if (known)
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: {} cancel reject id={} alreadyTerminal={} — {}",
            m_code, localid, alreadyTerminal,
            alreadyTerminal
                ? "retries stopped, leg presumed-dead awaiting terminal push"
                : "in-flight latch released for a new attempt");
    return known;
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
        if (m_quoteStats) m_quoteStats->onPhysicalCancel(m_code);   // P1-6
    }
    return sent;
}

bool OptionQuoteManager::sendCancelRetry(uint32_t localid)
{
    const bool sent = m_cancelRetry ? m_cancelRetry(localid)
        // Test/legacy wiring fallback. Production wires the explicit retry seam.
        : (m_cancelOrder && m_cancelOrder(localid));
    // P1-6: a retry IS a new physical request (the Adapter's retry endpoint
    // opens the next attempt explicitly).  m_numCancel stays owned by the
    // callers — cancelQuotePair counts the pair attempt itself.
    if (sent && m_quoteStats) m_quoteStats->onPhysicalCancel(m_code);
    return sent;
}

int32_t OptionQuoteManager::cancelQuotePair(uint64_t pairKey, bool forceRetry)
{
    auto it = m_pairs.find(pairKey);
    if (it == m_pairs.end())
        return 0;
    PairState& pair = it->second;
    if (pair.bidTerminal && pair.askTerminal)
        return 0;
    // Same in-flight attempt: every entry point collapses to one physical
    // request. A watchdog/CancelRejected retry explicitly opens a new attempt.
    if (pair.cancelInFlight && !forceRetry)
        return 0;

    const uint32_t representative = !pair.bidTerminal ? pair.bidId : pair.askId;
    const bool sent = forceRetry ? sendCancelRetry(representative)
                                 : (m_cancelOrder && m_cancelOrder(representative));
    // P1-6: the non-retry branch sends one quoteAction directly (sendCancelRetry
    // already reported the retry branch).
    if (sent && !forceRetry && m_quoteStats)
        m_quoteStats->onPhysicalCancel(m_code);
    const double now = m_getTime ? m_getTime() : 0;
    if (!sent) {
        if (isCancelPhysicallyInFlight(representative)) {
            // P1.1 (AlreadyPending): physical cancel is still in flight at the plugin.
            // Keep the pair latch, consume wait budget on explicit watchdog retry WITHOUT
            // counting a new physical cancel, so a lost terminal converges to CancelStuck.
            pair.cancelInFlight = true;
            pair.cancelRetryPending = false;
            pair.cancelSentTime = now;
            if (forceRetry)
                ++pair.cancelAttempts;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: {} pair={} cancel already in-flight (AlreadyPending), kept blocking ({}/{})",
                m_code, pair.key, pair.cancelAttempts, m_cfg.cancel_max_retries);
            return 0;
        }
        pair.cancelInFlight = false;
        pair.cancelRetryPending = true;
        return 0;
    }

    pair.cancelInFlight = true;
    pair.cancelRetryPending = false;
    pair.cancelSentTime = now;
    ++pair.cancelAttempts;
    ++m_numCancel;
    for (auto* orders : {&m_bidOrders, &m_askOrders}) {
        for (auto& o : *orders) {
            if (o.pairKey == pairKey && o.active) {
                o.cancelPending = true;
                o.cancelSentTime = now;
                o.phase = OrderState::Phase::CancelPending;
            }
        }
    }
    return 1;
}

void OptionQuoteManager::markQuoteLegTerminal(uint32_t localid)
{
    auto mapping = m_orderPairs.find(localid);
    if (mapping == m_orderPairs.end())
        return;
    auto it = m_pairs.find(mapping->second);
    if (it == m_pairs.end())
        return;
    PairState& pair = it->second;
    if (localid == pair.bidId)
        pair.bidTerminal = true;
    else if (localid == pair.askId)
        pair.askTerminal = true;
    if (pair.bidTerminal && pair.askTerminal) {
        pair.cancelInFlight = false;
        pair.cancelRetryPending = false;
        pair.cancelSentTime = 0;
        if (pair.rejectPending)
            finalizePairReject(pair.key);
    }
}

void OptionQuoteManager::finalizePairReject(uint64_t pairKey)
{
    auto it = m_pairs.find(pairKey);
    if (it == m_pairs.end())
        return;
    PairState& pair = it->second;
    if (!pair.bidTerminal || !pair.askTerminal)
        return;   // first-leg reject freezes; never retry with a live sibling
    pair.rejectPending = false;
    if (pair.rejectCounted)
        return;
    pair.rejectCounted = true;

    if (m_quoteStats)
        m_quoteStats->onReject(m_code);
    ++m_numReject;
    m_lastRejectTime = m_getTime ? m_getTime() : 0;
    if (m_rejectRetryCount < m_rejectMaxRetries) {
        ++m_rejectRetryCount;
        m_retryPending = true;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM pair reject retry: {} pair={} attempt {}/{} pending after BOTH legs terminal",
            m_code, pairKey, m_rejectRetryCount, m_rejectMaxRetries);
    }
    pushQuoteStats();
    checkActiveRfqCompletion();
}

void OptionQuoteManager::scanCancelTimeouts(double now)
{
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
    // 2026-12-20 (P0-2): exponential retry spacing.  A fixed 2s watchdog fired
    // all three retries inside 6s while SimNow acks were 24-36s late, so every
    // retry landed on an already canceled/filled order.  The retry COUNT is
    // unchanged; only their spacing grows (1x / 2x / 4x of the base timeout).
    const double backoff = m_cfg.cancel_retry_backoff > 1.0
        ? m_cfg.cancel_retry_backoff : 1.0;
    auto retryWait = [&](uint32_t retriesSent) {
        // Budget spent: fall back to the base interval so the stuck/sweep
        // safety net is not delayed by the backoff on top of the last retry.
        if (retriesSent >= m_cfg.cancel_max_retries) return timeout;
        double w = timeout;
        for (uint32_t i = 0; i < retriesSent && i < 8; ++i) w *= backoff;
        return w;
    };
    bool any_pending = false;
    bool sweep_needed = false;

    // One pair watchdog owner. A retry is a NEW physical attempt and bypasses
    // the Adapter's same-in-flight-attempt de-duplication.
    for (auto& item : m_pairs) {
        PairState& pair = item.second;
        if (pair.bidTerminal && pair.askTerminal) continue;
        if (!pair.cancelInFlight && !pair.cancelRetryPending) continue;
        any_pending = true;
        if (pair.cancelSentTime == 0) {
            pair.cancelSentTime = now;
            continue;
        }
        if (now - pair.cancelSentTime < retryWait(pair.cancelAttempts > 0
                                                       ? pair.cancelAttempts - 1 : 0)) continue;

        if (pair.cancelAttempts < m_cfg.cancel_max_retries && canCancel()) {
            const int32_t sent = cancelQuotePair(pair.key, true);
            pair.cancelSentTime = now;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: {} pair={} cancel retry attempt {}/{} sent={}",
                m_code, pair.key, pair.cancelAttempts, m_cfg.cancel_max_retries, sent);
            if (sent == 0)
                pair.cancelRetryPending = true;
        } else if (!m_cancelStuck) {
            m_cancelStuck = true;
            if (m_cancelStuckSince <= 0) m_cancelStuckSince = now;
            sweep_needed = true;
        }
    }

    for (auto* orders : {&m_bidOrders, &m_askOrders}) {
        for (auto& o : *orders) {
            if (!o.active || !o.cancelPending || o.pairKey != 0) continue;
            any_pending = true;
            if (o.cancelSentTime == 0) {
                o.cancelSentTime = now;
                continue;
            }
            if (now - o.cancelSentTime < retryWait(o.cancelRetry)) continue;

            if (o.cancelRetry < m_cfg.cancel_max_retries && canCancel()) {
                ++o.cancelRetry;
                o.cancelSentTime = now;
                const bool sent = sendCancelRetry(o.localid);
                // P1-6 (2026-12-20): the watchdog retry is a NEW physical
                // request — the day mirror counted the first attempt in
                // sendCancelById but never these, so the exchange cancel cap
                // was under-counted by every retry.
                if (sent) ++m_numCancel;
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: {} cancel ack timeout (base {:.0f}ms, wait {:.0f}ms), "
                    "retry #{}/{} id={} sent={}",
                    m_code, m_cfg.cancel_ack_timeout_ms,
                    retryWait(o.cancelRetry - 1) * 1000.0, o.cancelRetry,
                    m_cfg.cancel_max_retries, o.localid, sent);
            } else if (!m_cancelStuck) {
                m_cancelStuck = true;
                if (m_cancelStuckSince <= 0) m_cancelStuckSince = now;
                sweep_needed = true;
            }
        }
    }

    if (sweep_needed) {
        sendCancelAll();
        m_cancelStuck = true;
        if (m_cancelStuckSince <= 0) m_cancelStuckSince = now;
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} cancel ack lost after {} retries, cancelAll sweep issued; instrument frozen",
            m_code, m_cfg.cancel_max_retries);
    }
    if (!any_pending && presumedDeadCount() == 0 && cancelPendingCount() == 0
        && !hasUnresolvedPair())
        clearCancelStuck();
}

uint32_t OptionQuoteManager::sendCancelAll() {
    if (!m_cancelAll) return 0;
    const CancelSweepResult result = m_cancelAll();
    if (result.requestCount == 0 && result.sentLocalIds.empty()) {
        // Nothing was physically sent. Keep every local order/pair active; never
        // manufacture presumed-dead state or cancel counts. P1.1: pairs whose cancel
        // is still in flight (AlreadyPending) or already frozen by CancelStuck must
        // stay latched/frozen rather than re-entering cancelRetryPending spin.
        for (auto& item : m_pairs) {
            PairState& pair = item.second;
            if (pair.bidTerminal && pair.askTerminal)
                continue;
            const uint32_t rep = !pair.bidTerminal ? pair.bidId : pair.askId;
            if (m_cancelStuck || isCancelPhysicallyInFlight(rep)) {
                pair.cancelInFlight = true;
                pair.cancelRetryPending = false;
            } else {
                pair.cancelInFlight = false;
                pair.cancelRetryPending = true;
            }
        }
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} contract-wide cancel sent nothing — orders remain blocking; "
            "no presumed-dead marking and no cancel-count fallback",
            m_code);
        return 0;
    }

    const double now = m_getTime ? m_getTime() : 0;
    std::unordered_set<uint64_t> sentPairs;
    uint32_t marked = 0;
    for (uint32_t id : result.sentLocalIds) {
        auto mapping = m_orderPairs.find(id);
        if (mapping != m_orderPairs.end()) {
            if (!sentPairs.insert(mapping->second).second)
                continue;
            auto pit = m_pairs.find(mapping->second);
            if (pit == m_pairs.end())
                continue;
            PairState& pair = pit->second;
            pair.cancelInFlight = true;
            pair.cancelRetryPending = false;
            pair.cancelSentTime = now;
            ++pair.cancelAttempts;
        }

        for (auto* orders : {&m_bidOrders, &m_askOrders}) {
            for (auto& o : *orders) {
                if (o.localid != id || !o.active)
                    continue;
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

    // Partial success: every unresolved pair absent from the sent set remains
    // explicitly retryable unless its cancel is still in flight / stuck-frozen.
    for (auto& item : m_pairs) {
        PairState& pair = item.second;
        if ((pair.bidTerminal && pair.askTerminal) || sentPairs.count(pair.key) != 0)
            continue;
        const uint32_t rep = !pair.bidTerminal ? pair.bidId : pair.askId;
        if (m_cancelStuck || isCancelPhysicallyInFlight(rep)) {
            pair.cancelInFlight = true;
            pair.cancelRetryPending = false;
        } else {
            pair.cancelInFlight = false;
            pair.cancelRetryPending = true;
        }
    }

    // requestCount is the physical request count. Pair legs may contribute two
    // sent IDs for one quoteAction; ordinary partial success is represented by
    // exactly the IDs returned by the gateway.
    m_numCancel += static_cast<int32_t>(result.requestCount);
    // P1-6: one physical cancel per request the sweep actually issued.
    if (m_quoteStats)
        for (uint32_t i = 0; i < result.requestCount; ++i)
            m_quoteStats->onPhysicalCancel(m_code);
    rebuildOrderMarketTracker();
    WTSLogger::log_by_cat("om_quote", LL_WARN,
        "OQM: {} cancelAll sweep issued, {} local legs presumed-dead, "
        "physical requests {} (day total {})",
        m_code, marked, result.requestCount, m_numCancel);
    return result.requestCount;
}

int32_t OptionQuoteManager::cancelSide(bool isBuy, bool ignore_daily_gate) {
    int32_t sent = 0;  // B22a: count cancels issued THIS call
    auto& orders = isBuy ? m_bidOrders : m_askOrders;
    if (ignore_daily_gate && !canCancel() && !m_stopCancelGateLogged) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "OQM: {} stop/reconcile cancel bypasses exhausted day gate "
            "(cancels={}); exchange may reject, but attempting is safer than "
            "silently leaving orders resting",
            m_code, m_numCancel);
        m_stopCancelGateLogged = true;
    }

    if (m_cfg.quote_style == Config::QS_PAIRED) {
        // One quoteAction cancels BOTH legs. Calls for the bid and ask sides in
        // the same pass collapse to the first in-flight attempt.
        std::unordered_set<uint64_t> pairKeys;
        for (const auto& o : orders)
            if (o.active && o.pairKey != 0)
                pairKeys.insert(o.pairKey);
        for (uint64_t key : pairKeys) {
            if (ignore_daily_gate || canCancel())
                sent += cancelQuotePair(key, false);
        }
    }

    for (auto& o : orders) {
        if (o.active && !o.cancelPending && !o.presumedDead && o.pairKey == 0) {
            if (ignore_daily_gate || canCancel()) {
                if (sendCancelById(o.localid)) {
                    o.cancelPending = true;
                    o.cancelSentTime = m_getTime ? m_getTime() : 0;
                    ++sent;
                }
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
            if (canCancel() && sendCancelById(o.localid)) {
                o.cancelPending = true;
                o.cancelSentTime = m_getTime ? m_getTime() : 0;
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
