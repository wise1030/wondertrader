/*!
 * \file ControllableTradingGrid.h
 * \brief Execution scheduling grid: refresh → combineMarkets → rank → TPS limit → updateOrders
 *
 * Migrated from quantbox optiontrading/ControllableTradingGrid (157h+976cc).
 * Preserves: refresh loop, rank-based priority sorting, TPS throttling, cancel_only mode.
 * Replaces: OptionTradingGrid inheritance → holds OptionGridPtr,
 *   CommandServicesHelper/IPositionListener/IOrderStatusListener → removed,
 *   notifiable<T> → plain T, TradingContext → OptionTraderContext struct.
 */
#pragma once

#include "quote/BatchQuoteValidator.h"
#include "optioncoretypes.h"
#include "data/IOptionGridListener.h"
#include "core/check_markets.h"
#include "Scanners/IScanModule.h"  // IScanModule, IScannerListener

#include <string>
#include <vector>
#include <set>
#include <atomic>
#include <map>
#include <memory>
#include <functional>
#include <cstdint>

namespace wt_option {

class OptionGrid;
class OptionTradingGrid;
class OptionData;
class OptionTradingData;
class UnderlyingTradingData;
class IScanModule;
struct OptionTraderContext;

// Simplified trading context (replaces longbeach OptionTraderContext)
struct OptionTraderContext {
    std::atomic<bool> enabled{false};
    std::atomic<bool> panicked{false};
    std::function<double()> getTimeFn;
    double getTime() const { return getTimeFn ? getTimeFn() : 0; }
};

using OptionTraderContextPtr = std::shared_ptr<OptionTraderContext>;

// Executor callbacks (replaces trading::Order infrastructure)
// Quote request for async submission
struct PendingQuote {
    std::string code;
    double bidP = 0;
    uint32_t bidQ = 0;
    double askP = 0;
    uint32_t askQ = 0;
    bool isCancel = false;
    bool isFuture = false;
    UPDATE_TYPE utype = UT_NONE;
    int32_t rank = 0;
};

using OrderExecutor = std::function<int32_t(const std::string& code, bool isBuy, double price, uint32_t qty)>;
using CancelExecutor = std::function<int32_t(const std::string& code)>;
using QuoteExecutor = std::function<int32_t(const std::string& code, double bidP, uint32_t bidQ, double askP, uint32_t askQ)>;

class ControllableTradingGrid : public OptionGridListener, public IScannerListener {
public:
    ControllableTradingGrid(OptionGridPtr grid, OptionTraderContextPtr ctx);
    virtual ~ControllableTradingGrid();

    // Set executors for order placement
    void setOrderExecutor(OrderExecutor exec) { m_orderExec = std::move(exec); }
    void setCancelExecutor(CancelExecutor exec) { m_cancelExec = std::move(exec); }
    void setQuoteExecutor(QuoteExecutor exec) { m_quoteExec = std::move(exec); }

    // Scanner combo execution callback (set by strategy to bridge to IHftStraCtx)
    using ScannerExecuteFn = std::function<void(const ScannerHitEvent& event)>;
    void setScannerExecuteFn(ScannerExecuteFn fn) { m_scannerExec = std::move(fn); }

    /// Scanner-hit throttle (D): per-code cooldown — the same edge refires on
    /// every tick otherwise (measured 568 hits/s on one contract), which
    /// floods the combo executor and the async event queues.  A hit passes
    /// when the cooldown elapsed OR the signal grew by >= refireGrowth.
    void setScannerThrottle(double cooldownSec, double refireGrowth) {
        m_scanCooldownSec = cooldownSec > 0 ? cooldownSec : 0.0;
        m_scanRefireGrowth = refireGrowth > 0 ? refireGrowth : 0.0;
    }
    uint64_t throttledScannerHits() const { return m_throttledHits; }

    /// R8: session stop/resume notifications route through the strategy's
    /// unified state machine (single writer for enabled/panicked).
    void setSessionStopCallback(std::function<void(bool stopped)> cb) {
        m_sessionStopCb = std::move(cb);
    }

    // ------------------------------------------------------------------
    // 2026-12-10 (purge mode / C-fix): quote-generation suspended (market
    // data stale) must NOT suspend order-maintenance.  In purge mode the
    // desired-fill branches treat the grid like disabled: desired cleared
    // -> check_markets stages UT_CANCEL only -> drain sends/retries cancels
    // every batch.  Mechanism REUSES the disabled branch (multiMarket()
    // .clear(), P0-1/B1) rather than re-running stale reprice data — stale
    // ourMarket values must never re-stage new quotes.  quantbox
    // alignment: cancels are explicit state transitions, not passengers of
    // the reprice flow (ClockMonitor TIF cancels there).
    // NOTE: purge needs the batch stream to run — a fully dead feed (no
    // ticks AND no events) has no driver; the OQM watchdog (timer-driven)
    // remains the last-resort retyer, same as quantbox's TIF clock.
    // ------------------------------------------------------------------
    void enterPurgeMode(const char* reason);
    void exitPurgeMode();
    bool purgeModeActive() const { return m_purgeMode.load(std::memory_order_acquire); }

    // TPS control
    int32_t getMaxTransactionsPerSec() const { return m_maxTransactionsPerSec; }
    void setMaxTransactionsPerSec(int32_t tps) { m_maxTransactionsPerSec = tps; }
    int32_t getTransactionCount() const { return m_txCount; }

    // Async quote submission — drain pending quotes (called from worker thread)
    void drainPendingQuotes();

    // Main refresh loop — called on each compute cycle
    void refresh();

    /// P1 batch-4.2: whole-batch pre-send validation. Wired by the strategy
    /// (config `batch_validate`); null/disabled = no-op.
    void setBatchValidator(std::shared_ptr<BatchQuoteValidator> v) { m_batchValidator = std::move(v); }
    uint64_t batchVetoCount() const { return m_batchVetoCount; }

    // GridListener interface
    virtual void onComputeValuesCompleted(const IOptionGrid* grid) override;
    virtual void onAddOption(const OptionDataPtr& od) override;
    virtual void onAddExpiry(const ExpiryDataPtr& ed) override;

    // Scanner registration
    void addScanner(std::shared_ptr<IScanModule> scanner);
    void removeScanner(std::shared_ptr<IScanModule> scanner);

    // IScannerListener: called when a scanner detects an opportunity
    void onScannerHit(const ScannerHitEvent& event) override;

    // Phase 8: Operations
    void tradingStopMidDay();
    void resumeTrading();
    bool onSetQMode(const std::string& code, const std::string& modeStr);

private:
    // 2026-12-10 (purge mode): see enterPurgeMode comment above.
    std::atomic<bool> m_purgeMode{false};

    void onRefresh();

    int32_t rankOption(const std::shared_ptr<OptionTradingData>& otd, UPDATE_TYPE utype);
    int32_t rankFuture(const std::shared_ptr<UnderlyingTradingData>& utd, UPDATE_TYPE utype);

    OptionGridPtr m_grid;
    OptionTraderContextPtr m_ctx;
    OptionTradingGrid* m_otg = nullptr;  // raw ptr to OTG (non-owning, set by strategy)

public:
    void setOTG(OptionTradingGrid* otg) { m_otg = otg; }
    OptionTradingGrid* getOTG() const { return m_otg; }

    // Executors
    std::shared_ptr<BatchQuoteValidator> m_batchValidator;   // P1 batch-4.2
    uint64_t m_batchVetoCount = 0;
    void applyBatchValidation();                             // P1 batch-4.2

    OrderExecutor m_orderExec;
    CancelExecutor m_cancelExec;
    QuoteExecutor m_quoteExec;
    ScannerExecuteFn m_scannerExec;
    std::function<void(bool stopped)> m_sessionStopCb;   // R8

    // Scanner-hit throttle state (worker thread only)
    double   m_scanCooldownSec = 5.0;
    double   m_scanRefireGrowth = 0.25;
    uint64_t m_throttledHits = 0;
    std::unordered_map<std::string, double> m_lastHitTime;
    std::unordered_map<std::string, double> m_lastHitSignal;

    // TPS control
    int32_t m_maxTransactionsPerSec = 50;
    int32_t m_maxPanicTPS = 10;
    int32_t m_txCount = 0;
    double m_lastTransactionUpdateTime = 0;
    int32_t m_txDrop = 0;
    std::vector<PendingQuote> m_droppedQuotes;  // B16: dropped quotes for retry

    // Pending quote queue (collected in refresh, drained by worker)
    std::vector<PendingQuote> m_pendingQuotes;

    // Scanners
    std::vector<std::shared_ptr<IScanModule>> m_scanners;

    // Update tracking
    std::set<std::string> m_optUpdateSet;
    std::set<std::string> m_udlUpdateSet;
    std::map<std::string, bool> m_bUpdatedMap;
    std::map<uint32_t, bool> m_expiryReady;  // B15: expiry readiness tracking
    std::map<std::string, double> m_quoteCrossLast;  // E1 post-merge crossed-pair diagnostics

    int32_t m_traceLevel = 0;
};

using ControllableTradingGridPtr = std::shared_ptr<ControllableTradingGrid>;

} // namespace wt_option
