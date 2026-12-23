/*!
 * \file OptionTradingGrid.h
 * \brief Trading object lifecycle manager (middle layer of 3-tier architecture)
 *
 * Migrated from quantbox optioncore/OptionTradingGrid.h (184 lines).
 * Business logic preserved: onAddOption creates OTD/ETD/UTD, manages OptionRisk,
 * delegates computeValues to OptionGrid.
 *
 * Architecture (composition replaces quantbox inheritance):
 *   OptionGrid (data) ← held by → OptionTradingGrid (trading objects)
 *   OptionTradingGrid ← held by → ControllableTradingGrid (execution)
 *
 * Key responsibilities:
 * 1. onAddOption: create OptionTradingData + bind executors + bind RiskData
 * 2. onAddExpiry: create ExpiryTradingData + UnderlyingTradingData
 * 3. Hold OptionRisk reference
 * 4. Delegate computeValues to OptionGrid
 * 5. Provide accessors: getTradingData, getUnderlyingTradingData, getExpiryTradingData
 */
#pragma once

#include "optioncoretypes.h"
#include "data/OptionGrid.h"
#include "data/OptionData.h"
#include "data/OptionTradingData.h"
#include "data/UnderlyingTradingData.h"
#include "data/ExpiryTradingData.h"
#include "data/IOptionGridListener.h"
#include "pricing/IOptionPricer.h"
#include "quote/OptionQuoteManager.h"
#include "OrderGateway.h"

// Forward declaration — IHftStraCtx defined in WT Includes
namespace wtp { class IHftStraCtx; }

#include <string>
#include <map>
#include <vector>
#include <memory>
#include <functional>
#include <utility>

namespace wt_option {

class OptionRisk;
using OptionRiskPtr = std::shared_ptr<OptionRisk>;

// Executor types (shared with CTG, set on OTD/UTD at creation)
using QuoteExecutor  = std::function<int32_t(const std::string& code, double bidP, uint32_t bidQ, double askP, uint32_t askQ)>;
using OrderExecutor  = std::function<int32_t(const std::string& code, bool isBuy, double price, uint32_t qty)>;
using CancelExecutor = std::function<int32_t(const std::string& code)>;

class OptionTradingGrid : public IOptionGridListener, public std::enable_shared_from_this<OptionTradingGrid>
{
public:
    OptionTradingGrid(OptionGridPtr grid);
    ~OptionTradingGrid() override = default;

    // --- IOptionGridListener (receives events from OptionGrid) ---
    void onAddOption(const OptionDataPtr& od) override;
    void onAddExpiry(const ExpiryDataPtr& ed) override;
    void onComputeValuesCompleted(const IOptionGrid* grid) override;

    // --- Executor binding (called by strategy before ticks arrive) ---
    void setQuoteExecutor(QuoteExecutor exec)   { m_quoteExec  = std::move(exec); }
    void setOrderExecutor(OrderExecutor exec)   { m_orderExec  = std::move(exec); }
    void setCancelExecutor(CancelExecutor exec) { m_cancelExec = std::move(exec); }

    /// Production order gateway.  HftOptionStrategy composes price-limit and
    /// issuance-registration policy before supplying this narrow interface.
    void setOrderGateway(OrderGatewayPtr gateway) { m_orderGateway = std::move(gateway); }
    void rewireOqmSenders();   // 2026-12-09: re-apply send wiring to EXISTING OQMs

    /// Continuous time source used by OQM TTL / retry / min-update clocks.
    /// Falls back to raw ctxTimeSeconds(ctx) when not supplied.
    using TimeFn = std::function<double()>;
    void setTimeFn(TimeFn fn) { m_timeFn = std::move(fn); }

    void setExchange(const std::string& exchg)  { m_exchange = exchg; }
    void setHftCtx(wtp::IHftStraCtx* ctx)            { m_hftCtx = ctx; }

    // P4.1 (F6): 统一 RFQ 回调注入——对当前及后续新建/重接的所有 OQM 自动生效
    using RfqSendHook = std::function<std::pair<uint32_t, uint32_t>(
        const std::string& code, double bidP, uint32_t bidQ, double askP, uint32_t askQ, const std::string& rfqId)>;
    void setRfqHooks(RfqSendHook sendFn,
                     OptionQuoteManager::RfqStateNotifyFn notifyFn,
                     std::function<bool()> channelReadyFn,
                     std::function<bool()> sendBudgetFn);
    /// 清空 _otg 两个真源表（m_tblOptionTradingData / m_tblUnderlyingTradingData）中所有 OQM 的
    /// 待回应 RFQ 队列（同步通知账本终态），返回去重后清理的 OQM 个数；非虚函数，不改 vtable/布局。
    size_t resetRfqPendingAll();
    /// P4.2 (参数真源收敛): 注入策略唯一真源（orderManager.option）的共享 RFQ 窗口与总开关。
    /// 立即应用到全部现有 OQM，并在 applyRfqHooks 中对后续新建/重接 OQM 持续生效（幂等、非虚函数）。
    void setRfqSharedPolicy(double windowMs, bool enable);

    // P11: Per-instrument-type OQM config (option vs future)
    void setOptionOQMConfig(const OptionQuoteManager::Config& cfg) { m_optionOqmCfg = cfg; }
    void setFutureOQMConfig(const OptionQuoteManager::Config& cfg) { m_futureOqmCfg = cfg; }
    void setHedgeOverride(uint32_t exp, const std::string& hedgeCode) { m_hedgeOverrides[exp] = hedgeCode; }
    void setQuoteStatistics(wt_option::QuoteStatistics* qs) { m_quoteStats = qs; }

    /// B11: position source for OTD::getPosition(). Injected by the strategy
    /// (reads its worker-thread-owned position map). Without it, QM_AUTO↔
    /// QM_CLOSE and auto-close logic see a permanent zero.
    using PositionSourceFn = std::function<int32_t(const std::string& code)>;
    void setPositionSourceFn(PositionSourceFn fn) { m_positionSource = std::move(fn); }

    /// A2: pre-trade limit checker applied to every OQM at creation time
    void setPreTradeCheckFn(OptionQuoteManager::PreTradeCheckFn fn) { m_preTradeFn = std::move(fn); }
    /// 2026-12-13 S0-9: deterministic local-block probe (channel down /
    /// forbidden backoff) so raw send failures on local gates don't arm a
    /// pointless 400ms retry loop.
    void setSendBlockedFn(OptionQuoteManager::SendBlockedFn fn) { m_sendBlockedFn = std::move(fn); }

    /// R-P0: dynamic OQM wiring.  Contracts are discovered after setupCTG(), so
    /// filter/guard/offset dependencies must be injected here and consumed at
    /// every future onAddOption()/onAddExpiry() as well.
    void setOptionRiskFilterChain(RiskFilterChainPtr chain) { m_optionFilterChain = std::move(chain); }
    void setFutureRiskFilterChain(RiskFilterChainPtr chain) { m_futureFilterChain = std::move(chain); }
    void setPositionGuardLookup(std::function<PositionGuardPtr(const std::string&)> fn) {
        m_positionGuardLookup = std::move(fn);
    }
    void setPositionOffsetLookup(std::function<PositionOffsetMgrPtr(const std::string&)> fn) {
        m_positionOffsetLookup = std::move(fn);
    }
    /// Called whenever an OQM tracks a newly issued localid.  The strategy
    /// mirrors it into the single IssuedOrderRegistry.
    using OrderIssuedFn = std::function<void(const std::string& code, bool isBuy,
                                             double price, uint32_t qty,
                                             uint32_t localid)>;
    void setOrderIssuedFn(OrderIssuedFn fn) { m_orderIssuedFn = std::move(fn); }

    /// B5: FIFO PnL matching mode for newly created trackers
    void setFifoPnlMode(bool on) { m_fifoPnl = on; }

    /// B07: reset all OQM lifetime counters (call on session begin)
    void onSessionBegin();
    /// 2026-12-01 (live-pressure-test ④c): channel-ready re-arms the OQM
    /// run-state guards (REJECT-ONLY latch, retry pacing) WITHOUT zeroing the
    /// per-DAY counters — the exchange cancel cap is per trading day and a
    /// mid-session reconnect must not grant a fresh allowance (10:16 reset
    /// let P.86000 reach 684 vs the 470 gate on 11-30).
    void onChannelReady();
    /// C5: atomically replace path with a full OQM lifetime-counter CSV
    /// snapshot (periodic 300s dump + session end).
    void dumpCountersCsv(const std::string& path) const;

    /// P1 follow-up (audit #4): inverse of dumpCountersCsv — restore every
    /// OQM's counters from the snapshot of the SAME trading day (later rows
    /// win, keeping legacy append-only dumps readable).  Returns restored codes.
    size_t restoreCountersFrom(const std::string& path);

    // --- OptionRisk ---
    const OptionRiskPtr& getPositionRisk() const { return m_spPositionRisk; }
    void setPositionRisk(OptionRiskPtr risk) { m_spPositionRisk = std::move(risk); }

    // --- Accessors ---
    OptionGridPtr getOptionGrid() const { return m_spGrid; }

    OptionTradingDataPtr getTradingData(const std::string& code) const;
    OptionTradingDataPtr getTradingData(uint32_t exp, strike_t stk, OptionRight right) const;

    UnderlyingTradingDataPtr getUnderlyingTradingData(const std::string& code) const;
    const std::map<std::string, UnderlyingTradingDataPtr>& getAllUnderlyingTradingData() const { return m_tblUnderlyingTradingData; }
    UnderlyingTradingDataPtr getFrontMonthTradingData() const { return m_spFrontMonthTradingData; }
    void setFrontMonthTradingData(UnderlyingTradingDataPtr utd) { m_spFrontMonthTradingData = std::move(utd); }

    ExpiryTradingDataPtr getExpiryTradingData(uint32_t exp) const;

    // --- Compute delegation ---
    void computeValues(IOptionPricer* pricer);

    // --- Enable/disable all trading data ---
    void enableAll();
    void disableAll();
    // 2026-12-10 (P0): automatic resume/suspend — never overwrite QuoteMode
    // (see OptionTradingGrid.cpp for rationale).
    void resumeActive();
    void suspendActive();

private:
    ExpiryTradingDataPtr __createExpiryTradingData(const ExpiryDataPtr& ed);

    OptionGridPtr m_spGrid;
    OptionRiskPtr m_spPositionRisk;

    // Executor hooks (from strategy, bound to each OTD/UTD at creation)
    QuoteExecutor  m_quoteExec;
    OrderExecutor  m_orderExec;
    CancelExecutor m_cancelExec;
    OrderGatewayPtr m_orderGateway;
    TimeFn         m_timeFn;
    std::string    m_exchange;
    wtp::IHftStraCtx*   m_hftCtx = nullptr;
    // P11: Per-instrument-type OQM config
    OptionQuoteManager::Config m_optionOqmCfg;
    OptionQuoteManager::Config m_futureOqmCfg;
    wt_option::QuoteStatistics* m_quoteStats = nullptr;  // non-owning
    PositionSourceFn m_positionSource;                    // B11
    OptionQuoteManager::PreTradeCheckFn m_preTradeFn;     // A2
    OptionQuoteManager::SendBlockedFn m_sendBlockedFn;    // S0-9 local-block probe
    RiskFilterChainPtr m_optionFilterChain;               // R-P0 dynamic wiring
    RiskFilterChainPtr m_futureFilterChain;               // R-P0 dynamic wiring
    std::function<PositionGuardPtr(const std::string&)> m_positionGuardLookup;
    std::function<PositionOffsetMgrPtr(const std::string&)> m_positionOffsetLookup;
    OrderIssuedFn m_orderIssuedFn;                        // R-P0 registration
    bool m_fifoPnl = false;                               // B5

    RfqSendHook m_rfqSendHook;
    OptionQuoteManager::RfqStateNotifyFn m_rfqNotifyHook;
    std::function<bool()> m_rfqChannelReadyHook;
    std::function<bool()> m_rfqSendBudgetHook;
    bool m_rfqSharedPolicySet = false;
    double m_rfqSharedWindowMs = 5000.0;
    bool m_rfqSharedEnable = false;
    void applyRfqHooks(const std::shared_ptr<OptionQuoteManager>& om);

    // Trading object tables.  OptionData/UnderlyingTradingData expose weak
    // back-pointers, so OTG must own the strong references.
    typedef std::map<std::string, OptionTradingDataPtr> OptionTradingTable;
    OptionTradingTable m_tblOptionTradingData;
    typedef std::map<std::string, UnderlyingTradingDataPtr> UnderlyingTable;
    UnderlyingTable m_tblUnderlyingTradingData;

    typedef std::map<uint32_t, ExpiryTradingDataPtr> ExpiryTable;
    ExpiryTable m_tblExpiryTradingData;
    std::map<uint32_t, std::string> m_hedgeOverrides;

    UnderlyingTradingDataPtr m_spFrontMonthTradingData;
};

using OptionTradingGridPtr = std::shared_ptr<OptionTradingGrid>;

} // namespace wt_option
