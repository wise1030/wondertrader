#include "ComboOrders.h"
#include "data/OptionData.h"
#include "WTSLogger.h"

#include <cmath>
#include <algorithm>

namespace wt_option {

// ============================================================================
// SpreadComboOrder
// ============================================================================

SpreadComboOrder::SpreadComboOrder(const std::string& name, uint32_t totalSize,
                                     double tickSize, ComboExecContext* ctx)
    : ComboOrder(name)
    , m_execCtx(ctx)
    , m_tickSize(tickSize)
    , m_totalSize(totalSize)
{
}

void SpreadComboOrder::setupLegs(OptionData* leg1, bool leg1IsBuy,
                                   OptionData* leg2, bool leg2IsBuy,
                                   double leg1Price, double leg2Price)
{
    if (!leg1 || !leg2) return;
    m_leg1Code = leg1->getCode();
    m_leg2Code = leg2->getCode();
    m_leg1IsBuy = leg1IsBuy;
    m_leg2IsBuy = leg2IsBuy;
    m_leg1Price = leg1Price;
    m_leg2Price = leg2Price;
}

ComboOrder::SendResult SpreadComboOrder::sendOrders()
{
    if (!m_execCtx || !m_execCtx->sendOrder) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "SpreadComboOrder {}: no executor", m_name);
        return SendResult::Failed;
    }

    // Send leg1 only first (sequential execution)
    m_leg1LocalId = m_execCtx->sendOrder(m_leg1Code, m_leg1IsBuy, m_leg1Price, m_totalSize);
    if (m_leg1LocalId == 0) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "SpreadComboOrder {}: leg1 send failed {}", m_name, m_leg1Code);
        return SendResult::Failed;
    }

    m_leg1Sent = true;
    m_active = true;
    trackLegOrder(m_leg1LocalId, m_leg1Code, m_leg1IsBuy, m_leg1Price, m_totalSize);
    m_sendTime = m_execCtx->getTime ? m_execCtx->getTime() : 0;

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "SpreadComboOrder {} leg1 sent: {} {} {}@{}",
        m_name, m_leg1Code, m_leg1IsBuy ? "BUY" : "SELL", m_totalSize, m_leg1Price);

    return SendResult::Success;
}

void SpreadComboOrder::sendLeg2()
{
    if (m_leg2Sent || !m_execCtx || !m_execCtx->sendOrder) return;
    hedge(m_totalSize);
}

void SpreadComboOrder::hedge(uint32_t qty)
{
    if (qty == 0 || !m_execCtx || !m_execCtx->sendOrder) return;

    // Price improvement: +1 tick on hedge leg for better fill probability
    double improvedPrice = m_leg2Price;
    if (m_tickSize > 0) {
        // If buying leg2, raise price by 1 tick (more aggressive)
        // If selling leg2, lower price by 1 tick
        improvedPrice += (m_leg2IsBuy ? 1 : -1) * m_tickSize;
    }

    uint32_t id = m_execCtx->sendOrder(m_leg2Code, m_leg2IsBuy, improvedPrice, qty);
    if (id > 0) {
        m_leg2Sent = true;
        m_leg2LocalId = id;
        trackLegOrder(id, m_leg2Code, m_leg2IsBuy, improvedPrice, qty);
        m_leg2Ids.push_back(id);
        m_leg2Open.insert(id);
        m_leg2Committed += qty;  // B27: track cumulative hedge commitment
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SpreadComboOrder {} leg2 sent: {} {} {}@{} (improved from {}, committed={}/{})",
            m_name, m_leg2Code, m_leg2IsBuy ? "BUY" : "SELL",
            qty, improvedPrice, m_leg2Price, m_leg2Committed, m_totalSize);
    } else {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "SpreadComboOrder {} leg2 send FAILED: {}", m_name, m_leg2Code);
        markFailed("leg2 send failed");
    }
}

void SpreadComboOrder::applyNetFill(int leg, bool isBuy, uint32_t qty)
{
    const int64_t delta = isBuy ? static_cast<int64_t>(qty) : -static_cast<int64_t>(qty);
    if (leg == 1) m_leg1NetPos += delta;
    else          m_leg2NetPos += delta;
}

double SpreadComboOrder::unwindPrice(int leg) const
{
    const std::string& code = (leg == 1) ? m_leg1Code : m_leg2Code;
    const bool legIsBuy = (leg == 1) ? m_leg1IsBuy : m_leg2IsBuy;
    const bool closeBuy = !legIsBuy;
    const double fallback = (leg == 1) ? m_leg1Price : m_leg2Price;
    if (m_execCtx && m_execCtx->getUnwindPrice) {
        const double live = m_execCtx->getUnwindPrice(code, closeBuy, fallback);
        if (live > 0) return live;
    }
    // Fallback: 1 tick in the closing direction off the reference price.
    return (m_tickSize > 0) ? fallback + (closeBuy ? 1.0 : -1.0) * m_tickSize : fallback;
}

bool SpreadComboOrder::onLegFill(uint32_t localid, uint32_t fillQty)
{
    // S0-4 (hardened 2026-12-13): a flatten fill reduces THAT leg's own net
    // position and releases its in-flight flatten qty (never netted against
    // the sibling leg's cumulative fills).
    auto uwIt = m_unwindRecs.find(localid);
    if (uwIt != m_unwindRecs.end()) {
        UnwindRec& rec = uwIt->second;
        rec.filled += fillQty;
        uint32_t& inflight = (rec.leg == 1) ? m_leg1UnwindInFlight : m_leg2UnwindInFlight;
        inflight -= std::min(inflight, fillQty);
        applyNetFill(rec.leg, rec.isBuy, fillQty);
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SpreadComboOrder {} residual unwind fill id={} qty={} leg{} net={}",
            m_name, localid, fillQty, rec.leg,
            rec.leg == 1 ? m_leg1NetPos : m_leg2NetPos);
        return true;
    }

    bool matched = false;
    if (m_leg1Sent && localid == m_leg1LocalId) {
        matched = true;
        m_leg1Filled += fillQty;  // B27: accumulate partial fills
        applyNetFill(1, m_leg1IsBuy, fillQty);
        if (!m_failed) {
            uint32_t need = (m_leg1Filled > m_leg2Committed)
                ? (m_leg1Filled - m_leg2Committed) : 0;
            if (need > 0) {
                WTSLogger::log_by_cat("om_quote", LL_INFO,
                    "SpreadComboOrder {}: leg1 fill {}/{}, sending hedge {}",
                    m_name, m_leg1Filled, m_totalSize, need);
                hedge(need);
            }
        }
    } else if (std::find(m_leg2Ids.begin(), m_leg2Ids.end(), localid) != m_leg2Ids.end()) {
        matched = true;
        m_leg2Filled += fillQty;
        applyNetFill(2, m_leg2IsBuy, fillQty);
    }

    // S0-4: a fill that lands AFTER the failure (hedge finally trades, or the
    // cancel ack was slower than the market) changes the net exposure — re-run
    // the flatten.  Idempotent: only the not-yet-unwound part is sent.
    if (matched && m_failed) unwindResidual();

    if (matched && !m_failed && checkDone(false)) {
        m_done = true;
        m_active = false;
    }
    return matched;
}

bool SpreadComboOrder::onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty)
{
    // S0-4 (hardened 2026-12-13): release the unfilled portion of a terminal
    // (canceled / rejected / timed-out) flatten so the residual can be
    // re-issued at a fresh price (bounded by kMaxUnwindReprices).
    auto uwIt = m_unwindRecs.find(localid);
    if (uwIt != m_unwindRecs.end()) {
        const UnwindRec rec = uwIt->second;
        if (!canceled && rec.filled < rec.qty) return true;   // partial update, still open
        const uint32_t remaining = (rec.qty > rec.filled) ? (rec.qty - rec.filled) : 0;
        const uint32_t released = (leftQty > 0) ? std::min(remaining, leftQty) : remaining;
        uint32_t& inflight = (rec.leg == 1) ? m_leg1UnwindInFlight : m_leg2UnwindInFlight;
        inflight -= std::min(inflight, released);
        m_unwindRecs.erase(uwIt);
        m_unwindOpen.erase(localid);
        if (m_failed && released > 0)
            unwindResidual();
        return true;
    }
    if (!canceled) return false;

    bool is_leg1 = (m_leg1Sent && localid == m_leg1LocalId);
    bool is_leg2 = (std::find(m_leg2Ids.begin(), m_leg2Ids.end(), localid) != m_leg2Ids.end());
    if (!is_leg1 && !is_leg2) return false;

    if (is_leg1) m_leg1Terminal = true;
    if (is_leg2) {
        m_leg2Open.erase(localid);
        m_leg2Terminal = m_leg2Open.empty();
    }

    if (!m_failed) {
        if (is_leg2 && (m_leg2Filled < m_leg1Filled || m_leg1Filled < m_totalSize)) {
            // A partial leg2 is acceptable only when leg1 is also terminal and
            // both sides matched exactly (flat residual). Otherwise leg1 can
            // still fill or is already over-filled vs the hedge.
            if (!(m_leg1Terminal && m_leg1Filled == m_leg2Filled)) {
                markFailed("leg2 terminal before hedge complete");
            }
        } else if (is_leg1 && !m_leg2Sent && m_leg1Filled > 0) {
            markFailed("leg1 terminal without hedge");
        } else if (is_leg1 && !m_leg2Sent && m_leg1Filled == 0) {
            // P2: leg1 died with zero fills — say WHY.  An untraded marketable
            // leg at own-timeout means the price never traded / was randomly
            // cancelled (replay error_rate); an external cancel means a risk
            // or session stop killed it.
            std::string why = cancelReason
                ? std::string(cancelReason)
                : std::string("external cancel (risk/session stop, entrust reject, or replay random-cancel)");
            markFailed(("leg1 terminal before hedge [" + why + "]").c_str());
        }
    }

    if (!m_failed && checkDone(false)) {
        m_done = true;
        m_active = false;
    }
    return true;
}

void SpreadComboOrder::markFailed(const char* reason)
{
    if (m_failed) return;
    m_failed = true;
    WTSLogger::log_by_cat("om_quote", LL_ERROR,
        "SpreadComboOrder {} FAILED: {} (leg1 {}/{} leg2 {}/{} committed={})",
        m_name, reason, m_leg1Filled, m_totalSize,
        m_leg2Filled, m_totalSize, m_leg2Committed);
    cancelAll();
    m_done = true;
    m_active = false;
}

void SpreadComboOrder::onFill(const OptionOrder& order, const FillEvent& fill)
{
    onLegFill(order.getOrderId(), fill.fillQty);
}

bool SpreadComboOrder::checkDone(bool timeout)
{
    if (timeout) {
        cancelAll();
        m_done = true;
        m_active = false;
        return true;
    }

    if (m_failed) return true;

    // Both legs must be fully filled.
    if (m_leg1Filled >= m_totalSize && m_leg2Filled >= m_totalSize)
        return true;

    // Matched partial: both legs are terminal and exactly flat vs each other.
    if (m_leg1Terminal && m_leg2Terminal && m_leg1Filled == m_leg2Filled)
        return true;

    return false;
}

bool SpreadComboOrder::checkTimeout()
{
    if (!m_active || m_done) return false;
    if (m_sendTime == 0 || !m_execCtx->getTime) return false;

    double now = m_execCtx->getTime();
    if ((now - m_sendTime) > m_timeoutSec) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "SpreadComboOrder {} timeout after {:.0f}ms, cancelling",
            m_name, (now - m_sendTime) * 1000);
        return true;
    }
    return false;
}

void SpreadComboOrder::cancelAll()
{
    if (m_execCtx && m_execCtx->cancelOrder) {
        if (m_leg1LocalId > 0 && !m_leg1Terminal && m_leg1Filled < m_totalSize)
            m_execCtx->cancelOrder(m_leg1LocalId);
        for (uint32_t id : m_leg2Ids) {
            if (m_leg2Open.count(id))
                m_execCtx->cancelOrder(id);
        }
    }
    // S0-4: every caller is an abandon path (markFailed / timeout /
    // checkDone(timeout)).  Cancelling pulls only the UNFILLED remainder, so
    // the filled-and-unhedged part must be flattened here.
    unwindResidual();
    m_active = false;
}

void SpreadComboOrder::unwindResidual()
{
    if (!m_unwindEnabled) {
        if ((m_leg1NetPos != 0 || m_leg2NetPos != 0) && !m_unwindExhaustedLogged) {
            m_unwindExhaustedLogged = true;
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "SpreadComboOrder {} FAILED with unwind disabled — naked residual leg1={} leg2={}, manual flatten required",
                m_name, m_leg1NetPos, m_leg2NetPos);
        }
        return;
    }
    if (!m_execCtx || !m_execCtx->sendOrder) return;

    auto flattenLeg = [&](int leg, const std::string& code, int64_t netPos, uint32_t& inflight) {
        if (netPos == 0) return;
        const uint64_t absPos = static_cast<uint64_t>(netPos > 0 ? netPos : -netPos);
        if (absPos <= inflight) return;
        if (m_unwindReprices >= kMaxUnwindReprices) {
            if (!m_unwindExhaustedLogged) {
                m_unwindExhaustedLogged = true;
                WTSLogger::log_by_cat("om_quote", LL_ERROR,
                    "SpreadComboOrder {} unwind reprice budget ({}) exhausted on {} (net={}) — manual flatten required",
                    m_name, kMaxUnwindReprices, code, netPos);
            }
            return;
        }
        const uint32_t qty = static_cast<uint32_t>(absPos - inflight);
        const bool closeBuy = (netPos < 0);
        const double px = unwindPrice(leg);
        const uint32_t id = m_execCtx->sendOrder(code, closeBuy, px, qty);
        if (id != 0) {
            const double nowSec = m_execCtx->getTime ? m_execCtx->getTime() : 0.0;
            trackLegOrder(id, code, closeBuy, px, qty);
            m_unwindIds.push_back(id);
            m_unwindOpen.insert(id);
            m_unwindRecs[id] = UnwindRec{leg, closeBuy, qty, 0, nowSec};
            inflight += qty;
            ++m_unwindReprices;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "SpreadComboOrder {} residual unwind: {} {} {}@{} id={} (leg{} net={})",
                m_name, code, closeBuy ? "BUY" : "SELL", qty, px, id, leg, netPos);
        } else {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "SpreadComboOrder {} residual unwind FAILED {}; manual flatten required",
                m_name, code);
        }
    };
    flattenLeg(1, m_leg1Code, m_leg1NetPos, m_leg1UnwindInFlight);
    flattenLeg(2, m_leg2Code, m_leg2NetPos, m_leg2UnwindInFlight);
}

bool SpreadComboOrder::checkUnwindTimeout()
{
    if (!m_failed || m_unwindRecs.empty() || !m_execCtx || !m_execCtx->getTime
        || !m_execCtx->cancelOrder || m_unwindReprices >= kMaxUnwindReprices)
        return false;
    const double now = m_execCtx->getTime();
    bool any = false;
    for (const auto& [id, rec] : m_unwindRecs) {
        if (now - rec.sentSec > m_unwindTimeoutSec) {
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "SpreadComboOrder {} unwind id={} unfilled after {:.1f}s — re-pricing",
                m_name, id, now - rec.sentSec);
            m_execCtx->cancelOrder(id);
            any = true;
        }
    }
    return any;
}

// ============================================================================
// SynComboOrder - 3-leg synthetic future
// ============================================================================

SynComboOrder::SynComboOrder(const std::string& name, uint32_t totalSize,
                               double tickSize, int32_t optFutRatio,
                               ComboExecContext* ctx)
    : ComboOrder(name)
    , m_execCtx(ctx)
    , m_tickSize(tickSize)
    , m_optFutRatio(optFutRatio > 0 ? optFutRatio : 1)
    , m_legExecs(3)  // call, put, future
{
}

void SynComboOrder::recordLegId(LegExec& leg, uint32_t localid)
{
    if (localid == 0) return;
    if (leg.localId == 0) leg.localId = localid;
    leg.localIds.push_back(localid);
    leg.openIds.insert(localid);
    leg.sent = true;
}

bool SynComboOrder::isLegId(const LegExec& leg, uint32_t localid) const
{
    return std::find(leg.localIds.begin(), leg.localIds.end(), localid) != leg.localIds.end();
}

bool SynComboOrder::allOrdersTerminal() const
{
    for (const auto& leg : m_legExecs) {
        if (!leg.openIds.empty()) return false;
    }
    return m_unwindOpen.empty();
}

bool SynComboOrder::hasOpenOrders() const
{
    return !allOrdersTerminal();
}

void SynComboOrder::unwindResidual()
{
    if (m_unwound) return;
    m_unwound = true;
    if (!m_execCtx || !m_execCtx->sendOrder) return;

    // Flatten any filled leg exposure by sending the opposite side.  These
    // unwind ids are tracked until terminal so late fills cannot be lost.
    for (size_t i = 0; i < m_legExecs.size(); ++i) {
        const auto& leg = m_legExecs[i];
        if (leg.filledQty == 0) continue;
        uint32_t id = m_execCtx->sendOrder(leg.code, !leg.isBuy, leg.price, leg.filledQty);
        if (id != 0) {
            trackLegOrder(id, leg.code, !leg.isBuy, leg.price, leg.filledQty);
            m_unwindIds.push_back(id);
            m_unwindOpen.insert(id);
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "SynComboOrder {} residual unwind leg{}: {} {} {}@{} id={}",
                m_name, i, leg.code, !leg.isBuy ? "BUY" : "SELL",
                leg.filledQty, leg.price, id);
        } else {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "SynComboOrder {} residual unwind FAILED leg{} {}; manual flatten required",
                m_name, i, leg.code);
        }
    }
}

void SynComboOrder::setupLegs(OptionData* call, OptionData* put,
                                const std::string& futureCode,
                                bool buyCall, bool buyPut, bool buyFuture,
                                double callPrice, double putPrice, double futurePrice)
{
    if (!call || !put) return;

    // Leg 0: call
    m_legExecs[0].code = call->getCode();
    m_legExecs[0].isBuy = buyCall;
    m_legExecs[0].price = callPrice;
    m_legExecs[0].desiredQty = m_totalSize;

    // Leg 1: put
    m_legExecs[1].code = put->getCode();
    m_legExecs[1].isBuy = buyPut;
    m_legExecs[1].price = putPrice;
    m_legExecs[1].desiredQty = m_totalSize;

    // Leg 2: future (hedge) - size adjusted by option/future ratio
    m_legExecs[2].code = futureCode;
    m_legExecs[2].isBuy = buyFuture;
    m_legExecs[2].price = futurePrice;
    m_legExecs[2].desiredQty = m_totalSize / m_optFutRatio;
}

ComboOrder::SendResult SynComboOrder::sendOrders()
{
    if (!m_execCtx || !m_execCtx->sendOrder) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "SynComboOrder {}: no executor", m_name);
        return SendResult::Failed;
    }

    // Send leg1 (first option) only - sequential execution
    m_nextLegToSend = 0;
    sendNextLeg();

    if (m_legExecs[0].sent) {
        m_active = true;
        m_sendTime = m_execCtx->getTime ? m_execCtx->getTime() : 0;
        return SendResult::Success;
    }
    return SendResult::Failed;
}

void SynComboOrder::sendNextLeg()
{
    if (m_nextLegToSend >= (int)m_legExecs.size()) return;

    auto& leg = m_legExecs[m_nextLegToSend];
    if (leg.sent) return;

    // Price improvement: +1 tick on hedge legs
    double price = leg.price;
    if (m_tickSize > 0 && m_nextLegToSend > 0) {
        price += (leg.isBuy ? 1 : -1) * m_tickSize;
    }

    const uint32_t id = m_execCtx->sendOrder(leg.code, leg.isBuy, price, leg.desiredQty);
    if (id > 0) {
        trackLegOrder(id, leg.code, leg.isBuy, price, leg.desiredQty);
        recordLegId(leg, id);
        leg.committedQty = leg.desiredQty;  // B27: track actual commitment
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SynComboOrder {} leg{} sent: {} {} {}@{} id={}",
            m_name, m_nextLegToSend, leg.code,
            leg.isBuy ? "BUY" : "SELL", leg.desiredQty, price, id);
    } else {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "SynComboOrder {} leg{} send FAILED: {}",
            m_name, m_nextLegToSend, leg.code);
        // Cancel all previous legs
        cancelAll();
        m_done = true;
    }
}

bool SynComboOrder::onLegFill(uint32_t localid, uint32_t fillQty)
{
    if (std::find(m_unwindIds.begin(), m_unwindIds.end(), localid) != m_unwindIds.end()) {
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SynComboOrder {} residual unwind fill id={} qty={}", m_name, localid, fillQty);
        return true;
    }

    bool matched = false;
    for (int i = 0; i < (int)m_legExecs.size(); i++) {
        auto& leg = m_legExecs[i];
        if (!leg.sent || !isLegId(leg, localid))
            continue;
        matched = true;

        // B27 fix: accumulate fills; a leg completes only when fully filled
        leg.filledQty += fillQty;
        leg.filled = (leg.filledQty >= leg.desiredQty);

        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SynComboOrder {} leg{} filled: {} qty={}/{}",
            m_name, i, leg.code, leg.filledQty, leg.desiredQty);

        // Size the next leg from cumulative fills
        if (!m_failed && i + 1 < (int)m_legExecs.size()) {
            auto& nxt = m_legExecs[i + 1];
            // Future hedge: round UP so the delta hedge is never short (B27)
            uint32_t need = (i == 1)
                ? (leg.filledQty + m_optFutRatio - 1) / m_optFutRatio
                : leg.filledQty;
            if (need > nxt.committedQty) {
                nxt.desiredQty = std::max(nxt.desiredQty, need);
                if (!nxt.sent) {
                    m_nextLegToSend = i + 1;
                    sendNextLeg();
                } else if (!m_done && m_execCtx && m_execCtx->sendOrder) {
                    // B27: top-up an already-sent hedge with the shortfall
                    uint32_t extra = need - nxt.committedQty;
                    double price = nxt.price + (nxt.isBuy ? 1 : -1) * m_tickSize;
                    uint32_t id = m_execCtx->sendOrder(nxt.code, nxt.isBuy, price, extra);
                    if (id > 0) {
                        trackLegOrder(id, nxt.code, nxt.isBuy, price, extra);
                        recordLegId(nxt, id);
                        nxt.committedQty += extra;
                        WTSLogger::log_by_cat("om_quote", LL_INFO,
                            "SynComboOrder {} leg{} top-up id={} extra={} (committed={})",
                            m_name, i + 1, nxt.code, id, extra, nxt.committedQty);
                    } else {
                        markFailed("top-up send failed");
                    }
                }
            }
        }
        break;
    }

    if (matched && !m_failed && checkDone(false)) {
        m_done = true;
        m_active = false;
    }
    return matched;
}

void SynComboOrder::onFill(const OptionOrder& order, const FillEvent& fill)
{
    onLegFill(order.getOrderId(), fill.fillQty);
}

bool SynComboOrder::checkDone(bool timeout)
{
    if (timeout) {
        cancelAll();
        m_done = true;
        m_active = false;
        return true;
    }

    if (m_failed) return true;

    // All legs must be fully filled and every order id must be terminal.
    for (const auto& leg : m_legExecs) {
        if (leg.filledQty < leg.desiredQty || !leg.openIds.empty())
            return false;
    }
    return m_unwindOpen.empty();
}

bool SynComboOrder::onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty)
{
    (void)leftQty;
    if (!canceled) return false;

    if (m_unwindOpen.erase(localid) != 0) {
        if (allOrdersTerminal() && (m_failed || m_done)) {
            m_done = true;
            m_active = false;
        }
        return true;
    }

    for (size_t i = 0; i < m_legExecs.size(); ++i) {
        auto& leg = m_legExecs[i];
        if (!leg.sent || !isLegId(leg, localid)) continue;
        leg.openIds.erase(localid);

        if (leg.filledQty < leg.desiredQty) {
            markFailed("leg canceled before full fill");
            return true;
        }
        if (checkDone(false)) {
            m_done = true;
            m_active = false;
        }
        return true;
    }
    return false;
}

void SynComboOrder::markFailed(const char* reason)
{
    if (m_failed) return;
    m_failed = true;
    WTSLogger::log_by_cat("om_quote", LL_ERROR,
        "SynComboOrder {} FAILED: {}", m_name, reason);
    cancelAll();
    unwindResidual();
    // Keep the object alive in the strategy until all leg/unwind ids reach a
    // terminal state; m_done tells the strategy no new work is required.
    m_done = checkDone(false);
    m_active = false;
}

bool SynComboOrder::checkTimeout()
{
    if (!m_active || m_done) return false;
    if (m_sendTime == 0 || !m_execCtx->getTime) return false;

    double now = m_execCtx->getTime();
    if ((now - m_sendTime) > m_timeoutSec) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "SynComboOrder {} timeout after {:.0f}ms, cancelling",
            m_name, (now - m_sendTime) * 1000);
        return true;
    }
    return false;
}

void SynComboOrder::cancelAll()
{
    if (m_execCtx && m_execCtx->cancelOrder) {
        for (auto& leg : m_legExecs) {
            for (uint32_t id : leg.openIds)
                m_execCtx->cancelOrder(id);
        }
        for (uint32_t id : m_unwindOpen)
            m_execCtx->cancelOrder(id);
    }
    m_active = false;
}

// ============================================================================
// SimulComboOrder
// ============================================================================

SimulComboOrder::SimulComboOrder(const std::string& name, std::vector<LegInput> legs,
                                 ComboExecContext* ctx)
    : ComboOrder(name), m_execCtx(ctx)
{
    m_execLegs.reserve(legs.size());
    for (auto& l : legs) m_execLegs.push_back({l.code, l.isBuy, l.price, l.qty, l.tickSize, 0, 0, false});
}

ComboOrder::SendResult SimulComboOrder::sendOrders()
{
    if (!m_execCtx || !m_execCtx->sendOrder || m_execLegs.empty())
        return SendResult::Failed;

    // S0-4 (2026-12-12): stop at the FIRST failure.  The old loop kept
    // sending the remaining legs and left the already-sent ones live with no
    // owner, while the caller only ever compared against Success.  A partial
    // butterfly is an outright directional position: stop, pull what did go
    // out, flatten anything that already traded, and report PartialSend so
    // the caller keeps routing those ids until they are terminal.
    size_t sentCount = 0;
    bool anyFailed = false;
    std::string failedCode;
    for (auto& leg : m_execLegs) {
        const uint32_t id = m_execCtx->sendOrder(leg.code, leg.isBuy, leg.price, leg.qty);
        if (id != 0) {
            trackLegOrder(id, leg.code, leg.isBuy, leg.price, leg.qty);
            leg.localId = id;
            ++sentCount;
        } else {
            anyFailed = true;
            failedCode = leg.code;
            break;
        }
    }
    m_sendTime = m_execCtx->getTime ? m_execCtx->getTime() : 0;

    if (anyFailed) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "SimulComboOrder {} leg send FAILED: {} — stopped after {} sent leg(s); cancelling them",
            m_name, failedCode, sentCount);
        m_failed = true;
        cancelAll();     // pulls the sent legs; unwinds anything already filled
        m_active = false;
        m_done = true;
        return sentCount > 0 ? SendResult::PartialSend : SendResult::Failed;
    }

    m_active = true;
    m_done = false;
    return SendResult::Success;
}

void SimulComboOrder::onFill(const OptionOrder& order, const FillEvent& fill)
{
    onLegFill(order.getOrderId(), fill.fillQty);
}

bool SimulComboOrder::checkDone(bool timeout)
{
    if (timeout) { cancelAll(); m_done = true; m_active = false; return true; }
    if (m_failed) return true;
    for (const auto& leg : m_execLegs) {
        if (!leg.terminal || leg.filled < leg.qty) return false;
    }
    m_done = true;
    m_active = false;
    return true;
}

bool SimulComboOrder::onLegFill(uint32_t localid, uint32_t fillQty)
{
    auto uwIt = m_unwindRecs.find(localid);
    if (uwIt != m_unwindRecs.end()) {
        UnwindRec& rec = uwIt->second;
        rec.filled += fillQty;
        auto& leg = m_execLegs[rec.legIdx];
        leg.unwindInFlight -= std::min(leg.unwindInFlight, fillQty);
        leg.netPos += rec.isBuy ? static_cast<int64_t>(fillQty) : -static_cast<int64_t>(fillQty);
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "SimulComboOrder {} residual unwind fill id={} qty={} {} net={}",
            m_name, localid, fillQty, leg.code, leg.netPos);
        return true;
    }
    for (auto& leg : m_execLegs) {
        if (leg.localId == localid) {
            leg.filled += fillQty;
            leg.netPos += leg.isBuy ? static_cast<int64_t>(fillQty) : -static_cast<int64_t>(fillQty);
            // S0-4: a leg can trade between the cancel request and its ack —
            // after a failure every such fill must be flattened.
            if (m_failed) unwindResidual();
            else checkDone(false);
            return true;
        }
    }
    return false;
}

bool SimulComboOrder::onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty)
{
    auto uwIt = m_unwindRecs.find(localid);
    if (uwIt != m_unwindRecs.end()) {
        const UnwindRec rec = uwIt->second;
        if (!canceled && rec.filled < rec.qty) return true;   // partial update, still open
        auto& leg = m_execLegs[rec.legIdx];
        const uint32_t remaining = (rec.qty > rec.filled) ? (rec.qty - rec.filled) : 0;
        const uint32_t released = (leftQty > 0) ? std::min(remaining, leftQty) : remaining;
        leg.unwindInFlight -= std::min(leg.unwindInFlight, released);
        m_unwindRecs.erase(uwIt);
        m_unwindOpen.erase(localid);
        if (m_failed && released > 0)
            unwindResidual();
        return true;
    }
    for (auto& leg : m_execLegs) {
        if (leg.localId == localid) {
            leg.terminal = true;
            if (canceled && leg.filled < leg.qty) {
                m_failed = true;
                cancelAll();
                m_done = true;
                m_active = false;
            } else {
                checkDone(false);
            }
            return true;
        }
    }
    return false;
}

bool SimulComboOrder::checkTimeout()
{
    if (!m_active || m_done) return false;
    if (m_sendTime == 0 || !m_execCtx || !m_execCtx->getTime) return false;
    if ((m_execCtx->getTime() - m_sendTime) > m_timeoutSec) {
        cancelAll();
        m_done = true;
        m_active = false;
        return true;
    }
    return false;
}

void SimulComboOrder::cancelAll()
{
    if (m_execCtx && m_execCtx->cancelOrder) {
        for (auto& leg : m_execLegs) {
            if (leg.localId != 0 && !leg.terminal && leg.filled < leg.qty)
                m_execCtx->cancelOrder(leg.localId);
        }
    }
    // S0-4: unwind orders are deliberately NOT cancelled — cancelling a
    // flatten re-exposes the residual.  They stay tracked until terminal.
    unwindResidual();
    m_active = false;
}

double SimulComboOrder::unwindPrice(const LegExec& leg) const
{
    const bool closeBuy = !leg.isBuy;
    if (m_execCtx && m_execCtx->getUnwindPrice) {
        const double live = m_execCtx->getUnwindPrice(leg.code, closeBuy, leg.price);
        if (live > 0) return live;
    }
    // 2026-12-13: same 1-tick closing aggression as Spread (12-12 used raw
    // leg.price with zero improvement, which rarely filled after a move).
    const double ts = (leg.tickSize > 0) ? leg.tickSize : 0.0;
    return leg.price + (closeBuy ? 1.0 : -1.0) * ts;
}

void SimulComboOrder::unwindResidual()
{
    if (!m_unwindEnabled) {
        if (!m_unwindExhaustedLogged) {
            for (const auto& leg : m_execLegs) {
                if (leg.netPos == 0) continue;
                m_unwindExhaustedLogged = true;
                WTSLogger::log_by_cat("om_quote", LL_ERROR,
                    "SimulComboOrder {} FAILED with unwind disabled — naked residual {} net={}, manual flatten required",
                    m_name, leg.code, leg.netPos);
            }
        }
        return;
    }
    if (!m_execCtx || !m_execCtx->sendOrder) return;
    for (size_t i = 0; i < m_execLegs.size(); ++i) {
        auto& leg = m_execLegs[i];
        if (leg.netPos == 0) continue;
        const uint64_t absPos = static_cast<uint64_t>(leg.netPos > 0 ? leg.netPos : -leg.netPos);
        if (absPos <= leg.unwindInFlight) continue;
        if (m_unwindReprices >= kMaxUnwindReprices) {
            if (!m_unwindExhaustedLogged) {
                m_unwindExhaustedLogged = true;
                WTSLogger::log_by_cat("om_quote", LL_ERROR,
                    "SimulComboOrder {} unwind reprice budget ({}) exhausted on {} (net={}) — manual flatten required",
                    m_name, kMaxUnwindReprices, leg.code, leg.netPos);
            }
            continue;
        }
        const uint32_t qty = static_cast<uint32_t>(absPos - leg.unwindInFlight);
        const bool closeBuy = (leg.netPos < 0);
        const double px = unwindPrice(leg);
        const uint32_t id = m_execCtx->sendOrder(leg.code, closeBuy, px, qty);
        if (id != 0) {
            const double nowSec = m_execCtx->getTime ? m_execCtx->getTime() : 0.0;
            trackLegOrder(id, leg.code, closeBuy, px, qty);
            m_unwindIds.push_back(id);
            m_unwindOpen.insert(id);
            m_unwindRecs[id] = UnwindRec{i, closeBuy, qty, 0, nowSec};
            leg.unwindInFlight += qty;
            ++m_unwindReprices;
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "SimulComboOrder {} residual unwind: {} {} {}@{} id={} (net={})",
                m_name, leg.code, closeBuy ? "BUY" : "SELL", qty, px, id, leg.netPos);
        } else {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "SimulComboOrder {} residual unwind FAILED {}; manual flatten required",
                m_name, leg.code);
        }
    }
}

bool SimulComboOrder::checkUnwindTimeout()
{
    if (!m_failed || m_unwindRecs.empty() || !m_execCtx || !m_execCtx->getTime
        || !m_execCtx->cancelOrder || m_unwindReprices >= kMaxUnwindReprices)
        return false;
    const double now = m_execCtx->getTime();
    bool any = false;
    for (const auto& [id, rec] : m_unwindRecs) {
        if (now - rec.sentSec > m_unwindTimeoutSec) {
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "SimulComboOrder {} unwind id={} unfilled after {:.1f}s — re-pricing",
                m_name, id, now - rec.sentSec);
            m_execCtx->cancelOrder(id);
            any = true;
        }
    }
    return any;
}

bool SimulComboOrder::hasOpenOrders() const
{
    for (const auto& leg : m_execLegs) {
        if (!leg.terminal && leg.filled < leg.qty) return true;
    }
    return !m_unwindOpen.empty();   // S0-4: retain until the flatten is terminal
}

} // namespace wt_option
