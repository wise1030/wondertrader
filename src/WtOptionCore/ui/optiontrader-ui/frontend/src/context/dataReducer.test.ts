/**
 * P0-5 (framework-alignment-upgrade-plan-20261204 §2.11 UI-3): pin the
 * DataContext reducer's previously-fixed bug behaviors against regression.
 * The reducer is a pure function — these tests need no DOM/network.
 */
import { describe, it, expect } from 'vitest';
import { reducer, initialState } from './dataReducer';
import type { DataState } from './dataReducer';
import type { Snapshot, FillView, RfqEvent, RfqObligationView, RfqView } from '../types';

// Minimal snapshot fixture — the reducer only reads seq/orders/state.tdate/
// state.panicked/snapshotAgeMs (+ rfqs/rfqObligation for the P4 tests), so a
// partial cast is sufficient.
function snap(seq: number, tdate: number, orders: any[] = [], extra: Partial<Snapshot> = {}): Snapshot {
    return {
        type: 'snapshot', proto: 1, seq, ts: 0, sid: 's',
        state: { tdate, panicked: false },
        orders,
        ...extra,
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

describe('P4: RFQ snapshot fields + rfq event reduction', () => {
    const RFQ_ROW = (key: string, state: string, over: Partial<RfqView> = {}): RfqView => ({
        rfqKey: key, rfqId: key.split('|').pop() ?? key, stdCode: 'SHFE.cu2701C70000',
        state, reason: '', direct: 0, recvMs: 1000, waitMs: 100, remainMs: 4900,
        bidLocalId: 0, askLocalId: 0, bidPrice: null, askPrice: null,
        bidQty: null, askQty: null,
        ...over,
    });
    const OBL: RfqObligationView = {
        received: 3, answered: 2, onTime: 2, expired: 0, rejected: 1, blocked: 0,
        responseRate: 2 / 3, onTimeRate: 0.5, p50Ms: 120, p95Ms: 350, continuousPairs: 4, rfqActivePairs: 1,
    };
    const rfqEv = (seq: number, eventSeq: number, key: string, status: string, msg = ''): { type: 'RFQ'; ev: RfqEvent } =>
        ({ type: 'RFQ', ev: { type: 'rfq', seq, eventSeq, busSeq: eventSeq, ts: 5, rfqKey: key, rfqStatus: status, code: 'SHFE.cu2701C70000', msg } });

    it('SNAPSHOT carries rfqs and rfqObligation through to state', () => {
        const s = reducer(initialState, {
            type: 'SNAPSHOT',
            snap: snap(100, 20261221, [], {
                rfqs: [RFQ_ROW('K1', 'Queued'), RFQ_ROW('K2', 'Filled')],
                rfqObligation: OBL,
            }),
            arrivalMs: 1000,
        });
        expect(s.snapshot?.rfqs).toHaveLength(2);
        expect(s.snapshot?.rfqObligation.received).toBe(3);
        expect(s.snapshot?.rfqObligation.responseRate).toBeCloseTo(2 / 3);
        expect(s.snapshot?.rfqObligation.p50Ms).toBe(120);
        expect(s.snapshot?.rfqObligation.p95Ms).toBe(350);
        expect(s.snapshot?.rfqObligation.continuousPairs).toBe(4);
        expect(s.snapshot?.rfqObligation.rfqActivePairs).toBe(1);
    });

    it('RFQ event updates the matching row state/reason in place (immutable)', () => {
        let s = reducer(initialState, {
            type: 'SNAPSHOT',
            snap: snap(100, 20261221, [], {
                rfqs: [RFQ_ROW('K1', 'Queued'), RFQ_ROW('K2', 'Quoted')],
                rfqObligation: OBL,
            }),
            arrivalMs: 1000,
        });
        const before = s.snapshot!;
        s = reducer(s, rfqEv(101, 11, 'K1', 'Sending', 'manual RFQRESPOND prioritized'));
        expect(s.snapshot?.rfqs[0].state).toBe('Sending');
        expect(s.snapshot?.rfqs[0].reason).toBe('manual RFQRESPOND prioritized');
        expect(s.snapshot?.rfqs[1]).toBe(before.rfqs[1]);   // untouched row keeps identity
        expect(s.snapshot?.rfqs).not.toBe(before.rfqs);     // row array replaced, not mutated
        expect(before.rfqs[0].state).toBe('Queued');        // original snapshot object unmutated
        expect(s.lastEventSeq).toBe(11);
    });

    it('RFQ event for an unknown rfqKey still tracks eventSeq without touching rows', () => {
        let s = stateWith(100, 20261221);
        s = reducer(s, rfqEv(101, 21, 'NOPE', 'Expired'));
        expect(s.lastEventSeq).toBe(21);
        expect(s.eventGapCount).toBe(0);
    });

    it('stale RFQ event (seq older than the snapshot watermark) is dropped entirely', () => {
        let s = stateWith(100, 20261221);
        const before = s;
        s = reducer(s, rfqEv(99, 31, 'K1', 'Expired'));
        expect(s).toBe(before);            // same identity — not even eventSeq tracked (ORDER/TRADE discipline)
        expect(s.lastEventSeq).toBe(0);
    });

    it('RFQ eventSeq participates in gap detection across event types (no regression)', () => {
        let s = stateWith(100, 20261221);
        s = reducer(s, { type: 'TRADE', ev: { seq: 101, eventSeq: 40, code: 'X', buy: true, px: 10, qty: 1, ts: 0, tag: 0 } });
        expect(s.lastEventSeq).toBe(40);
        // rfq event 41 dropped (FIFO overflow); next is 42 -> exactly one gap
        s = reducer(s, rfqEv(102, 42, 'K1', 'Expired'));
        expect(s.eventGapCount).toBe(1);
        expect(s.lastEventSeq).toBe(42);
        // duplicate eventSeq must not raise a false gap
        s = reducer(s, rfqEv(103, 42, 'K1', 'Expired'));
        expect(s.eventGapCount).toBe(1);
    });
});
