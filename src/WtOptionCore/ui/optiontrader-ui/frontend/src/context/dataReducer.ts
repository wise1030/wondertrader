/**
 * P0-5 (framework-alignment-upgrade-plan-20261204 §2.11 UI-3): the DataContext
 * reducer extracted into a pure module — no socket/window dependency, so it
 * is unit-testable in node (vitest).  DataContext.tsx wires it to React;
 * the tests import it directly.  Behavior is unchanged from the inline
 * reducer (seq watermark, fills dedup key, day rollover, ack surfacing).
 */
import { sound } from '../services/sound';
import type { Snapshot, OrderView, FillView, AckEvent, RfqEvent } from '../types';

export interface MsgLog {
    time: string;
    type: string;
    content: string;
}

export interface DataState {
    connectionStatus: 'disconnected' | 'connecting' | 'connected';
    snapshot: Snapshot | null;
    lastSnapshotSeq: number;
    snapshotArrivalMs: number;   // local Date.now() at frame arrival — live-age base (H1)
    orders: Record<number, OrderView>;
    fills: FillView[];
    flash: Record<string, number>;   // P1 batch-2: code -> Date.now() of latest fill (cell flash)
    panicked: boolean;
    msgLogs: MsgLog[];
    lastSnapLogMs: number;      // snapshot-log throttle (design §7: no 1Hz flood)
    sid: string;
    readonly: boolean;
    // P1: middleware bridge-link diagnostic (conn_state frame from the
    // middleware — shows the middleware↔UiBridge upstream state).
    bridgeConn: string;
    // P1 batch-5.5: latest graded alert — App toasts on change.
    lastAlert: { level: number; msg: string; ms: number } | null;
    // Audit 11-22: latest FAILED command ack.  Before this the only trace of
    // a rejected order/command was a line in the tiny message log while the
    // entry form had already toasted "sent" — the operator could believe a
    // dead order was working.
    lastAckError: { msg: string; ms: number } | null;
    // §2.10/TelemetryBus: event-domain gap detection.  The bridge stamps a
    // monotonic eventSeq on every event; a jump > 1 means events were dropped
    // (FIFO overflow) — surfaced so a silent event loss is visible.
    lastEventSeq: number;
    eventGapCount: number;
}

const MAX_LOGS = 200;
const MAX_FILLS = 500;

const now = () => new Date().toLocaleTimeString('en-GB', { hour12: false });

function log(state: DataState, type: string, content: string): Partial<DataState> {
    return { msgLogs: [...state.msgLogs.slice(-(MAX_LOGS - 1)), { time: now(), type, content }] };
}

// §2.10: track the monotonic eventSeq and accumulate gaps (dropped events).
function trackEventSeq(state: DataState, eventSeq: number | undefined): Partial<DataState> {
    if (!eventSeq || eventSeq <= 0 || eventSeq <= state.lastEventSeq) return {};
    const gap = state.lastEventSeq > 0 ? eventSeq - state.lastEventSeq - 1 : 0;
    return {
        lastEventSeq: eventSeq,
        eventGapCount: state.eventGapCount + (gap > 0 ? gap : 0),
    };
}

export const initialState: DataState = {
    connectionStatus: 'disconnected',
    snapshot: null,
    lastSnapshotSeq: 0,
    snapshotArrivalMs: 0,
    orders: {},
    fills: [],
    flash: {},
    panicked: false,
    msgLogs: [],
    lastSnapLogMs: 0,
    sid: '',
    readonly: true,
    bridgeConn: 'unknown',
    lastAlert: null,
    lastAckError: null,
    lastEventSeq: 0,
    eventGapCount: 0,
};

export type Action =
    | { type: 'CONNECTION'; status: DataState['connectionStatus'] }
    | { type: 'HELLO'; sid: string; readonly: boolean }
    | { type: 'SNAPSHOT'; snap: Snapshot; arrivalMs: number }
    | { type: 'ORDER'; ev: any }
    | { type: 'TRADE'; ev: any }
    | { type: 'REJECT'; ev: any }
    | { type: 'ACK'; ev: AckEvent }
    | { type: 'FILLS'; items: FillView[] }
    | { type: 'ALERT'; level: number; msg: string; ms: number; eventSeq?: number }
    | { type: 'RFQ'; ev: RfqEvent }   // P4: RFQ 生命周期迁移
    | { type: 'CONN_STATE'; status: string };

export function reducer(state: DataState, a: Action): DataState {
    switch (a.type) {
        case 'CONNECTION':
            return { ...state, connectionStatus: a.status };
        case 'HELLO':
            return { ...state, sid: a.sid, readonly: a.readonly, ...log(state, 'hello', `sid=${a.sid} readonly=${a.readonly}`) };
        case 'SNAPSHOT': {
            const orders: Record<number, OrderView> = {};
            for (const o of a.snap.orders) orders[o.id] = o;
            // Live staleness (H1): snapshotAgeMs is injected by the middleware
            // at forward time (clock-skew-free base); components add the local
            // time elapsed since arrival via snapshotArrivalMs.
            // Log policy (design §7 — "不引入洪水"): first frame, stale (>3s)
            // or a 30s heartbeat line only; not one line per snapshot.
            const stale = (a.snap.snapshotAgeMs ?? 0) > 3000;
            const doLog = !state.snapshot || stale
                || a.arrivalMs - state.lastSnapLogMs >= 30000;
            const panicked = !!a.snap?.state?.panicked;
            if (panicked && !state.panicked) sound.panic();
            // Audit 11-22: a page left open across the daily WtRunner restart
            // used to keep yesterday's fills/flash in memory; because fill
            // times are SIM seconds, yesterday's t=36000 and today's t=36000
            // were even deduped as the same fill.  A trading-date change now
            // starts a clean fill book (orders/snapshot are authoritative and
            // replaced anyway).
            const prevTdate = state.snapshot?.state?.tdate ?? 0;
            const newTdate = a.snap?.state?.tdate ?? 0;
            const dayRolled = prevTdate > 0 && newTdate > 0 && newTdate !== prevTdate;
            return {
                ...state,
                snapshot: a.snap,
                lastSnapshotSeq: a.snap.seq,
                snapshotArrivalMs: a.arrivalMs,
                panicked,
                orders,
                ...(dayRolled ? { fills: [], flash: {} } : {}),
                lastSnapLogMs: doLog ? a.arrivalMs : state.lastSnapLogMs,
                ...(doLog ? log(state, 'snapshot',
                    `seq=${a.snap.seq} age=${a.snap.snapshotAgeMs ?? '?'}ms orders=${a.snap.orders.length}${stale ? ' STALE' : ''}`) : {}),
            };
        }
        case 'ORDER': {
            const ev = a.ev;
            // `<` (not `<=`): an event may share the seq of the last published
            // snapshot yet still be fresher than it (pushed between that
            // batch's completion and the next) — only strictly older seqs are
            // stale replay/backlog.
            if (ev.seq < state.lastSnapshotSeq) return state;
            const orders = { ...state.orders };
            const done = ev.canceled || ev.left <= 0;
            if (done) delete orders[ev.id];
            else orders[ev.id] = { id: ev.id, code: ev.code, buy: ev.buy, px: ev.px, qty: ev.qty, filled: Math.max(0, ev.qty - ev.left), t: ev.ts / 1000, tag: ev.tag };
            return { ...state, orders, ...trackEventSeq(state, ev.eventSeq) };
        }
        case 'TRADE': {
            const ev = a.ev;
            if (ev.seq < state.lastSnapshotSeq) return state;
            const fills = [...state.fills, { code: ev.code, buy: ev.buy, px: ev.px, qty: ev.qty, t: ev.ts / 1000, tag: ev.tag }];
            sound.trade();
            return { ...state, fills: fills.slice(-MAX_FILLS),
                     flash: { ...state.flash, [ev.code]: Date.now() },
                     ...trackEventSeq(state, ev.eventSeq) };
        }
        case 'REJECT': {
            // Same watermark discipline as ORDER/TRADE — a stale reject must
            // not delete a live order from the authoritative view.
            if (a.ev.seq < state.lastSnapshotSeq) return state;
            const orders = { ...state.orders };
            delete orders[a.ev.id];
            return { ...state, orders, ...log(state, 'reject', `id=${a.ev.id} (entrust failed)`), ...trackEventSeq(state, a.ev.eventSeq) };
        }
        case 'ACK':
            return {
                ...state,
                lastAckError: a.ev.ok ? state.lastAckError
                    : { msg: a.ev.err || `command ${a.ev.cmdSeq} rejected`, ms: Date.now() },
                ...log(state, a.ev.ok ? 'ack' : 'error',
                    `ack cmdSeq=${a.ev.cmdSeq} ok=${a.ev.ok}${a.ev.err ? ' err=' + a.ev.err : ''}`),
            };
        case 'FILLS': {
            // P1 fix (2026-11-19): history used to REPLACE live fills — a
            // history frame arriving right after reconnect raced with fresh
            // trade events and erased them. Merge by dedup key (t+code+px+buy).
            // Audit 11-22: qty+tag in the key — two equal-priced partial fills
            // in the same second used to collapse into one on history merge.
            const key = (f: FillView) => `${f.t}|${f.code}|${f.px}|${f.qty}|${f.buy ? 1 : 0}|${f.tag ?? 0}`;
            const seen = new Set(state.fills.map(key));
            const merged = [...state.fills];
            for (const f of a.items) {
                if (!seen.has(key(f))) merged.push(f);
            }
            merged.sort((x, y) => (x.t ?? 0) - (y.t ?? 0));
            return { ...state, fills: merged.slice(-MAX_FILLS), ...log(state, 'fills', `history merged ${a.items.length}`) };
        }
        case 'ALERT': {
            // graded: level>=2 surfaces as an error line + toast trigger
            return { ...state, lastAlert: { level: a.level, msg: a.msg, ms: a.ms },
                     ...log(state, a.level >= 2 ? 'error' : 'info', `alert[${a.level}]: ${a.msg}`),
                     ...trackEventSeq(state, a.eventSeq) };
        }
        case 'RFQ': {
            // P4: RFQ 生命周期迁移事件。与 ORDER/TRADE 同一 seq 水位线纪律 —
            // 比最近快照更旧的事件是回放积压，必须整体丢弃（连 eventSeq
            // 也不跟踪，否则陈旧域会污染 §2.10 缺口检测）。
            const ev = a.ev;
            if (ev.seq < state.lastSnapshotSeq) return state;
            // 行内即时翻转：后端已置 _needsRefresh，权威快照约 1s 内跟进；
            // 这里先改匹配行让徽标立即响应，而不是等下一帧批次。
            // 找不到 rfqKey（超出 200 条窗口等）时不虚构行，只跟踪 eventSeq。
            let snapshot = state.snapshot;
            if (snapshot && Array.isArray(snapshot.rfqs)) {
                const idx = snapshot.rfqs.findIndex(r => r.rfqKey === ev.rfqKey);
                if (idx >= 0) {
                    const rfqs = snapshot.rfqs.slice();
                    rfqs[idx] = { ...rfqs[idx], state: ev.rfqStatus || rfqs[idx].state, reason: ev.msg };
                    snapshot = { ...snapshot, rfqs };
                }
            }
            return { ...state, snapshot, ...trackEventSeq(state, ev.eventSeq) };
        }
        case 'CONN_STATE':
            return { ...state, bridgeConn: a.status };
        default:
            return state;
    }
}
