/*!
 * \file OptionQuoteManager.h
 * \brief Per-contract order lifecycle manager
 *
 * Migrated from quantbox QuoteOrderManager(760L) + DefaultOrderManager(1607L).
 * Enhanced with: incremental diffing, cancel throttle, cautious flipping,
 * scale factor, wait-for-cancels, PositionGuard/PositionOffsetMgr integration.
 *
 * OQM is framework-agnostic: all exchange operations must be injected through
 * OrderGateway sender functions by OptionTradingGrid.
 */
#pragma once

#include <deque>
#include "quote/OptionRfqLedger.h"

#include "data/OptionValues.h"    // MultiMarket, PriceSize
#include "risk/RiskFilterChain.h"
#include "QuoteStatistics.h"
#include "trading/OrderGateway.h"

#include <string>
#include <iosfwd>
#include <vector>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace wt_option {
class PositionOffsetMgr;
class PositionGuard;
using PositionOffsetMgrPtr = std::shared_ptr<PositionOffsetMgr>;
using PositionGuardPtr = std::shared_ptr<PositionGuard>;
}

namespace wt_option {

class OptionQuoteManager {
public:
    struct Config {
        // --- 基础报单参数 ---
        uint32_t max_side_orders = 1;
        uint32_t max_position = 50;
        double time_in_force_ms = 45000;
        // Legacy parser mirror only. Runtime routing reads quote_style alone.
        bool enable_quote_api = false;
        bool avoid_trade = false;
        std::string exchange = "SHFE";
        double tick_size = 0.5;

        // --- DefaultOM 功能补齐 ---
        bool check_potential_position = false;
        bool wait_for_cancels = false;
        double order_delay_ms = 0;
        // Cancel-ack watchdog: a lost cancel callback must not freeze a side forever.
        // 2026-12-20 (P0-2): 2000 -> 5000, aligned with the futures OQM that
        // production already configures.  SimNow returned cancel acks 24-36s
        // late on 12-18; a 2s watchdog burned all three retries inside 6s and
        // every one of them hit an already canceled/filled order (672
        // "报单已全成交或已撤销，不能再撤" errors in one night).
        double cancel_ack_timeout_ms = 5000;   // 0 = disabled
        uint32_t cancel_max_retries = 3;       // re-sends before declaring stuck
        // 2026-12-20 (P0-2): retry spacing multiplier — the k-th retry waits
        // base * backoff^k (1x / 2x / 4x by default).  1.0 restores the legacy
        // fixed interval.  The retry COUNT is unchanged; only their spacing.
        double cancel_retry_backoff = 2.0;

        // --- RFQ 回应（2026-12-21 P3，默认关闭；仅 quoting_mode == quote 有效） ---
        bool enable_rfq_response = false;
        bool rfq_pair_counts_as_continuous = false;
        // 以下四个限额/并发参数的策略级全局值由 orderManager.option 解析（_optionOqmCfg）单源执行；
        // 单位：计数（笔），0=不限制该预算
        uint32_t rfq_max_inflight_replaces = 4;    // 策略级“切换中”（尚未 Quoted/终态）全局并发预算（笔，0=不限）
        uint32_t rfq_max_responses_per_sec = 2;    // 策略级每秒实际发单预算（笔/滚动1s窗口，0=不限速）
        // 以下时间参数单位均为毫秒（ms）
        double rfq_response_window_ms = 5000.0;    // 回应截止窗口 ms（发送最晚窗口 & Quoted 留存窗口 & 按时率窗口）
        double rfq_warn_ms = 2000.0;               // 待回应预警阈值 ms：waitMs > rfq_warn_ms 判紧急（[0, window)）
        double rfq_min_hold_ms = 3000.0;           // P4.1: 最小留存时长 ms（须 < window，内除风控外不因偏离撤单）
        // 量纲为价格绝对单位（权利金点数/元每吨，与合约报价 tick_size 同量纲），非跳数、非金额；0=不额外限制
        double rfq_max_spread = 0.0;               // P4.1: RFQ 最大买卖价差（askPx-bidPx，价格单位；0=不额外限制）
        double rfq_min_qty = 1.0;                  // P4.1: RFQ 每腿最小数量（手/张，每边非双边合计；Loader 收敛 >=1.0）
        // v6.3 (CTP 指南 p.45): CFFEX 不填 ForQuoteSysID，窗口内对该合约报价即认定回应义务；
        // true 时若已有满足义务的活跃连续 pair 在场，直接以 CoveredByContinuous 结清，避免撤换连续 pair。
        bool rfq_cffex_continuous_covers = true;

        // P4.2 (参数真源收敛): 应用来自策略唯一真源（orderManager.option）的共享窗口与总开关，
        // 并复核本地 minHold 仍严格 < 同步后 window（保持 Loader 不变量）。
        void applyRfqSharedPolicy(double windowMs, bool enable)
        {
            rfq_response_window_ms = (windowMs > 0.0) ? windowMs : 5000.0;
            enable_rfq_response = enable;
            if (rfq_min_hold_ms < 0.0) rfq_min_hold_ms = 0.0;
            if (rfq_min_hold_ms >= rfq_response_window_ms)
                rfq_min_hold_ms = rfq_response_window_ms * 0.5;
        }

        // ③ (live-pressure-test): swept orders are kept presumed-dead for fill
        // attribution instead of being forgotten; purge them after this TTL.
        // 0 = keep until a terminal callback arrives.
        double presumed_dead_ttl_sec = 10.0;

        // --- 撤单限制 (三层) ---
        int32_t max_cancels_allowed = 0;      // hard limit (0=unlimited)
        int32_t cancel_buffer = 0;            // buffer below hard (true max = max - buffer)
        int32_t cancel_soft_max = 0;           // soft limit (warn only)
        int32_t hard_flat_after_n_fills = 0;
        int32_t reject_max_new_orders = -1;
        // P0 fix (2026-11-24): REJECT-ONLY used to latch for the whole trading
        // day — no in-session release, and the session-begin reset never
        // reached the OQMs on a mid-session restart. 11-24: funds-driven
        // entrust rejects (CTP err 31) latched every quoting contract within
        // 20 minutes and day-session quoting ran at ZERO orders for 6 hours.
        // With reject_release_sec > 0 the latch releases after this many
        // seconds without a NEW entrust reject; any new reject re-latches
        // (and re-logs).  0 keeps the old permanent latch.
        double reject_release_sec = 300.0;
        // P1 batch-4.4: second-tier response for the reject counter.
        // 0 = off.  When newOrders >= this, OQM cancels BOTH sides and locks
        // (hard-flat latch) until resetCounters() — reject-only is the first
        // tier (reject_max_new_orders).
        int32_t hard_flat_after_n_new_orders = 0;

        // --- 增强 (借鉴 DefaultOrderManager) ---
        double min_intra_update_period_ms = 0; // min ms between updateOrders (0=no limit)
        bool cautious_flipping = false;        // block orders that would flip position
        double scale_factor = 1.0;             // runtime order size multiplier (0-1)
        bool enable_ioc = false;                // IOC orders for quick close

        // --- A4: exchange quoting style (quantbox QuoteOrderManager absorption) ---
        enum QuoteStyle { QS_PAIRED = 0, QS_BUYSELL = 1 };
        // Single runtime authority. New quoting_mode and legacy keys are
        // resolved into this field by OqmConfigLoader.
        QuoteStyle quote_style = QS_BUYSELL;
        // False only for an unsupported quote combination (quote mode requires
        // exactly one current desired pair). New orders are suppressed while
        // cancel-only paths remain available; never silently switch modes.
        bool quoting_config_valid = true;
        // SHFE/INE: close-side orders are capped by closeable volume
        bool enable_offset_guard = false;

        // B3: right flag for OptionsShortLimitFilter (0=Put, 1=Call, 2=N/A)
        uint8_t right_flag = 2;

        // --- S0-9 raw send-failure retry (hardened 2026-12-13) ---
        bool enable_send_fail_retry = true;    // batch-release switch
        uint32_t send_fail_max_retries = 5;    // 0 = disable raw-send-fail retry
        double send_fail_retry_delay_ms = 400.0;   // base backoff (exponential, cap 16x)
    };

    using GetTimeFn = std::function<double()>;
    enum class SendKind : uint8_t { Quote, Ordinary };
    /// Returns true when an id==0 result came from a deterministic LOCAL gate
    /// (channel down / quote-only backoff / ordinary-only backoff / price
    /// limit) rather than a transient gateway failure — such blocks must not
    /// arm a 400ms retry loop. Quote and ordinary backoffs are independent.
    using SendBlockedFn = std::function<bool(const std::string&, SendKind)>;

    OptionQuoteManager(const std::string& code, const Config& cfg);
    const std::string& code() const { return m_code; }
    ~OptionQuoteManager() = default;

    // --- Core: update desired market -> send orders ---
    int32_t updateOrders(const MultiMarket& desired, bool cancel_only = false,
                         bool close_only = false);

    /// P0 fix (2026-11-25): live orders on one side, cancelPending included.
    uint32_t activeSideCount(bool isBuy) const;

    // --- Callbacks (from strategy on_order/on_trade) ---
    void onOrderStatusChange(uint32_t localid, bool isLong,
                              double totalQty, double leftQty,
                              double price, bool isCanceled);
    // P1-1: entrust failure (WT sends NO terminal on_order afterwards) —
    // clears the phantom OrderState and arms the reject retry, otherwise the
    // price level stops quoting forever.  Returns true if this OQM owned it.
    bool onOrderRejected(uint32_t localid);
    void onFill(uint32_t localid, bool isLong, double fill_px, uint32_t fill_qty);

    // --- Position ---
    void setPosition(int32_t pos) { m_position = pos; }
    int32_t getPosition() const { return m_position; }

    // --- External module setters ---
    void setRiskFilterChain(RiskFilterChainPtr chain) { m_filterChain = chain; }
    void setPositionOffsetMgr(PositionOffsetMgrPtr mgr) { m_positionOffset = mgr; }
    void setPositionGuard(PositionGuardPtr guard) { m_positionGuard = guard; }
    void setQuoteStatistics(QuoteStatistics* qs) { m_quoteStats = qs; }
    void setTickTimestampUs(uint64_t ts) { m_tickTimestampUs = ts; }
    void setCurrentTime(uint32_t hhmm, uint32_t secInMin) { m_timeHHMM = hhmm; m_secInMin = secInMin; }

    /// A2: pre-trade limit checker (RiskLimitsEx integration), runs BEFORE the
    /// filter chain. Return false to block the side. qty may be adjusted down.
    using PreTradeCheckFn = std::function<bool(const std::string& code, bool isBuy,
                                                double price, uint32_t& qty,
                                                int32_t currentPosition,
                                                std::string& reason)>;
    void setPreTradeCheckFn(PreTradeCheckFn fn) { m_preTradeCheck = std::move(fn); }

    /// A4: injectable single-leg sender (default: stra_buy/stra_sell via ctx).
    /// Injectable for unit tests.
    using SendSingleFn = std::function<uint32_t(bool isBuy, double price, uint32_t qty)>;
    void setSendSingleFn(SendSingleFn fn) { m_sendSingle = std::move(fn); }

    /// P1-7 (2026-12-20): full-id single-leg sender.  The framework can split
    /// ONE request into several orders (action-rule / per-order-unit clip), so
    /// the OQM must track EVERY localid — tracking only the first left the
    /// rest invisible: never cancelled, never counted in live size.  When set,
    /// sendTracked uses this seam instead of SendSingleFn.
    using SendSingleIdsFn = std::function<std::vector<uint32_t>(
        bool isBuy, double price, uint32_t qty)>;
    void setSendSingleIdsFn(SendSingleIdsFn fn) { m_sendSingleIds = std::move(fn); }

    /// Injectable paired-quote sender.  Production supplies the strategy
    /// gateway; tests may supply a deterministic sender.
    using SendQuoteFn = std::function<std::pair<uint32_t, uint32_t>(
        double bidP, uint32_t bidQ, double askP, uint32_t askQ)>;
    void setSendQuoteFn(SendQuoteFn fn) { m_sendQuote = std::move(fn); }

    /// CloseOnly ordinary order path. This is deliberately separate from the
    /// buy_sell market-making sender: quote mode must never reuse the legacy
    /// paired sendSingle path for a single leg.
    using SendCloseFn = std::function<uint32_t(bool isBuy, double price, uint32_t qty)>;
    void setSendCloseFn(SendCloseFn fn) { m_sendClose = std::move(fn); }

    /// Injectable cancel endpoints.  Production routes these through the same
    /// strategy gateway as new orders.
    using CancelOrderFn = std::function<bool(uint32_t localid)>;
    /// 2026-12-01 (live-pressure-test ④): returns the exact legs for which a
    /// physical cancel was issued plus the actual request count. Partial
    /// success must never mark unsent legs presumed-dead.
    using CancelAllFn = std::function<CancelSweepResult()>;
    /// Explicit new cancel attempt used by the pair watchdog. The ordinary
    /// cancel endpoint de-duplicates a request that is already in flight.
    using CancelRetryFn = std::function<bool(uint32_t)>;
    /// 2026-12-21 P1.1: queries whether a quote cancel is still physically in flight
    /// (AlreadyPending). Distinguishes in-flight de-duplication from sync failure so
    /// lost terminal reports converge to CancelStuck instead of spinning with a cleared latch.
    using CancelInFlightFn = std::function<bool(uint32_t localid)>;
    void setCancelOrderFn(CancelOrderFn fn) { m_cancelOrder = std::move(fn); }
    void setCancelRetryFn(CancelRetryFn fn) { m_cancelRetry = std::move(fn); }
    void setCancelAllFn(CancelAllFn fn) { m_cancelAll = std::move(fn); }
    void setCancelInFlightFn(CancelInFlightFn fn) { m_cancelInFlight = std::move(fn); }

    // --- P3: RFQ 回应（仅 quoting_mode == quote 且 enable_rfq_response=true 时生效） ---
    using SendRfqQuoteFn = std::function<std::pair<uint32_t, uint32_t>(
        double bidP, uint32_t bidQ, double askP, uint32_t askQ, const std::string& rfqId)>;
    using RfqStateNotifyFn = std::function<void(
        const std::string& rfqKey, RfqState state, uint32_t bidId, uint32_t askId, const char* reason)>;
    void setSendRfqQuoteFn(SendRfqQuoteFn fn) { m_sendRfqQuote = std::move(fn); }
    void setRfqStateNotifyFn(RfqStateNotifyFn fn) { m_rfqStateNotify = std::move(fn); }
    // P4.2: 策略共享 RFQ 政策同步与 OQM 本地承接资格单一口径（非虚函数，不改 vtable）
    void applyRfqSharedPolicy(double windowMs, bool enable) { m_cfg.applyRfqSharedPolicy(windowMs, enable); }
    bool rfqResponseEnabled() const {
        return m_cfg.enable_rfq_response && m_cfg.quote_style == Config::QS_PAIRED
            && m_cfg.quoting_config_valid && static_cast<bool>(m_sendRfqQuote);
    }
    const Config& getConfig() const { return m_cfg; }
    using RfqGateFn = std::function<bool()>;
    void setRfqChannelReadyFn(RfqGateFn fn) { m_rfqChannelReady = std::move(fn); }
    void setRfqSendBudgetFn(RfqGateFn fn) { m_rfqSendBudget = std::move(fn); }
    void resetRfqPending();   // P4.1: 清空待回应队列并同步通知账本终态（不遗漏 Queued）
    /// worker 线程入队一笔待回应询价（单合约上限 64）；返回是否接受入队。
    bool submitRfq(const std::string& rfqKey, const std::string& rfqId, double recvTimeSec);
    /// P4: 人工优先回应（移至队首，仍走 updateOrders 实时定价与风控仲裁）
    bool prioritizeRfq(const std::string& rfqKey);
    /// P4: 人工忽略（停止该 rfqKey 自动回应；若 pair 在场则撤单，终态不丢弃）
    bool ignoreRfq(const std::string& rfqKey);
    size_t pendingRfqCount() const { return m_rfqQueue.size(); }
    bool hasActiveRfqPair() const { return m_activeRfqPairKey != 0; }

    /// Called for every localid that enters OQM tracking.  The strategy uses
    /// this to mirror production OQM orders into the single
    /// IssuedOrderRegistry (anomaly protection + fill-deviation inputs).
    using OrderIssuedFn = std::function<void(bool isBuy, double price,
                                             uint32_t qty, uint32_t localid)>;
    void setOrderIssuedFn(OrderIssuedFn fn) { m_orderIssued = std::move(fn); }

    // --- Runtime param adjustment ---
    void setScaleFactor(double scale);
    void setMaxPosition(uint32_t maxPos) { m_cfg.max_position = maxPos; }

    /// B07: clear lifetime counters (cancel/new/fill/reject + hard-flat latch).
    /// MUST be called at each session begin — otherwise MaxCancel /
    /// MaxNewOrders / hard_flat_after_n_fills eventually lock all quoting.
    void resetCounters();
    /// ④c (live-pressure-test): channel-ready guard-only reset — re-arms the
    /// REJECT-ONLY latch / retry pacing WITHOUT touching the per-DAY counters
    /// (exchange cancel cap is per trading day).
    void resetGuards();
    /// ⑩ (live-pressure-test): a permanent entrust reject (position/funds
    /// insufficiency) exhausts the retry budget immediately — re-sending the
    /// same quote only feeds the reject storm.
    void notePermanentReject();

    /// C5: write one CSV row with this contract's lifetime counters to an
    /// open snapshot stream (atomic file replacement is owned by
    /// OptionTradingGrid::dumpCountersCsv).
    void dumpCountersCsv(std::ostream& os) const;

    /// 2026-12-20 (P0-2): cancel-reject entry.  Today NO cancel reject reaches
    /// this module — WtCore/TraderAdapter::onTraderError drops the action
    /// payload and TraderCTP does not override OnErrRtnOrderAction — so this
    /// seam is the WtOptionCore half of the closure; wiring the framework side
    /// is a one-line change per gateway and is deliberately out of scope here.
    ///  * alreadyTerminal = true ("报单已全成交或已撤销，不能再撤"): the exchange
    ///    refused because the order is ALREADY gone.  Stop the retry loop (a
    ///    re-send only produces the same error), keep the leg presumed-dead so
    ///    fill attribution and the unknown-live TTL alert survive, and wait for
    ///    the terminal status push.
    ///  * alreadyTerminal = false: a genuine cancel reject — release the
    ///    in-flight latch so the watchdog may open a NEW attempt (design §4.6:
    ///    CancelRejected 走撤单恢复，不走 insert reject).
    /// Returns true when the id was known to this OQM.
    bool onCancelRejected(uint32_t localid, bool alreadyTerminal);

    // --- Active state ---
    bool isActive() const { return m_active; }
    void setActive(bool b) { m_active = b; }
    bool isGuardOK() const;

    // --- Reject retry ---
    bool isRetryPending() const { return m_retryPending; }
    double getRetryDelayRemaining() const;

    /// S0-9 (2026-12-12): raw send failure (gateway returned id == 0) is NOT
    /// an entrust reject — no on_order/on_entrust callback ever arrives, so
    /// neither the reject-retry latch nor check_markets can see it: the OTD
    /// mirror already claims the level is live while the tracker is empty,
    /// and a quiescent batch therefore never re-drives the contract.
    /// This latch makes the gap visible to the CTG maintenance pass.
    bool isSendFailPending() const { return m_sendFailPending; }
    double getSendFailDelayRemaining() const;
    uint32_t getSendFailCount() const { return m_sendFailCount; }
    void setSendBlockedFn(SendBlockedFn fn) { m_sendBlockedFn = std::move(fn); }

    /// S0-9: TTL expiry as a standalone maintenance pass (same body the
    /// updateOrders path runs, minus all diffing).  Driving it from the CTG
    /// maintenance sweep keeps time_in_force_ms alive on contracts that have
    /// no pending quote, WITHOUT re-entering the send path — a full
    /// updateOrders drive would immediately re-send a level the TTL just
    /// pulled (send → TTL-cancel → send churn).
    int32_t expireTtl(double now);

    // --- Queries ---
    const MultiMarket& getCurrentMarket() const { return m_orderMarketTracker; }
    const MultiMarket& getLastDesired() const { return m_lastDesired; }
    int32_t getNumCancel() const { return m_numCancel; }
    int32_t getNumReject() const { return m_numReject; }
    int32_t getNumFill() const { return m_numFill; }
    int32_t getNumNewOrders() const { return m_numNewOrders; }
    int32_t getNumLateFills() const { return m_numLateFills; }

    /// P1 follow-up (audit #4): restore persisted per-day counters after
    /// session-begin resetCounters(), so an intraday restart keeps accruing
    /// toward the exchange cancel limits (dumpCountersCsv already exported
    /// these values at session end — only the restore half was missing).
    void restoreCounters(int32_t cancels, int32_t newOrders, int32_t fills,
                         int32_t rejects, int32_t lateFills) {
        m_numCancel = cancels; m_numNewOrders = newOrders; m_numFill = fills;
        m_numReject = rejects; m_numLateFills = lateFills;
    }
    bool isHardFlatMode() const { return m_hardFlatMode; }
    /// ③ (live-pressure-test): swept-but-unconfirmed orders kept in the book
    /// for fill attribution — test/ops introspection.
    size_t presumedDeadCount() const;
    /// P1 batch-4.4: first tier of the reject ladder (reject-only entered).
    bool isRejectOnlyMode() const { return m_rejectOnlyMode; }
    /// True when cancel retries exhausted without a terminal callback; new
    /// orders on this instrument are suppressed until the order goes terminal.
    bool isCancelStuck() const { return m_cancelStuck; }
    /// 2026-12-17: observability for stuck cancel state (freeze is intentional
    /// fail-safe; operator/UI needs to know which contracts are frozen/how long).
    double getCancelStuckSince() const { return m_cancelStuckSince; }
    uint32_t cancelPendingCount() const;
    const std::string& getCode() const { return m_code; }
    int32_t getTrueMaxCancels() const;

    void setGetTimeFn(GetTimeFn fn) { m_getTime = std::move(fn); }

    // --- Send/cancel seams (public: driven by OTD and the 11-30 fix tests) ---
    int32_t cancelSide(bool isBuy, bool ignore_daily_gate = false);   // returns cancels actually sent this call (B22a)
    uint32_t sendCancelAll();
    bool canCancel() const;           // cancel throttle: day-cap gate (moved public, was private)
    void scanCancelTimeouts(double now);  // cancel watchdog + ③ presumed-dead purge
    int32_t getMissingPriceLevelSize(double price, uint32_t desiredSize, bool isBuy) const;
    void trackOrder(bool isBuy, double px, uint32_t sz, uint32_t localid);  // B21

private:
    // --- Send via WT API ---
    std::pair<uint32_t, uint32_t> sendQuote(double bidP, uint32_t bidQ,
                                              double askP, uint32_t askQ);
    uint32_t sendSingle(bool isBuy, double price, uint32_t qty);  // A4
    /// S0-9: send + track in one step; a zero id arms the send-failure latch
    /// so the level cannot stay unrealized behind the OTD mirror.
    uint32_t sendTracked(bool isBuy, double price, uint32_t qty);
    void noteSendFailure(SendKind kind);
    bool sendCancelById(uint32_t localid);
    bool sendCancelRetry(uint32_t localid);
    int32_t updatePair(const MultiMarket& desired, bool closeOnly,
                       double bidPx, uint32_t bidQty, bool blockBid,
                       double askPx, uint32_t askQty, bool blockAsk,
                       int32_t ttlTxns);
    int32_t handleQuoteClose(const MultiMarket& desired, double bidPx,
                             uint32_t bidQty, bool blockBid, double askPx,
                             uint32_t askQty, bool blockAsk);
    bool hasUnresolvedQuoteState() const;
    bool hasUnresolvedPair() const;
    bool hasActiveCloseOrder() const;
    int32_t cancelQuotePair(uint64_t pairKey, bool forceRetry);
    void trackQuotePair(double bidPx, uint32_t bidQty, uint32_t bidId,
                        double askPx, uint32_t askQty, uint32_t askId);
    void markQuoteLegTerminal(uint32_t localid);
    void finalizePairReject(uint64_t pairKey);
    uint32_t trackCloseOrder(bool isBuy, double price, uint32_t qty,
                             uint32_t localid);
    void clearCancelStuck() { m_cancelStuck = false; m_cancelStuckSince = 0; }
    void applyOffsetGuard(uint32_t& qty, bool isBuy);             // A1 guard

    // --- P3: 单合约 RFQ 意图仲裁（复用 PairState / sendCancelAll / 终态回调，不建第三套状态机） ---
    struct RfqIntent {
        std::string rfqKey;
        std::string rfqId;
        double      recvTimeSec = 0.0;
    };
    int32_t processRfqArbitration(const MultiMarket& desired,
                                  double bidPx, uint32_t bidQty, bool blockBid,
                                  double askPx, uint32_t askQty, bool blockAsk,
                                  int32_t ttlTxns);
    void checkActiveRfqCompletion();
    void notifyRfq(const std::string& key, RfqState st, uint32_t bidId, uint32_t askId, const char* reason);

    // --- Cancel helpers ---
    void cancelByPrice(bool isBuy, double price);
    void rebuildOrderMarketTracker();

    PreTradeCheckFn m_preTradeCheck;   // A2
    SendSingleFn m_sendSingle;         // A4 test seam
    SendSingleIdsFn m_sendSingleIds;   // P1-7: full-id seam (preferred by sendTracked)
    SendQuoteFn m_sendQuote;           // gateway seam
    SendCloseFn m_sendClose;           // CloseOnly ordinary seam
    CancelOrderFn m_cancelOrder;       // gateway seam
    CancelRetryFn m_cancelRetry;       // explicit new cancel attempt
    CancelAllFn m_cancelAll;           // gateway seam
    CancelInFlightFn m_cancelInFlight; // P1.1: AlreadyPending / in-flight query
    SendRfqQuoteFn m_sendRfqQuote;     // P3: RFQ 回应发单出口
    RfqStateNotifyFn m_rfqStateNotify; // P3: RFQ 账本状态通知
    RfqGateFn m_rfqChannelReady;       // P4.1: 通道就绪门禁（未就绪保持排队，不误标 Unsupported）
    RfqGateFn m_rfqSendBudget;         // P4.1: 全局限速预算（每秒实际发送回应数）
    double m_rfqNextSendTime = 0.0;    // P4.1: RFQ 独立退避（不污染连续报价 noteSendFailure）
    std::deque<RfqIntent> m_rfqQueue;
    std::string m_activeRfqKey;
    uint64_t m_activeRfqPairKey = 0;
    double m_activeRfqSentTime = 0.0;
    bool m_activeRfqFilled = false;
    bool isCancelPhysicallyInFlight(uint32_t localid) const {
        return m_cancelInFlight && m_cancelInFlight(localid);
    }
    OrderIssuedFn m_orderIssued;       // production registration hook

    // --- Incremental diffing ---
    int32_t updateSide(bool isBuy, const PriceSize& desired);   // txns issued this call

    // --- STP ---
    bool is_crossed(double bidP, double askP) const;

    // --- Cancel throttle ---
    bool isCancelSoftWarn() const;

    // --- Per-contract order state ---
    struct OrderState {
        enum class Phase : uint8_t { New, Live, CancelPending, Dead };

        uint32_t localid = 0;
        // Zero for ordinary buy_sell/close orders. Native quote legs share the
        // bid localid as their pair key.
        uint64_t pairKey = 0;
        bool closeOrder = false;
        bool isBuy = false;
        double price = 0;
        uint32_t qty = 0;
        uint32_t filled = 0;
        bool active = false;
        bool cancelPending = false;
        double cancelSentTime = 0;   // last cancel send (seconds)
        uint32_t cancelRetry = 0;    // cancel re-sends
        double issueTime = 0;
        bool acknowledged = false;  // B24: set on first exchange ack
        Phase phase = Phase::New;   // C4: explicit lifecycle phase
        // ③ (live-pressure-test): swept-but-unconfirmed order. Kept in the
        // book so late fills keep their attribution, EXCLUDED from live-size
        // math so quoting resumes immediately, purged after the TTL.
        bool presumedDead = false;
        double presumedDeadTime = 0;
        // 2026-12-04 multilayer review: presumed-dead is NO LONGER purged into
        // a quote-eligible state.  After the TTL we keep it blocking and alert
        // once; only a terminal callback / explicit reconcile may clear it.
        bool unknownLiveAlerted = false;

        static const char* phaseName(Phase p) {
            switch (p) {
            case Phase::New: return "New";
            case Phase::Live: return "Live";
            case Phase::CancelPending: return "CancelPending";
            case Phase::Dead: return "Dead";
            }
            return "?";
        }
    };

    /// Lightweight pair coordination only. Per-leg timeout/retry/unknown-live
    /// mechanics remain in OrderState; this structure owns pair-level
    /// cancellation, reject completion and generation bookkeeping.
    struct PairState {
        uint64_t key = 0;
        uint32_t bidId = 0;
        uint32_t askId = 0;
        uint64_t generation = 0;
        bool bidTerminal = false;
        bool askTerminal = false;
        bool cancelInFlight = false;
        bool cancelRetryPending = false;
        bool rejectPending = false;
        bool rejectCounted = false;
        uint32_t cancelAttempts = 0;
        double cancelSentTime = 0;
    };

    std::string m_code;
    Config m_cfg;
    GetTimeFn m_getTime;

    bool m_active = false;
    int32_t m_position = 0;
    int32_t m_numCancel = 0;
    int32_t m_numReject = 0;
    int32_t m_numFill = 0;
    int32_t m_numNewOrders = 0;
    int32_t m_numLateFills = 0;
    double m_lastUpdateCycleTime = 0;
    double m_lastUpdateTime = 0;
    static constexpr double LATE_FILL_THRESHOLD = 1.0;
    bool m_hardFlatMode = false;
    bool m_rejectOnlyMode = false;   // P1 batch-4.4
    bool m_rejectOnlyLogged = false;
    bool m_ttlGateLogged = false;    // L2 (live-pressure-test): one-shot warn when the canCancel gate blocks a TTL cancel
    bool m_cancelStuck = false;
    double m_cancelStuckSince = 0;
    double m_lastCancelStuckLog = 0;
    bool m_cancelSoftLogged = false;       // log once per soft-cap excursion
    bool m_stopCancelGateLogged = false;   // stop/GetFlat bypassed exhausted day gate
    double m_lastEmergencySweepTime = 0;   // rate limit stop-path contract sweeps

    // Runtime scale factor (separate from config for runtime adjustment)
    double m_runtimeScale = 1.0;

    std::vector<OrderState> m_bidOrders;
    std::vector<OrderState> m_askOrders;

    // Session-lifetime pair bookkeeping. Entries are intentionally retained
    // after terminal so a late second-leg reject callback remains attributable
    // and cannot be reported as unowned or counted twice.
    std::unordered_map<uint64_t, PairState> m_pairs;
    std::unordered_map<uint32_t, uint64_t> m_orderPairs;
    uint64_t m_pairGeneration = 0;
    uint64_t m_currentPairKey = 0;

    MultiMarket m_orderMarketTracker;
    MultiMarket m_lastDesired;

    // Enhancement modules
    RiskFilterChainPtr m_filterChain;
    PositionOffsetMgrPtr m_positionOffset;
    PositionGuardPtr m_positionGuard;

    // Quote statistics (actual order execution stats)
    QuoteStatistics* m_quoteStats = nullptr;  // non-owning, owned by HftOptionStrategy
    uint64_t m_tickTimestampUs = 0;           // last tick arrival time (for latency)
    uint32_t m_timeHHMM = 0;                  // current time HHMM (for session-based stats)
    uint32_t m_secInMin = 0;                   // seconds within minute [0,59]

    /// Push posted market snapshot to QuoteStatistics
    void pushQuoteStats();

    // Reject retry
    uint32_t m_rejectRetryCount = 0;
    uint32_t m_rejectMaxRetries = 3;
    double m_rejectRetryDelayMs = 400;
    double m_lastRejectTime = 0;
    bool m_retryPending = false;

    // S0-9: raw send failure latch (gateway returned id == 0).
    bool m_sendFailPending = false;
    double m_lastSendFailTime = 0;
    uint32_t m_sendFailCount = 0;
    uint32_t m_sendFailStreak = 0;
    bool m_sendFailExhausted = false;
    MultiMarket m_currentDesiredSnapshot;   // desired at updateOrders entry
    MultiMarket m_lastFailedDesired;        // desired when the last send failed
    bool m_sendFailNotedThisUpdate = false; // per-update streak dedup (2 legs = 1 round)
    SendBlockedFn m_sendBlockedFn;
};

using OptionQuoteManagerPtr = std::shared_ptr<OptionQuoteManager>;

} // namespace wt_option
