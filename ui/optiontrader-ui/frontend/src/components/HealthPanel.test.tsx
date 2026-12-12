/**
 * T6.3 (remediation): HealthPanel display-logic tests —
 *  1. predictor `state` string drives the label (load_error / warmup / ready
 *     are distinguishable; never inferred from `ready` alone when state exists).
 *  2. warning semantics: load_error/warmup warn; ready does not; legacy
 *     snapshots (no state field) fall back to the ready/warmup inference.
 *  3. DirectionPredictor calibration metrics (dirPred resolved/hit/mae)
 *     render from snapshot.pred — the pre-T6.1 UI never showed dirPredMae.
 *  Pure functions from HealthPanel.tsx — no DOM dependency (T6.3 allows
 *  "关键组件渲染测试或类型测试").
 */
import { describe, it, expect, vi } from 'vitest';
import { predictorLabel, predictorWarn, dirPredText, signalSummaryText } from './HealthPanel';

// HealthPanel.tsx pulls the real DataContext (which constructs a WebSocket
// service at module load and needs `window`) — mock it away; the pure
// display functions under test don't need it.
vi.mock('../context/DataContext', () => ({ useData: () => ({}) }));

describe('predictorLabel (T4.2 explicit state)', () => {
    it('uses the backend state string when present', () => {
        expect(predictorLabel({ type: 'linear_model', state: 'load_error', ready: false }))
            .toBe('linear_model load_error');
        expect(predictorLabel({ type: 'ema_slope', state: 'ready', ready: true }))
            .toBe('ema_slope ready');
        expect(predictorLabel({ type: 'ema_slope', state: 'warmup', ready: false }))
            .toBe('ema_slope warmup');
        expect(predictorLabel({ type: 'ema_slope', state: 'off', ready: false }))
            .toBe('ema_slope off');
    });

    it('legacy snapshot (no state field) falls back to ready/warmup inference', () => {
        expect(predictorLabel({ type: 'ema_slope', ready: true })).toBe('ema_slope ready');
        expect(predictorLabel({ type: 'ema_slope', ready: false })).toBe('ema_slope warmup');
    });

    it('no predictor renders off', () => {
        expect(predictorLabel(null)).toBe('off');
        expect(predictorLabel(undefined)).toBe('off');
    });
});

describe('predictorWarn', () => {
    it('warns on load_error and warmup, not on ready/off', () => {
        expect(predictorWarn({ state: 'load_error', ready: false })).toBe(true);
        expect(predictorWarn({ state: 'warmup', ready: false })).toBe(true);
        expect(predictorWarn({ state: 'ready', ready: true })).toBe(false);
        expect(predictorWarn({ state: 'off', ready: false })).toBe(false);
    });

    it('legacy snapshot warns on !ready (pre-T4.2 behavior preserved)', () => {
        expect(predictorWarn({ ready: false })).toBe(true);
        expect(predictorWarn({ ready: true })).toBe(false);
    });

    it('no predictor never warns', () => {
        expect(predictorWarn(null)).toBe(false);
    });
});

describe('dirPredText (T6.1: dirPredMae finally visible)', () => {
    it('renders resolved / hit% / mae from PredView', () => {
        expect(dirPredText({ dirPredResolved: 34, dirPredHitRate: 71.4, dirPredMae: 2.5 }))
            .toBe('34 / 71.4% / 2.50');
        expect(dirPredText({ dirPredResolved: 1, dirPredHitRate: 0, dirPredMae: 0 }))
            .toBe('1 / 0.0% / 0.00');
    });

    it('null metrics render dashes, not NaN', () => {
        expect(dirPredText({ dirPredResolved: 3, dirPredHitRate: null, dirPredMae: null }))
            .toBe('3 / - / -');
    });

    it('missing dirPred block (old .so) renders dash without crash', () => {
        expect(dirPredText(undefined)).toBe('-');
        expect(dirPredText({})).toBe('-');
    });
});

describe('signalSummaryText (2026-12-12 signal health gate)', () => {
    it('renders healthy alpha/risk signals without warning', () => {
        const sigs = [
            { kind: 'alpha' as const, name: 'VegaFlow', weight: 0.35, ok: true, state: 'ok' },
            { kind: 'risk' as const, name: 'Toxicity', ok: true, state: 'ok' },
        ];
        expect(signalSummaryText(sigs, 'alpha')).toEqual({ text: 'VegaFlow:0.35', warn: false });
        expect(signalSummaryText(sigs, 'risk')).toEqual({ text: 'Toxicity', warn: false });
    });

    it('marks stale and fault signals with state suffix and warns', () => {
        const sigs = [
            { kind: 'alpha' as const, name: 'VegaFlow', weight: 0.35, ok: true, state: 'stale' },
            { kind: 'alpha' as const, name: 'AtmSig', weight: 0.15, ok: false, state: 'fault' },
        ];
        expect(signalSummaryText(sigs, 'alpha')).toEqual({
            text: 'VegaFlow:0.35(stale) AtmSig:0.15(fault)',
            warn: true,
        });
    });

    it('legacy snapshots without health fields stay quiet; empty renders dash', () => {
        expect(signalSummaryText([{ kind: 'alpha', name: 'RollEma', weight: 0.05 }], 'alpha'))
            .toEqual({ text: 'RollEma:0.05', warn: false });
        expect(signalSummaryText([], 'risk')).toEqual({ text: '-', warn: false });
    });
});
