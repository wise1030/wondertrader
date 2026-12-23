/*!
 * \file UiSnapshotView.h
 * \brief UI bridge POD view types (worker -> IO thread handoff).
 *
 * Design: analysis/ui-migration-design-2026-11-16.md (v2.1). The worker
 * thread fills these plain structures (no IO, no locks held across calls);
 * the UiBridge IO thread serializes them to JSON Lines. All "has*" flags
 * carry the null/unknown semantics: a field the engine cannot source is
 * encoded as JSON null, never as an invented default.
 */
#pragma once

#include <map>
#include <string>
#include <vector>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "config/HotParamStore.h"   // batch 3: HotParamStamp for the params meta echo

namespace wt_option {

// ---------------------------------------------------------------------------
// Per-leg (one side of a strike) view
// ---------------------------------------------------------------------------
struct UiLegView
{
    std::string code;        // stdCode (OptionData::getCode) — identity for tickets/orders

    // Market book (0/0 means "no book" -> JSON null)
    double bid = 0, bidSz = 0;
    double ask = 0, askSz = 0;
    double last = 0;

    bool hasTheo = false;   double theo = 0;
    bool hasIv = false;     double iv = 0;
    bool hasDelta = false;  double delta = 0;
    bool hasVshift = false; double vshift = 0;   // theoVol - atmVol

    // P1 follow-up (五档深度): 5-level book from OptionMarket's B12 store.
    // Only encoded when the feed actually carries depth beyond level 1
    // (CTP options usually carry level 1 only — see snapshot size note).
    static constexpr int32_t DEPTH = 5;
    int32_t numBid = 0, numAsk = 0;
    double bidPx[DEPTH] = {}, askPx[DEPTH] = {};
    double bidSz5[DEPTH] = {}, askSz5[DEPTH] = {};

    bool hasPnl = false;    double pnl = 0;

    double pos = 0;                          // net position (offsets applied)
    bool hasQmode = false; int32_t qmode = 0;

    // P1 (2026-11-19) batch-2: our resting quote + queue position, ported
    // from quantbox optiontrader bqpos/aqpos semantics:
    //   qp == 0   our price is at the market best (or better)
    //   qp > 0    ticks behind the market best (price-gap approximation)
    //   qp < 0    crossing the spread (our bid >= market ask / vice versa)
    //   9999      no resting quote on this side
    bool hasOb = false;   double obid = 0, oask = 0;
    int32_t bqp = 9999, aqp = 9999;
};

struct UiStrikeView
{
    double k = 0;
    UiLegView C, P;
};

// ---------------------------------------------------------------------------
// Per-expiry view
// ---------------------------------------------------------------------------
struct UiExpiryView
{
    uint32_t expiry = 0;

    // P1 (2026-11-18): quoting enable from the expiry config — lets the UI
    // grey out disabled series instead of showing them green.
    bool quoting = false;

    double fwd = 0;
    bool fwdReady = false;
    /// 2026-12-16: merged single `fit` gate = session/drought latch && pricer
    /// curve availability (required curves && startup-confirm && freshness).
    bool fitReady = false;
    /// @deprecated mirror alias of fitReady (kept for protocol compatibility).
    bool curvesReady = true;
    std::string fitBlockReason;   // empty when fitReady; else session_open/drought/confirm_pending/stale/missing_curve/curve_pending
    bool underlyingValid = false;

    bool hasAtmVol = false;     double atmVol = 0;
    bool hasAtmVolSprd = false; double atmVolSprd = 0;
    int32_t daysToExpiry = 0;

    // Fit-gate diagnostics — same metric as the FITGATE log line
    // (HftOptionStrategy.cpp): legs with getBid() > 0.
    int32_t booksWithBid = 0, booksTotal = 0;

    bool hasGreeks = false; double greeksDelta = 0, greeksVega = 0;
    // P1 batch-5.2: full expiry greeks for the hedge panel + greek targets.
    // Gamma/theta ride the same hasGreeks flag (expGreeks is all-or-nothing).
    double greeksGamma = 0, greeksTheta = 0;
    bool hasTargDelta = false; double targDelta = 0;
    bool hasTargVega  = false; double targVega  = 0;

    // Audit 11-23: hot-adjustable spread params echo (SETPARAM sprd_*:<exp>).
    bool hasSprd = false;
    double sprdFwd = 0, sprdAtmvol = 0, sprdCorr = 0;
    // Batch 2: quoting/obligation echo (SETPARAM delta_*/max_*/sprd_fut/
    // enable_auto_close:<exp>) — hot-wins over config, read by the
    // SetParamPanel via the schema expField.
    double deltaMin = 0, deltaMax = 0;
    int32_t maxQsize = 0, maxPosStk = 0, maxPosOpt = 0;
    double sprdFut = 0;
    int32_t autoClose = 0;

    bool hasUnd = false;
    std::string undCode;
    double undBid = 0, undAsk = 0;
    double undBidSz = 0, undAskSz = 0;   // P1 UI: market depth
    double undPos = 0;
    // 2026-12-09 (batch-3 follow-up): futures QuoteMode + active echo — the
    // operator toggle (FUTQMODE) needs the current UTD state to render the
    // Q lamp.  QuoteMode is the state bit (QM_ON/QM_OFF), active is the
    // effective quoting gate (pricer computeOurMarketsFuture checks isActive).
    bool hasUndQmode = false;
    int32_t undQmode = 0;
    bool undActive = false;
    // Audit 11-22 (round 2): hedge-leg position delta in UNDERLYING units
    // (pos lots x contract size) — the same quantity the per-expiry hedge
    // gate (OptionHedgeCoordinator::checkMulti via OptionExpiryGreeks::
    // totalDelta) compares against hedgeDeltaThreshold.  Lets the BOARD
    // red rule match the engine exactly instead of option-delta-only.
    double undDelta = 0;
    // P1 UI: futures-leg market AND our market-making orders — the option
    // legs show both in the Grid (ordBid/ordAsk); the futures leg had
    // neither in the UI after UnderlierView was folded into the BOARD.
    bool hasUndOur = false;
    double undOurBid = 0, undOurAsk = 0, undOurBidSz = 0, undOurAskSz = 0;

    std::vector<UiStrikeView> strikes;
};

// ---------------------------------------------------------------------------
// Orders / fills
// ---------------------------------------------------------------------------
struct UiOrderView
{
    uint32_t id = 0;
    std::string code;
    bool buy = false;
    double px = 0;
    uint32_t qty = 0, filled = 0;
    double t = 0;            // strategy-clock issue seconds
    uint8_t tag = 0;         // P1 batch-4.3: OrderTag (0=Unknown,1=MM,2=Hedge,3=Scanner)
};

struct UiFillView
{
    std::string code;
    bool buy = false;
    double px = 0;
    uint32_t qty = 0;
    double t = 0;            // strategy-clock (sim) seconds — replay-safe
    uint8_t tag = 0;         // P1 batch-4.3: OrderTag of the parent order

    // P1 batch-6.3: issue-time pricing context for the attribution review.
    // Only present when fillAttribution capture is on (rec.ctx.valid).
    bool hasCtx = false;
    double theo = 0, midAtIssue = 0, iv = 0;
    double delta = 0, gamma = 0, vega = 0, theta = 0;
};

// ---------------------------------------------------------------------------
// Full snapshot (latest-wins single slot)
// ---------------------------------------------------------------------------
struct UiSnapshotView
{
    uint64_t seq = 0;            // worker _batchCount at build time
    uint64_t tsWallMs = 0;       // wall clock at build (age computed downstream)

    // TradingState
    std::string stateType;       // toString(TradingStateType)
    std::string stateReason;
    bool channelReady = false;
    bool underlyingReady = false;
    bool enabled = false;
    bool panicked = false;
    uint32_t tdate = 0;

    // Step 4 (2026-12-11): active component observability (pricer / signals /
    // direction predictor diagnostics — read-only, no runtime gating).
    std::string pricerType = "composite_mm";
    struct SignalInfo {
        std::string kind;
        std::string name;
        double weight = 0.0;
        bool ok = true;             // false when health == Fault
        std::string state = "ok";   // warmup | ok | stale | fault
    };
    std::vector<SignalInfo> signals;
    bool hasPredictor = false;
    std::string predictorType;
    bool predReady = false;
    /// T4.2 (remediation): explicit predictor state for UI — one of
    /// "off" | "load_error" | "warmup" | "ready" (never just a boolean).
    std::string predState = "off";
    double predBps = 0.0, predConf = 0.0, predNoiseBps = 0.0;

    // Portfolio greeks (OptionRisk::getPositionGreeks — OPTION positions
    // only; the futures-hedge delta lives in pfDelta below)
    bool hasGreeks = false;
    double gDelta = 0, gGamma = 0, gVega = 0, gVegaTW = 0, gTheta = 0;
    // Audit 11-22 (round 2): OptionRisk::getPortfolioDelta() = option delta
    // + m_pfuDelta (futures-hedge delta).  This is the quantity the delta
    // hedger actually compares with hedgeDeltaThreshold — the BOARD TOTAL
    // row must use it, not gDelta, or a hedged-flat book still shows red.
    double pfDelta = 0;

    // PnL (sum of per-contract PnlTrackers, mirrors the compute loop)
    bool hasPnl = false;
    double pnlCur = 0, pnlRealized = 0, pnlTurnover = 0;

    // Risk / limits
    bool limitsBreached = false;
    // 2026-11-25 follow-up: worst |exposure|/limit ratio across the checked
    // greeks (delta/gamma/vega/daily loss). Consumed by the UI risk panel —
    // keeps _riskSeverity from being a write-only member.
    double riskSeverity = 0.0;
    // §1.3: risk-source registry panel (name, severity, state line) — the
    // aggregate is max across sources; alarm-only breaches stay visible here.
    struct RiskSourceView { std::string name; double severity = 0; std::string line; };
    std::vector<RiskSourceView> riskSources;
    // P0-3: startup order-journal reconcile (multilayer-order-fix-plan §4.1
    // unknown-live observability).  expectedLive = journal's expected-live at
    // session begin; knownSurvivor = broker orders reconciled to the journal;
    // unknownLive = broker orders with NO journal record (warn-worthy).
    uint32_t reconcileExpectedLive = 0;
    uint32_t reconcileKnownSurvivor = 0;
    uint32_t reconcileUnknownLive = 0;
    /// T5.5 (remediation): contracts whose checkpoint realized PnL is suspect
    /// (position mismatch / never-confirmed sweep). Non-zero = daily-loss
    /// input partially unreconciled against the broker.
    uint32_t pnlUnreconciled = 0;
    /// Ch.19 #5: subset flagged at same-day restart (downtime fills unverified).
    uint32_t pnlDowntimeSuspect = 0;
    // 2026-12-17 P0: PnL seed-gate observability — pending blockers, timed-out
    // degraded contracts, and whether PnL/Greeks inputs are incomplete.
    uint32_t riskSeedPending = 0;
    uint32_t riskSeedTimedOut = 0;
    bool pnlDegraded = false;
    bool greeksDegraded = false;
    // P1/UI-1 (§7-2 实况): PositionGuard 健康聚合——guardNotOk = 处于
    // disabled/stale 的合约守卫数(>0 即有合约被守卫停报, 此前只在日志可见,
    // 22:22 fill 竞态短禁停 5s 自愈在 UI 上无任何痕迹)。
    uint32_t guardNotOk = 0;
    uint32_t guardTotal = 0;
    // 2026-12-17: OQM cancel-ack stuck observability.  Freeze is intentional
    // fail-safe (no auto query/unfreeze); UI must surface frozen contracts and
    // pending-cancel count/duration for operator action.
    uint32_t oqmCancelStuck = 0;
    uint32_t oqmCancelPending = 0;
    double oqmStuckMaxSec = 0;
    std::string oqmStuckCodes;
    int32_t tps = 0, tpsMax = 0;
    // P1 batch-5.1: delta-hedge fire threshold — the hedge panel colours a
    // row red when |$Δ| exceeds it while Γ≠0 (a gamma-active expiry that the
    // hedger cannot neutralise passively).
    double hedgeDeltaThreshold = 0;
    uint32_t ordersSent = 0, fills = 0, cancels = 0, rejects = 0;
    double cancelRatio = 0, fillRatio = 0;   // global: totals-derived
    // P1 batch-4.3: per-source (OrderTag) buckets — 0=Unknown 1=MM 2=Hedge 3=Scanner
    uint32_t liveByTag[4] = {0, 0, 0, 0};
    uint32_t fillsByTag[4] = {0, 0, 0, 0};
    bool hasSessionStop = false;
    int32_t sessionStopInSec = 0;

    // P1 batch-6.4: prediction accuracy (forward 30s + scanner convergence)
    uint32_t predResolved = 0, scanResolved = 0;
    double predHitRate = 0, predMae = 0, scanHitRate = 0, scanIc = 0;
    // §2.7: DirectionPredictor (ema_slope) calibration metrics — the AtmSig
    // gray-release gate reads these (hit rate / MAE of the direction forecast).
    uint32_t dirPredResolved = 0;
    double dirPredHitRate = 0, dirPredMae = 0;
    // §1.5: MM metrics (markout adverse-selection + fill quality, bps signed
    // by side; positive = favorable).  The alpha-calibration report reads these.
    uint32_t mmFillCount = 0;
    double mmMarkout5sBps = 0, mmMarkout30sBps = 0, mmFillQualityBps = 0;
    // §2.10 落点 A: per-exit telemetry watermarks (channel, last busSeq,
    // total count, age of last emission) — the five-exit liveness panel.
    struct TelemetryChannel {
        std::string channel;
        uint64_t seq = 0, count = 0, ageMs = 0;
    };
    std::vector<TelemetryChannel> telemetry;

    // Health
    double batchP50 = 0, batchP95 = 0, batchP99 = 0;   // microseconds
    uint64_t aepEvents = 0, queueDrops = 0;
    uint64_t mdOverflow = 0, traderDepth = 0;
    uint64_t eventDrops = 0, snapshotCoalesced = 0;
    uint64_t eventSeq = 0;   // §2.10: latest monotonic event sequence (watermark)

    // P4: RFQ 逐笔可观测（上限 200 条，活跃优先）与做市义务聚合
    struct UiRfqView {
        std::string rfqKey;
        std::string rfqId;
        std::string stdCode;
        std::string state;
        std::string reason;
        int32_t     direct = 0;
        uint64_t    recvMs = 0;
        uint64_t    waitMs = 0;
        int64_t     remainMs = 0;
        uint32_t    bidLocalId = 0;
        uint32_t    askLocalId = 0;
        double      bidPrice = 0.0;
        double      askPrice = 0.0;
        double      bidQty = 0.0;
        double      askQty = 0.0;
    };
    struct UiRfqObligationView {
        uint32_t received = 0;
        uint32_t answered = 0;
        uint32_t onTime = 0;
        uint32_t expired = 0;
        uint32_t rejected = 0;
        uint32_t blocked = 0;
        double   responseRate = 0.0;   // P4.1: 实际回应率（已发回应 / 收到）
        double   onTimeRate = 0.0;     // P4.1: 按时回应率（窗口内发出 / 收到）
        double   warnMs = 2000.0;      // rfq_warn_ms（ms）：前端紧急预警阈值 waitMs > warnMs（另含固定 remainMs<1000）
        double   p50Ms = 0.0;
        double   p95Ms = 0.0;
        uint32_t continuousPairs = 0;
        uint32_t rfqActivePairs = 0;
    };
    std::vector<UiRfqView> rfqs;
    UiRfqObligationView rfqObligation;

    std::vector<UiExpiryView> expiries;
    std::vector<UiOrderView> orders;                      // live orders only
    std::vector<std::pair<std::string, std::pair<double, double>>> contracts; // code -> {mult, tick}

    // Hot-param echo (P1 audit 11-23): registry-generated.  "values" carries
    // global keys; per-expiry values ride their expiry object; "schema"
    // drives the UI panel so a new backend key needs no frontend change.
    struct ParamSchemaEntry {
        std::string key;
        double min = 0, max = 0;
        bool perExpiry = false;
        const char* expField = nullptr;   // per-expiry echo field name
    };
    bool hasParams = false;
    std::map<std::string, double> pValues;
    std::vector<ParamSchemaEntry> pSchema;
    // Batch 3 (§E): per-key config baseline (diff badge: value != default)
    // and last-modification stamp (ts unix sec, by "ui"/"session").
    std::map<std::string, double> pDefaults;
    std::map<std::string, hotparam::HotParamStamp> pMeta;
};

// ---------------------------------------------------------------------------
// Event frames (bounded FIFO; order/trade/reject hints + command acks)
// ---------------------------------------------------------------------------
enum class UiEventType : uint8_t
{
    Order = 0,
    Trade = 1,
    Reject = 2,
    Ack = 3,
    Alert = 4,   // P1 batch-5.5: graded alert (order anomaly / panic / risk)
    Rfq = 5,     // P4: RFQ lifecycle transition (rfqKey / rfqStatus / code / msg)
};

struct UiEventFrame
{
    UiEventType type = UiEventType::Order;
    uint64_t seq = 0;         // worker _batchCount at push time
    // §2.10/TelemetryBus: monotonic PER-EVENT sequence (assigned by the
    // UiBridge at push) — a gap in eventSeq tells the consumer events were
    // dropped (FIFO overflow), which the batch-count seq cannot show.
    uint64_t eventSeq = 0;
    // §2.10 落点 A: global TelemetryBus sequence (total order across ALL
    // telemetry exits) — correlation watermark, NOT for per-channel gap
    // detection (that stays on eventSeq).
    uint64_t busSeq = 0;
    uint64_t tsWallMs = 0;

    // order/trade/reject payload
    uint32_t id = 0;
    uint8_t tag = 0;          // P1 batch-4.3: OrderTag of the parent order
    std::string code;
    bool buy = false;
    double qty = 0, px = 0;
    double left = 0;          // order: remaining qty
    bool canceled = false;

    // ack payload
    uint64_t cmdSeq = 0;
    bool ok = false;
    std::string err;

    // P1 batch-5.5: alert payload.  level 0=info 1=warn 2=error; msg rides in
    // the dedicated field (code stays empty for alerts).
    uint8_t level = 0;
    std::string msg;

    // P4: RFQ event payload
    std::string rfqKey;
    std::string rfqStatus;
};

} // namespace wt_option
