// Protocol types for the WtOptionCore P1 UI bridge (JSON Lines).
// Mirrors ../UiSnapshotView.h + ../UiSnapshotBuilder.cpp encode*().

export interface LegView {
  code: string;
  // P1 batch-2: our resting quote + queue position (0=best, >0=ticks behind,
  // -1=crossing, 9999=none) — bqp for our bid, aqp for our ask.
  obid?: number | null;
  oask?: number | null;
  bqp?: number;
  aqp?: number;
  bid: number | null;
  bidSz: number | null;
  ask: number | null;
  askSz: number | null;
  // P1 follow-up (五档深度): levels beyond best as [px, qty][] (absent when
  // the feed only carries level 1 — CTP options usually do).
  bd?: [number, number][] | null;
  ad?: [number, number][] | null;
  last: number | null;
  theo: number | null;
  iv: number | null;
  delta: number | null;
  vshift: number | null;
  pos: number;
  qmode: number | null;
  pnl: number | null;
}

export interface StrikeView {
  k: number;
  C: LegView;
  P: LegView;
}

export interface ExpiryGreeksView {
  delta: number | null;
  vega: number | null;
  gamma?: number | null;   // batch-5.2 hedge panel
  theta?: number | null;
}

export interface UndView {
  code: string;
  bid: number | null;
  ask: number | null;
  bidSz?: number | null;
  askSz?: number | null;
  pos: number | null;
  // 2026-12-09 (batch-3 follow-up): futures QuoteMode echo — QM_ON=1, QM_OFF=-1;
  // active is the effective quoting gate (pricer checks isActive).
  qmode?: number;
  active?: boolean;
  // hedge-leg position delta in underlying units (lots x contract size) —
  // same quantity the per-expiry hedge gate uses (audit 11-22 round 2).
  undDelta?: number | null;
  // P1 UI: our futures-leg quotes (symmetric to ordBid/ordAsk on options)
  ourBid?: number | null;
  ourAsk?: number | null;
  ourBidSz?: number | null;
  ourAskSz?: number | null;
}

export interface ExpiryView {
  expiry: number;
  quoting?: boolean;   // false = quoting disabled (config enable=false) — grey out
  fwd: number | null;
  fwdReady: boolean;
  fitReady: boolean;
  /** @deprecated mirror alias of fitReady (merged single fit gate, 2026-12-16) */
  curvesReady?: boolean;
  fitBlockReason?: string;   // '' when ready; else session_open/drought/confirm_pending/stale/missing_curve/curve_pending
  underlyingValid: boolean;
  atmVol: number | null;
  atmVolSprd: number | null;
  daysToExpiry: number;
  booksWithBid: number;
  booksTotal: number;
  greeks: ExpiryGreeksView;
  targDelta?: number | null;   // batch-5.2 greek targets (absent = no target)
  targVega?: number | null;
  und: UndView | null;
  strikes: StrikeView[];
  // Audit 11-23: hot spread params echo (SETPARAM sprd_*:<exp>)
  sprdFwd?: number | null;
  sprdAtmvol?: number | null;
  sprdCorr?: number | null;
  // Batch 2: quoting/obligation echo (hot-wins over config; SetParamPanel
  // reads these via the schema expField)
  deltaMin?: number | null;
  deltaMax?: number | null;
  maxQsize?: number | null;
  maxPosStk?: number | null;
  maxPosOpt?: number | null;
  sprdFut?: number | null;
  autoClose?: number | null;
}

export interface StateView {
  trading: string;
  reason: string;
  channelReady: boolean;
  underlyingReady: boolean;
  enabled: boolean;
  panicked: boolean;
  tdate: number;
  // Step 4 (2026-12-11): active component observability
  pricerType?: string;
  signals?: {
    kind: 'alpha' | 'risk';
    name: string;
    weight?: number;
    // 2026-12-12 signal audit: health gate (absent on old .so → treated as ok).
    ok?: boolean;
    state?: 'warmup' | 'ok' | 'stale' | 'fault';
  }[];
  predictor?: {
    type: string;
    // T4.2 (remediation): explicit state — "off" | "load_error" | "warmup" | "ready".
    // Optional for wire compatibility with an old .so (field absent → undefined).
    state?: string;
    ready: boolean;
    expectedBps: number;
    confidence: number;
    noiseBps: number;
  } | null;
}

export interface GreeksView {
  delta: number | null;      // OPTION positions only
  gamma: number | null;
  vega: number | null;
  vegaTW: number | null;
  theta: number | null;
  // option delta + futures-hedge delta — the delta hedger's trigger
  // quantity (OptionRisk::getPortfolioDelta; audit 11-22 round 2).
  pfDelta?: number | null;
}

export interface PnlView {
  cur: number | null;
  realized: number | null;
  turnover: number | null;
}

export interface RiskView {
  limitsBreached: boolean;
  tps: number;
  tpsMax: number;
  ordersSent: number;
  fills: number;
  cancels: number;
  rejects: number;
  cancelRatio: number | null;
  fillRatio: number | null;
  sessionStopInSec: number | null;
  liveByTag?: number[];    // per-source live orders (batch-4.3)
  fillsByTag?: number[];   // per-source today's fills
  severity?: number;       // C6: worst |exposure|/limit ratio (panel pending)
  // P0-3: order-journal reconcile (unknown-live observability)
  reconcile?: {
    expectedLive: number;      // journal expected-live at session begin
    knownSurvivor: number;     // broker survivors reconciled to the journal
    unknownLive: number;       // broker orders with NO journal record
    pnlUnreconciled?: number;  // T5.5: checkpoint PnL suspect contracts (position mismatch/sweep)
    downtimeSuspect?: number;  // Ch.19 #5: subset with unverified downtime fills after restart
  };
  // P1/UI-1: PositionGuard health (§7-2: disabled guards were log-only)
  guardNotOk?: number;
  // 2026-12-17 P0: PnL seed-gate observability (never silently blind/degraded)
  riskSeedPending?: number;
  riskSeedTimedOut?: number;
  pnlDegraded?: boolean;
  greeksDegraded?: boolean;
  // 2026-12-17: OQM cancel-ack stuck observability (freeze is fail-safe; no auto query/unfreeze)
  oqmCancelStuck?: number;
  oqmCancelPending?: number;
  oqmStuckMaxSec?: number;
  oqmStuckCodes?: string;
  // §1.3: risk-source registry panel (name/severity/line)
  riskSources?: { name: string; severity: number; line: string }[];       // contracts whose guard is disabled/stale
  guardTotal?: number;       // total per-contract guards
}

export interface PredView {
  resolved: number;
  hitRate: number | null;
  mae: number | null;
  scanResolved: number;
  scanHitRate: number | null;
  scanIc: number | null;
  // §2.7: DirectionPredictor (ema_slope) calibration metrics
  dirPredResolved?: number;
  dirPredHitRate?: number | null;
  dirPredMae?: number | null;
  // §1.5: MM metrics (markout adverse-selection + fill quality, bps)
  mmFillCount?: number;
  mmMarkout5sBps?: number | null;
  mmMarkout30sBps?: number | null;
  mmFillQualityBps?: number | null;
}

export interface PerfView {
  batchP50: number | null;
  batchP95: number | null;
  batchP99: number | null;
  aepEvents: number;
  queueDrops: number;
  mdOverflow: number;
  traderDepth: number;
  eventDrops: number;
  eventSeq?: number;   // §2.10 latest monotonic event sequence (watermark)
  snapshotCoalesced: number;
  // §2.10 落点 A: per-exit telemetry watermarks (five-exit liveness panel)
  telemetry?: TelemetryChannel[];
}

export interface TelemetryChannel {
  channel: string;
  seq: number;
  count: number;
  ageMs: number;
}

export interface OrderView {
  id: number;
  code: string;
  buy: boolean;
  px: number | null;
  qty: number;
  filled: number;
  t: number | null;
  tag?: number;   // 0/undefined=Unknown 1=MM 2=Hedge 3=Scanner (batch-4.3)
}

// P4 (2026-12-21): RFQ 逐笔可观测 — mirrors UiSnapshotView::UiRfqView.
// direct: 0=双边询价, 66('B')=买方向询价, 83('S')=卖方向询价 (WTSRfqInfo.direct).
// state: rfqStateName() 字符串 (Received/Queued/Sending/Quoted/Acked/Filled/...).
export interface RfqView {
  rfqKey: string;          // 唯一键 tradingDay|stdCode|rfqId — 人工命令只传它
  rfqId: string;           // 柜台询价号 (展示短码)
  stdCode: string;
  state: string;
  reason: string;
  direct: number;
  recvMs: number;          // 接收墙钟毫秒 (epoch ms)
  waitMs: number;          // 已等待 ms (终态=完成耗时)
  remainMs: number;        // 回应窗口剩余 ms — 过期后为负值
  bidLocalId: number;      // 回应 pair 本地单号 (0=未出)
  askLocalId: number;
  bidPrice: number | null;   // numOrNull — 未出单时发 0, 展示层把 <=0 视为 '-'
  askPrice: number | null;
  bidQty: number | null;
  askQty: number | null;
}

// P4: 做市义务聚合 — 后端按账本全量计算 (received=0 或无样本时
// responseRate/p50Ms/p95Ms 为 null)。
export interface RfqObligationView {
  received: number;
  answered: number;
  onTime: number;
  expired: number;
  rejected: number;
  blocked: number;
  responseRate: number | null;
  onTimeRate: number | null;   // P4.1: 按时回应率（窗口内发出 / 收到）
  warnMs?: number | null;      // rfq_warn_ms（ms）：waitMs > warnMs 判紧急；旧后端缺失时回退 2000ms
  p50Ms: number | null;
  p95Ms: number | null;
  continuousPairs: number;    // 双边在场连续报价 pair 数
  rfqActivePairs: number;     // 有活跃 RFQ 回应 pair 的 OQM 数
}

export interface Snapshot {
  type: 'snapshot';
  proto: number;
  seq: number;
  ts: number;
  sid: string;
  snapshotAgeMs?: number | null;
  // P1/§2.10: alert-webhook health injected by the middleware at forward time
  alertWebhook?: { failures: number; lastError: string };
  state: StateView;
  greeks: GreeksView;
  pnl: PnlView;
  pred?: PredView;   // batch-6.4 prediction accuracy
  risk: RiskView;
  perf: PerfView;
  expiries: ExpiryView[];
  orders: OrderView[];
  // P4: RFQ 逐笔列表 (上限 200, 活跃优先、接收时间倒序) 与做市义务聚合
  rfqs: RfqView[];
  rfqObligation: RfqObligationView;
  hedgeDeltaThreshold?: number;   // batch-5.1 hedge-panel signal threshold
  meta: { contracts: Record<string, { mult: number | null; priceTick: number | null }> };
  // P1 (audit 11-23): registry-driven params — values for global keys,
  // schema drives the panel (backend 加键 UI 零改动).
  params?: {
    values: Record<string, number>;
    schema: {
      key: string;
      min: number;
      max: number;
      perExpiry: boolean;
      expField?: string;   // per-expiry echo field on ExpiryView (targDelta/...)
    }[];
    // Batch 3 (§E): config baselines for diff badges ("base" for globals,
    // "base:expiry" for per-expiry keys) + provenance stamps.
    defaults?: Record<string, number>;
    meta?: Record<string, { v: number; ts: number; by: string }>;
  } | null;
}

export interface OrderEvent {
  type: 'order';
  eventSeq?: number;   // §2.10 monotonic event sequence (gap = dropped events)
  seq: number;
  ts: number;
  id: number;
  code: string;
  buy: boolean;
  qty: number;
  left: number;
  px: number;
  canceled: boolean;
  tag?: number;
}

export interface TradeEvent {
  type: 'trade';
  eventSeq?: number;   // §2.10 monotonic event sequence (gap = dropped events)
  seq: number;
  ts: number;
  id: number;
  code: string;
  buy: boolean;
  qty: number;
  px: number;
  tag?: number;
}

export interface RejectEvent {
  type: 'reject';
  eventSeq?: number;   // §2.10 monotonic event sequence (gap = dropped events)
  seq: number;
  ts: number;
  id: number;
  ok: false;
}

export interface AckEvent {
  type: 'ack';
  cmdSeq: number;
  ok: boolean;
  err: string;
}

export interface AlertEvent {
  type: 'alert';
  eventSeq?: number;   // §2.10 monotonic event sequence (gap = dropped events)
  seq: number;
  ts: number;
  level: number;   // 0=info 1=warn 2=error
  msg: string;
}

export interface RfqEvent {
  type: 'rfq';          // P4: RFQ 生命周期迁移 (encodeEvent, UiEventType::Rfq)
  eventSeq: number;     // §2.10 monotonic event sequence (gap = dropped events)
  seq: number;
  busSeq: number;       // §2.10 落点 A: 全局 TelemetryBus 水印 (关联用)
  ts: number;           // 墙钟毫秒
  rfqKey: string;
  rfqStatus: string;    // rfqStateName() 新状态
  code: string;         // stdCode
  msg: string;          // 迁移原因 (可空串)
}

export interface FillsMessage {
  type: 'fills';
  sid: string;
  seq: number;
  items: FillView[];
}

export interface ConnStateMessage {
  type: 'conn_state';
  status: string;
  url?: string;
}

export interface HelloMessage {
  type: 'hello';
  proto: number;
  sid: string;
  readonly: boolean;
}

export interface FillCtxView {
  theo: number | null;
  mid: number | null;
  iv: number | null;
  delta: number | null;
  gamma: number | null;
  vega: number | null;
  theta: number | null;
}

export interface FillView {
  code: string;
  buy: boolean;
  px: number;
  qty: number;
  t: number;
  tag?: number;   // OrderTag of the parent order (batch-4.3)
  ctx?: FillCtxView;   // batch-6.3 issue-time greeks (fillAttribution on)
}

export type Frame =
  | Snapshot
  | OrderEvent
  | TradeEvent
  | RejectEvent
  | AckEvent
  | RfqEvent
  | FillsMessage
  | AlertEvent
  | ConnStateMessage
  | HelloMessage
  | { type: string;[k: string]: any };
