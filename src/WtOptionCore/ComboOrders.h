#pragma once

#include "optioncoretypes.h"
#include "OptionOrder.h"
#include <functional>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace wt_option {

class OptionData;

// Order execution callback - bridges to IHftStraCtx stra_buy/sell
struct ComboExecContext {
    // Send a single-leg order, returns localid (0 = failed)
    std::function<uint32_t(const std::string& code, bool isBuy, double price, uint32_t qty)> sendOrder;
    // Cancel an order by localid
    std::function<bool(uint32_t localid)> cancelOrder;
    // Get current time in seconds (for timeout)
    std::function<double()> getTime;
    // Optional (2026-12-13 S0-4 hardening): live aggressive price for a
    // residual-flatten order (isBuy = closing order direction).  Returning
    // <=0 falls back to the leg's reference price +/- 1 tick.
    std::function<double(const std::string& code, bool isBuy, double fallbackPx)> getUnwindPrice;
};

// ============================================================================
// SpreadComboOrder - 2-leg spread (buy leg1, sell leg2 or vice versa)
// Legs execute sequentially: leg1 first, then leg2 on leg1 fill.
// ============================================================================
class SpreadComboOrder : public ComboOrder {
public:
    SpreadComboOrder(const std::string& name, uint32_t totalSize,
                      double tickSize, ComboExecContext* ctx);

    // Setup legs: leg1 is sent first (most mispriced), leg2 is the hedge
    void setupLegs(OptionData* leg1, bool leg1IsBuy,
                   OptionData* leg2, bool leg2IsBuy,
                   double leg1Price, double leg2Price);

    SendResult sendOrders() override;
    void onFill(const OptionOrder& order, const FillEvent& fill) override;
    bool checkDone(bool timeout) override;

    // B04: lightweight fill routing entry — the strategy matches fills by
    // localid and calls this. Returns true if the id belongs to one of our legs.
    bool onLegFill(uint32_t localid, uint32_t fillQty);

    // Terminal callback (cancel/reject). `leftQty` is the unfilled remainder.
    // A leg2 cancellation before the hedge is complete cancels leg1 and marks
    // the combo FAILED instead of silently dropping it from the active list.
    bool onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty);

    bool isFailed() const { return m_failed; }

    // Check timeout - returns true if timed out and needs cancel
    bool checkTimeout();

    // Cancel all unfilled legs
    void cancelAll();

    bool isActive() const { return m_active; }
    bool isDone() const { return m_done; }
    bool hasOpenOrders() const {
        return (m_leg1Sent && !m_leg1Terminal && m_leg1Filled < m_totalSize)
            || !m_leg2Open.empty()
            || !m_unwindOpen.empty();   // S0-4: keep the object until the flatten is terminal
    }
    /// Overridable via scannerThrottle.comboTimeoutMs (audit 2026-11-13 v2 T1-6).
    void setTimeoutSec(double s) { m_timeoutSec = s; }

    /// 2026-12-13 S0-4 hardening: cancel a stale resting flatten order so its
    /// terminal callback re-prices the remaining net leg position (bounded by
    /// kMaxUnwindReprices).  Called from QuotePipelineHost::manageComboTimeouts.
    bool checkUnwindTimeout();
    void setUnwindTimeoutSec(double s) { m_unwindTimeoutSec = s; }
    void setUnwindEnabled(bool b) { m_unwindEnabled = b; }

private:
    void sendLeg2();
    void hedge(uint32_t qty);  // B27: top-up hedge for incremental leg1 fills

    ComboExecContext* m_execCtx;
    double m_tickSize;
    bool m_leg1Sent = false;
    bool m_leg2Sent = false;
    bool m_active = false;
    bool m_done = false;
    double m_sendTime = 0;
    double m_timeoutSec = 0.130;  // 130ms default (quantbox original); overridable via scannerThrottle.comboTimeoutMs

    // Leg info for execution
    std::string m_leg1Code, m_leg2Code;
    bool m_leg1IsBuy = false, m_leg2IsBuy = false;
    double m_leg1Price = 0, m_leg2Price = 0;
    uint32_t m_leg1LocalId = 0, m_leg2LocalId = 0;
    uint32_t m_totalSize = 0;
    uint32_t m_leg1Filled = 0;     // B27: cumulative leg1 fills
    uint32_t m_leg2Filled = 0;     // cumulative hedge fills
    uint32_t m_leg2Committed = 0;  // B27: hedge qty already ordered
    std::vector<uint32_t> m_leg2Ids;          // every hedge order id (top-ups included)
    std::unordered_set<uint32_t> m_leg2Open;  // hedge ids not yet terminal
    bool m_leg1Terminal = false;
    bool m_leg2Terminal = false;
    bool m_failed = false;
    void markFailed(const char* reason);

    /// S0-4 (2026-12-12, hardened 2026-12-13): flatten each leg's OWN net
    /// position (signed fills incl. flatten fills).  The 12-12 cross-leg
    /// formula `filled - otherFilled - unwound` double-counted the hedge when
    /// a flatten filled on leg1 and leg2 traded late before its cancel ack.
    struct UnwindRec {
        int leg = 0;            // 1 = leg1, 2 = leg2
        bool isBuy = false;     // closing order direction
        uint32_t qty = 0;
        uint32_t filled = 0;
        double sentSec = 0.0;
    };
    void unwindResidual();
    void applyNetFill(int leg, bool isBuy, uint32_t qty);
    double unwindPrice(int leg) const;
    static constexpr int kMaxUnwindReprices = 5;

    int64_t m_leg1NetPos = 0, m_leg2NetPos = 0;
    uint32_t m_leg1UnwindInFlight = 0, m_leg2UnwindInFlight = 0;
    std::unordered_map<uint32_t, UnwindRec> m_unwindRecs;
    std::vector<uint32_t> m_unwindIds;
    std::unordered_set<uint32_t> m_unwindOpen;
    double m_unwindTimeoutSec = 2.0;
    int m_unwindReprices = 0;
    bool m_unwindExhaustedLogged = false;
    bool m_unwindEnabled = true;
};

// ============================================================================
// SynComboOrder - 3-leg synthetic future (buy call + sell put + sell future)
// Legs execute sequentially: leg1 (option) first, then leg2 (option), then leg3 (future hedge)
// ============================================================================
class SynComboOrder : public ComboOrder {
public:
    SynComboOrder(const std::string& name, uint32_t totalSize,
                  double tickSize, int32_t optionVsFutureRatio,
                  ComboExecContext* ctx);

    // Setup: buy call, sell put, sell future (or reverse)
    void setupLegs(OptionData* call, OptionData* put, const std::string& futureCode,
                   bool buyCall, bool buyPut, bool buyFuture,
                   double callPrice, double putPrice, double futurePrice);

    SendResult sendOrders() override;
    void onFill(const OptionOrder& order, const FillEvent& fill) override;
    bool checkDone(bool timeout) override;

    // B04: lightweight fill routing entry (see SpreadComboOrder)
    bool onLegFill(uint32_t localid, uint32_t fillQty);

    // Terminal callback for a canceled/rejected leg. A partial leg must not be
    // treated as success; cancel the remaining legs and mark FAILED.
    bool onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty);

    bool isFailed() const { return m_failed; }

    bool checkTimeout();
    void cancelAll();

    bool isActive() const { return m_active; }
    bool isDone() const { return m_done; }
    /// True while any leg order or residual-unwind order is still open.
    bool hasOpenOrders() const;

private:
    struct LegExec {
        std::string code;
        bool isBuy = false;
        double price = 0;
        uint32_t localId = 0;       // first id, for backward compatibility
        std::vector<uint32_t> localIds;       // every order id for this leg
        std::unordered_set<uint32_t> openIds; // ids not yet terminal
        bool sent = false;
        bool filled = false;
        uint32_t filledQty = 0;     // cumulative fills received
        uint32_t desiredQty = 0;
        uint32_t committedQty = 0;  // cumulative qty actually ordered
    };

    void sendNextLeg();
    void recordLegId(LegExec& leg, uint32_t localid);
    bool isLegId(const LegExec& leg, uint32_t localid) const;
    void unwindResidual();
    bool allOrdersTerminal() const;

    ComboExecContext* m_execCtx;
    double m_tickSize;
    int32_t m_optFutRatio;  // option vs future ratio (e.g. 2:1 for SHFE options)
    bool m_active = false;
    bool m_done = false;
    double m_sendTime = 0;
    double m_timeoutSec = 0.130;
public:
    void setTimeoutSec(double s) { m_timeoutSec = s; }
private:
    bool m_unwound = false;

    int m_nextLegToSend = 0;  // 0=leg1, 1=leg2, 2=leg3(future)

    std::vector<LegExec> m_legExecs;
    std::vector<uint32_t> m_unwindIds;
    std::unordered_set<uint32_t> m_unwindOpen;
    bool m_failed = false;
    void markFailed(const char* reason);
};

// ============================================================================
// SimulComboOrder — simultaneous N-leg execution (Butterfly / VolSpread)
// ============================================================================
class SimulComboOrder : public ComboOrder {
public:
    struct LegInput {
        std::string code; bool isBuy; double price; uint32_t qty;
        double tickSize = 0.0;   // optional (2026-12-13): used for unwind aggression
    };
    SimulComboOrder(const std::string& name, std::vector<LegInput> legs,
                    ComboExecContext* ctx);

    SendResult sendOrders() override;
    void onFill(const OptionOrder& order, const FillEvent& fill) override;
    bool checkDone(bool timeout) override;

    bool onLegFill(uint32_t localid, uint32_t fillQty);
    bool onLegTerminal(uint32_t localid, bool canceled, uint32_t leftQty);
    void cancelAll();
    bool checkTimeout();
    bool checkUnwindTimeout();
    void setUnwindTimeoutSec(double s) { m_unwindTimeoutSec = s; }
    void setUnwindEnabled(bool b) { m_unwindEnabled = b; }

    bool isActive() const { return m_active; }
    bool isDone() const { return m_done; }
    bool isFailed() const { return m_failed; }
    bool hasOpenOrders() const;

private:
    struct LegExec {
        std::string code; bool isBuy = false; double price = 0; uint32_t qty = 0;
        double tickSize = 0.0;
        uint32_t localId = 0; uint32_t filled = 0; bool terminal = false;
        uint32_t unwindInFlight = 0;   // S0-4: open flatten qty for this leg
        int64_t netPos = 0;            // signed fills (buy + / sell -)
    };
    struct UnwindRec {
        size_t legIdx = 0;
        bool isBuy = false;
        uint32_t qty = 0;
        uint32_t filled = 0;
        double sentSec = 0.0;
    };
    std::vector<LegExec> m_execLegs;
    ComboExecContext* m_execCtx = nullptr;
    bool m_active = false;
    bool m_done = false;
    bool m_failed = false;
    double m_sendTime = 0;
    double m_timeoutSec = 0.130;
public:
    void setTimeoutSec(double s) { m_timeoutSec = s; }
private:
    /// S0-4 (2026-12-12, hardened 2026-12-13): flatten each leg's own net
    /// position at a live aggressive price (fallback reference ± 1 tick).
    void unwindResidual();
    double unwindPrice(const LegExec& leg) const;
    static constexpr int kMaxUnwindReprices = 5;
    std::vector<uint32_t> m_unwindIds;
    std::unordered_set<uint32_t> m_unwindOpen;
    std::unordered_map<uint32_t, UnwindRec> m_unwindRecs;
    double m_unwindTimeoutSec = 2.0;
    int m_unwindReprices = 0;
    bool m_unwindExhaustedLogged = false;
    bool m_unwindEnabled = true;
};

using SimulComboOrderPtr = std::shared_ptr<SimulComboOrder>;
using SpreadComboOrderPtr = std::shared_ptr<SpreadComboOrder>;
using SynComboOrderPtr = std::shared_ptr<SynComboOrder>;

} // namespace wt_option
