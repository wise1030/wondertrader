/*!
 * \file OrderGateway.h
 * \brief Narrow production order gateway seam used by OQM/OTG.
 *
 * The gateway intentionally exposes only id-producing submission and cancel
 * operations.  Strategy-side policy (price limits, anomaly registration,
 * pre-trade checks) is composed by the owner of these callbacks before an
 * OrderGateway instance is supplied to OptionTradingGrid.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace wt_option {

/// Result of one contract-wide cancel sweep. sentLocalIds contains only legs
/// for which a physical cancel request was issued in this attempt; a quote
/// pair contributes both legs only when its one quoteAction was sent.
struct CancelSweepResult {
    std::vector<uint32_t> sentLocalIds;
    uint32_t requestCount = 0;
    /// P1-6 (2026-12-20): ids whose pair attribution was unknown, so they
    /// were counted one-by-one.  requestCount is then an UPPER BOUND for a
    /// native quote pair whose registry record was missing.
    uint32_t unpairedFallback = 0;
};

class OrderGateway {
public:
    using SubmitQuoteFn = std::function<std::pair<uint32_t, uint32_t>(
        const std::string& code, double bidP, uint32_t bidQ,
        double askP, uint32_t askQ)>;
    using SubmitOrderFn = std::function<std::vector<uint32_t>(
        const std::string& code, bool isBuy, double price, uint32_t qty)>;
    using CancelOrderFn = std::function<bool(uint32_t localid)>;
    /// Explicit NEW cancel attempt for the pair watchdog. The normal cancel
    /// endpoint de-duplicates an already in-flight attempt.
    using CancelRetryFn = std::function<bool(uint32_t localid)>;
    /// 2026-12-01 (live-pressure-test ④): returns the exact sent legs and the
    /// number of physical requests issued, so the OQM day mirror counts what
    /// was sent and never marks unsent legs presumed-dead on partial success.
    using CancelAllFn = std::function<CancelSweepResult(const std::string& code)>;
    /// T3.5 (remediation): invoked ONCE per internal submission with the FULL
    /// id vector produced — submitQuote split legs and submitLeg collapse
    /// multiple ids to ids[0], but a split leg (qty above the per-order unit /
    /// action-rule clip, TraderAdapter::buy loops openLong/openShort) leaves
    /// real orders at the venue. The full vector preserves the caller's
    /// `splitUnknown` overfill semantics (ids.size() > 1) AND batch-register
    /// idempotency in registerIssuedOrderIds.
    using OrderIssuedFn = std::function<void(const std::string& code, bool isBuy,
        double price, uint32_t qty, const std::vector<uint32_t>& localids)>;

    struct Handlers {
        SubmitQuoteFn submitQuote;
        SubmitOrderFn submitOrder;
        CancelOrderFn cancelOrder;
        CancelRetryFn cancelRetry;
        CancelAllFn cancelAll;
        OrderIssuedFn orderIssued;   // optional; submitOrder path is reported by the caller
    };

    explicit OrderGateway(Handlers handlers) : m_handlers(std::move(handlers)) {}

    // ------------------------------------------------------------------
    // 2026-12-17: quoting_mode is the single routing authority.
    //
    // The OQM declares INTENT (a pair or a single leg); the gateway decides
    // which TraderAdapter interface to use:
    //   Paired   -> quote handler (quoteInsert), option and future alike
    //   BuySell  -> order handler (orderInsert)
    // A Paired request NEVER falls back to ordinary legs. Whether a target
    // venue supports native quote is an operator configuration precondition,
    // not a runtime capability probe.
    // ------------------------------------------------------------------
    enum class SendStyle { Paired, BuySell };
    using StyleFn = std::function<SendStyle(const std::string& code)>;

    void setStyleResolver(StyleFn fn) { m_styleFn = std::move(fn); }

    /// P1-6 (2026-12-20): report PHYSICAL submit requests.  The gateway is the
    /// only place that knows how many requests a call actually issued: a
    /// native quote insert is ONE request that yields two legs, while a
    /// BuySell split is one request per leg, and an action-rule split can turn
    /// one submitOrder into several.  Cancels are counted by the OQM instead —
    /// it owns the contract attribution for a localid.
    using SubmitReporter = std::function<void(const std::string& code, uint32_t requests)>;
    void setSubmitReporter(SubmitReporter fn) { m_submitFn = std::move(fn); }

    bool ready() const {
        return static_cast<bool>(m_handlers.submitQuote)
            && static_cast<bool>(m_handlers.submitOrder)
            && static_cast<bool>(m_handlers.cancelOrder)
            && static_cast<bool>(m_handlers.cancelAll);
        // cancelRetry is optional: when absent the pair watchdog falls back
        // to the ordinary endpoint only for attempts that are not in flight.
    }

    std::pair<uint32_t, uint32_t> submitQuote(const std::string& code,
                                              double bidP, uint32_t bidQ,
                                              double askP, uint32_t askQ) const {
        if (sendStyle(code) == SendStyle::Paired) {
            if (!m_handlers.submitQuote)
                return {0, 0};
            auto ids = m_handlers.submitQuote(code, bidP, bidQ, askP, askQ);
            // ONE physical quote request, however many legs it produced.
            if (ids.first != 0 || ids.second != 0) reportSubmit(code, 1);
            return ids;
        }

        // Split into independent order legs.  A single-sided quote insert
        // (one zero-volume leg) is itself field-invalid — the old paired
        // fallback produced exactly that on futures.
        uint32_t bidId = 0, askId = 0;
        if (bidQ > 0 && bidP > 0 && m_handlers.submitOrder) {
            auto ids = m_handlers.submitOrder(code, true, bidP, bidQ);
            reportIssued(code, true, bidP, bidQ, ids);   // T3.5: no ghost ids
            reportSubmit(code, (uint32_t)ids.size());    // P1-6: one request per order
            bidId = ids.empty() ? 0 : ids[0];
        }
        if (askQ > 0 && askP > 0 && m_handlers.submitOrder) {
            auto ids = m_handlers.submitOrder(code, false, askP, askQ);
            reportIssued(code, false, askP, askQ, ids);  // T3.5
            reportSubmit(code, (uint32_t)ids.size());
            askId = ids.empty() ? 0 : ids[0];
        }
        return {bidId, askId};
    }

    /// A single-side submission is ALWAYS an ordinary order — the quote API
    /// has no single-leg semantics.  Venue/style independent by construction.
    uint32_t submitLeg(const std::string& code, bool isBuy,
                       double price, uint32_t qty) const {
        if (qty == 0 || price <= 0 || !m_handlers.submitOrder) return 0;
        auto ids = m_handlers.submitOrder(code, isBuy, price, qty);
        reportIssued(code, isBuy, price, qty, ids);   // T3.5: no ghost ids
        reportSubmit(code, (uint32_t)ids.size());     // P1-6
        return ids.empty() ? 0 : ids[0];
    }

    std::vector<uint32_t> submitOrder(const std::string& code, bool isBuy,
                                      double price, uint32_t qty) const {
        if (!m_handlers.submitOrder) return {};
        auto ids = m_handlers.submitOrder(code, isBuy, price, qty);
        reportSubmit(code, (uint32_t)ids.size());   // P1-6
        return ids;
    }

    bool cancelOrder(uint32_t localid) const {
        if (!m_handlers.cancelOrder) return false;
        return m_handlers.cancelOrder(localid);
    }

    bool cancelRetry(uint32_t localid) const {
        if (!m_handlers.cancelRetry)
            return cancelOrder(localid);
        return m_handlers.cancelRetry(localid);
    }

    CancelSweepResult cancelAll(const std::string& code) const {
        return m_handlers.cancelAll ? m_handlers.cancelAll(code)
                                    : CancelSweepResult{};
    }

private:
    /// T3.5: report the full id vector from a gateway-internal submission.
    /// The public submitOrder path is NOT reported here — its caller (OTG
    /// SendSingleFn) already loops the full id vector into the registry.
    void reportIssued(const std::string& code, bool isBuy, double price,
                      uint32_t qty, const std::vector<uint32_t>& ids) const {
        if (!m_handlers.orderIssued || ids.empty()) return;
        m_handlers.orderIssued(code, isBuy, price, qty, ids);
    }

    SendStyle sendStyle(const std::string& code) const {
        // Safe default: BuySell (order path).  2026-12-20 (P2-13): the old
        // comment claimed a missing resolver must never route a FUTURES
        // contract into the quote API — that is no longer the semantics:
        // quoting_mode is the single routing authority and option/future
        // market making are symmetric.  The default is style-agnostic.
        return m_styleFn ? m_styleFn(code) : SendStyle::BuySell;
    }
    void reportSubmit(const std::string& code, uint32_t requests) const {
        if (m_submitFn && requests > 0) m_submitFn(code, requests);
    }
    Handlers m_handlers;
    StyleFn m_styleFn;
    SubmitReporter m_submitFn;
};

using OrderGatewayPtr = std::shared_ptr<OrderGateway>;

} // namespace wt_option
