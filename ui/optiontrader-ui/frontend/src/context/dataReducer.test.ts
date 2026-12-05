/**
 * P0-5 (framework-alignment-upgrade-plan-20261204 §2.11 UI-3): pin the
 * DataContext reducer's previously-fixed bug behaviors against regression.
 * The reducer is a pure function — these tests need no DOM/network.
 */
import { describe, it, expect } from 'vitest';
import { reducer, initialState } from './dataReducer';
import type { DataState } from './dataReducer';
import type { Snapshot, FillView } from '../types';

// Minimal snapshot fixture — the reducer only reads seq/orders/state.tdate/
// state.panicked/snapshotAgeMs, so a partial cast is sufficient.
function snap(seq: number, tdate: number, orders: any[] = []): Snapshot {
    return {
        type: 'snapshot', proto: 1, seq, ts: 0, sid: 's',
        state: { tdate, panicked: false },
        orders,
    } as unknown as Snapshot;
}

function stateWith(seq: number, tdate: number): DataState {
    return reducer(initialState, { type: 'SNAPSHOT', snap: snap(seq, tdate), arrivalMs: 1000 });
}

describe('seq watermark (audit 11-22: stale events must not corrupt the view)', () => {
    it('drops ORDER/TRADE/REJECT strictly older than the last snapshot seq', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'ORDER', ev: { seq: 99, id: 1, code: 'X', buy: true, px: 10, qty: 1, left: 1, ts: 0, tag: 0 } });
        expect(Object.keys(s.orders)).toHaveLength(0);          // seq 99 < 100 -> dropped
        s = reducer(s, { type: 'ORDER', ev: { seq: 100, id: 1, code: 'X', buy: true, px: 10, qty: 1, left: 1, ts: 0, tag: 0 } });
        expect(Object.keys(s.orders)).toHaveLength(1);          // seq == last -> applied (may share seq, still fresher)
        s = reducer(s, { type: 'TRADE', ev: { seq: 99, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.fills).toHaveLength(0);                        // stale trade dropped
        s = reducer(s, { type: 'REJECT', ev: { seq: 99, id: 1 } });
        expect(Object.keys(s.orders)).toHaveLength(1);          // stale reject must not delete the live order
    });

    it('done order (left<=0 or canceled) is removed from the view', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'ORDER', ev: { seq: 101, id: 1, code: 'X', buy: true, px: 10, qty: 1, left: 1, ts: 0, tag: 0 } });
        s = reducer(s, { type: 'ORDER', ev: { seq: 102, id: 1, code: 'X', buy: true, px: 10, qty: 1, left: 0, ts: 0, tag: 0 } });
        expect(Object.keys(s.orders)).toHaveLength(0);
    });
});

describe('fills history merge (P1 fix 2026-11-19 + audit 11-22 dedup key)', () => {
    const f = (t: number, px: number, qty: number, tag = 0): FillView =>
        ({ code: 'X', buy: true, px, qty, t, tag });

    it('dedups exact repeats by t|code|px|qty|buy|tag', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'TRADE', ev: { seq: 101, code: 'X', buy: true, px: 10, qty: 2, ts: 5000, tag: 0 } });
        s = reducer(s, { type: 'FILLS', items: [f(5, 10, 2), f(5, 10, 2)] });   // history repeats the live fill
        expect(s.fills).toHaveLength(1);
    });

    it('keeps two equal-priced partial fills in the same second when qty differs', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'FILLS', items: [f(5, 10, 1), f(5, 10, 2)] });
        expect(s.fills).toHaveLength(2);                        // qty in the key — must NOT collapse
    });
});

describe('trading-date rollover (audit 11-22: sim-time fill keys collide across days)', () => {
    it('a tdate change starts a clean fill book', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'TRADE', ev: { seq: 101, code: 'X', buy: true, px: 10, qty: 1, ts: 36000, tag: 0 } });
        expect(s.fills).toHaveLength(1);
        s = reducer(s, { type: 'SNAPSHOT', snap: snap(102, 20261207), arrivalMs: 2000 });
        expect(s.fills).toHaveLength(0);                        // yesterday's fills cleared
        expect(s.lastSnapshotSeq).toBe(102);
    });
});

describe('command ack error surfacing (audit 11-22: rejected command must be visible)', () => {
    it('failed ack sets lastAckError, ok ack preserves it', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'ACK', ev: { cmdSeq: 1, ok: false, err: 'readonly' } as any });
        expect(s.lastAckError?.msg).toBe('readonly');
        s = reducer(s, { type: 'ACK', ev: { cmdSeq: 2, ok: true } as any });
        expect(s.lastAckError?.msg).toBe('readonly');           // not cleared by a later ok
    });
});

describe('event-domain gap detection (§2.10 TelemetryBus)', () => {
    it('accumulates gaps when eventSeq jumps (dropped bridge events)', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'TRADE', ev: { seq: 101, eventSeq: 1, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.eventGapCount).toBe(0);
        expect(s.lastEventSeq).toBe(1);
        s = reducer(s, { type: 'TRADE', ev: { seq: 102, eventSeq: 2, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.eventGapCount).toBe(0);   // contiguous
        // eventSeq 3 dropped (FIFO overflow) — next event is 4
        s = reducer(s, { type: 'TRADE', ev: { seq: 103, eventSeq: 4, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.eventGapCount).toBe(1);   // one event lost
        expect(s.lastEventSeq).toBe(4);
    });

    it('ignores duplicate/out-of-order eventSeq (watermark discipline)', () => {
        let s = stateWith(100, 20261204);
        s = reducer(s, { type: 'TRADE', ev: { seq: 101, eventSeq: 5, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        s = reducer(s, { type: 'TRADE', ev: { seq: 102, eventSeq: 5, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.eventGapCount).toBe(0);   // duplicate, no false gap
        expect(s.lastEventSeq).toBe(5);
    });
});
