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

class OrderGateway {
public:
    using SubmitQuoteFn = std::function<std::pair<uint32_t, uint32_t>(
        const std::string& code, double bidP, uint32_t bidQ,
        double askP, uint32_t askQ)>;
    using SubmitOrderFn = std::function<std::vector<uint32_t>(
        const std::string& code, bool isBuy, double price, uint32_t qty)>;
    using CancelOrderFn = std::function<bool(uint32_t localid)>;
    /// 2026-12-01 (live-pressure-test ④): returns the number of cancel
    /// requests actually issued, so the OQM day mirror can count SEND-time
    /// volume — the sweep path bypasses the OQM canCancel() gate entirely
    /// and confirm-time counting let contracts blow past the daily cap.
    using CancelAllFn = std::function<uint32_t(const std::string& code)>;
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
        CancelAllFn cancelAll;
        OrderIssuedFn orderIssued;   // optional; submitOrder path is reported by the caller
    };

    explicit OrderGateway(Handlers handlers) : m_handlers(std::move(handlers)) {}

    // ------------------------------------------------------------------
    // 2026-12-09: send-style / venue routing — decoupled from OQM creation.
    //
    // The OQM declares INTENT (a pair or a single leg); the gateway decides
    // AT SEND TIME which TraderAdapter interface to use:
    //   Paired + venue quote-capable (options)  → quote handler (quoteInsert)
    //   everything else (futures, buy_sell, …)  → order handler (orderInsert)
    // Style is read per code at send time (hot-param friendly); venue
    // capability is derived from the instrument type — a futures contract can
    // NEVER reach the quote API regardless of configuration (the 12-09
    // field-error-15 incident: futures markup quotes submitted as CTP
    // combined quotes were rejected on every attempt).
    // ------------------------------------------------------------------
    enum class SendStyle { Paired, BuySell };
    using StyleFn = std::function<SendStyle(const std::string& code)>;
    using QuoteCapableFn = std::function<bool(const std::string& code)>;

    void setStyleResolver(StyleFn fn) { m_styleFn = std::move(fn); }
    void setQuoteCapableFn(QuoteCapableFn fn) { m_quoteCapableFn = std::move(fn); }

    bool ready() const {
        return static_cast<bool>(m_handlers.submitQuote)
            && static_cast<bool>(m_handlers.submitOrder)
            && static_cast<bool>(m_handlers.cancelOrder)
            && static_cast<bool>(m_handlers.cancelAll);
    }

    std::pair<uint32_t, uint32_t> submitQuote(const std::string& code,
                                              double bidP, uint32_t bidQ,
                                              double askP, uint32_t askQ) const {
        if (sendStyle(code) == SendStyle::Paired && quoteCapable(code)
            && m_handlers.submitQuote)
            return m_handlers.submitQuote(code, bidP, bidQ, askP, askQ);

        // Split into independent order legs.  A single-sided quote insert
        // (one zero-volume leg) is itself field-invalid — the old paired
        // fallback produced exactly that on futures.
        uint32_t bidId = 0, askId = 0;
        if (bidQ > 0 && bidP > 0 && m_handlers.submitOrder) {
            auto ids = m_handlers.submitOrder(code, true, bidP, bidQ);
            reportIssued(code, true, bidP, bidQ, ids);   // T3.5: no ghost ids
            bidId = ids.empty() ? 0 : ids[0];
        }
        if (askQ > 0 && askP > 0 && m_handlers.submitOrder) {
            auto ids = m_handlers.submitOrder(code, false, askP, askQ);
            reportIssued(code, false, askP, askQ, ids);  // T3.5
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
        return ids.empty() ? 0 : ids[0];
    }

    std::vector<uint32_t> submitOrder(const std::string& code, bool isBuy,
                                      double price, uint32_t qty) const {
        if (!m_handlers.submitOrder) return {};
        return m_handlers.submitOrder(code, isBuy, price, qty);
    }

    bool cancelOrder(uint32_t localid) const {
        if (!m_handlers.cancelOrder) return false;
        return m_handlers.cancelOrder(localid);
    }

    uint32_t cancelAll(const std::string& code) const {
        return m_handlers.cancelAll ? m_handlers.cancelAll(code) : 0;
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
        // Safe default: BuySell (order path) — a missing resolver must never
        // route a futures contract into the quote API.
        return m_styleFn ? m_styleFn(code) : SendStyle::BuySell;
    }
    bool quoteCapable(const std::string& code) const {
        // Safe default: NOT quote-capable — order path only.
        return m_quoteCapableFn ? m_quoteCapableFn(code) : false;
    }

    Handlers m_handlers;
    StyleFn m_styleFn;
    QuoteCapableFn m_quoteCapableFn;
};

using OrderGatewayPtr = std::shared_ptr<OrderGateway>;

} // namespace wt_option
