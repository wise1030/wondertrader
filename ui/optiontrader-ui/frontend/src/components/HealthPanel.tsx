import React from 'react';
import { useData } from '../context/DataContext';
import { useNowMs, liveAgeMs } from '../hooks/useNow';

const fmt = (v: number | null | undefined, d = 0) => (v == null ? '-' : v.toFixed(d));

// T4.2/T6.1 (remediation): predictor display logic as pure functions — the
// explicit `state` string drives label/warn (never inferred from `ready`
// alone); exported for vitest coverage without a DOM dependency.
export function predictorLabel(pr: { type: string; state?: string; ready: boolean } | null | undefined): string {
    return pr ? `${pr.type} ${pr.state ?? (pr.ready ? 'ready' : 'warmup')}` : 'off';
}
export function predictorWarn(pr: { state?: string; ready: boolean } | null | undefined): boolean {
    return !!pr && (pr.state === 'load_error' || pr.state === 'warmup'
                 || (pr.state === undefined && !pr.ready));
}
// T6.1: DirectionPredictor calibration metrics — generic pred.* is the AtmSig
// slot; dirPred* is the actual direction model (PredView, snapshot.pred).
export function dirPredText(pred: {
    dirPredResolved?: number; dirPredHitRate?: number | null; dirPredMae?: number | null;
} | null | undefined): string {
    if (pred?.dirPredResolved == null) return '-';
    const hit = pred.dirPredHitRate == null ? '-' : `${pred.dirPredHitRate.toFixed(1)}%`;
    return `${pred.dirPredResolved} / ${hit} / ${fmt(pred.dirPredMae, 2)}`;
}

// 2026-12-12 signal audit: surface signal health (stale / fault) instead of
// silently showing a quiet signal as if it were working. Legacy snapshots
// without `ok`/`state` are treated as healthy.
export function signalSummaryText(
    sigs: { kind: 'alpha' | 'risk'; name: string; weight?: number; ok?: boolean; state?: string }[],
    kind: 'alpha' | 'risk',
): { text: string; warn: boolean } {
    const list = sigs.filter(s => s.kind === kind);
    if (list.length === 0) return { text: '-', warn: false };
    let warn = false;
    const parts = list.map(s => {
        const degraded = s.ok === false || (s.state != null && s.state !== 'ok' && s.state !== 'warmup');
        if (degraded) warn = true;
        const suffix = degraded ? `(${s.state ?? 'not-ok'})` : '';
        return kind === 'alpha'
            ? `${s.name}:${fmt(s.weight, 2)}${suffix}`
            : `${s.name}${suffix}`;
    });
    return { text: parts.join(' '), warn };
}

export const HealthPanel: React.FC = () => {
    const { snapshot, snapshotArrivalMs, connectionStatus, eventGapCount } = useData();
    const nowMs = useNowMs(1000);
    const perf = snapshot?.perf;
    const risk = snapshot?.risk;

    // Live age (audit batch B, H1) — >3s means the snapshot stream stalled.
    const age = liveAgeMs(snapshot?.snapshotAgeMs, snapshotArrivalMs, nowMs);
    const st = snapshot?.state;
    const sigs = st?.signals ?? [];
    const alphaSig = signalSummaryText(sigs, 'alpha');
    const riskSig = signalSummaryText(sigs, 'risk');
    const pr = st?.predictor;

    const Item: React.FC<{ k: string; v: React.ReactNode; warn?: boolean; title?: string }> = ({ k, v, warn, title }) => (
        <div className="flex justify-between gap-2" title={title}>
            <span className="text-gray-500">{k}</span>
            <span className={warn ? 'text-red-600 font-bold' : 'font-mono'}>{v}</span>
        </div>
    );

    return (
        <div className="grid grid-cols-4 gap-x-6 gap-y-0.5 px-3 py-1.5 bg-white border border-gray-200 rounded text-[11px]">
            {/* Step 4: active pricer / signals / predictor observability */}
            <div>
                <Item k="pricer" v={st?.pricerType ?? '-'} />
                <Item k="alpha signals" v={alphaSig.text} warn={alphaSig.warn} />
                <Item k="risk signals" v={riskSig.text} warn={riskSig.warn} />
                <Item k="predictor" v={predictorLabel(pr)} warn={predictorWarn(pr)} />
                <Item k="pred bps / conf / noise" v={pr ? `${fmt(pr.expectedBps, 2)} / ${fmt(pr.confidence, 2)} / ${fmt(pr.noiseBps, 2)}` : '-'} />
                <Item k="dirPred resolved/hit/mae" v={dirPredText(snapshot?.pred)} />
            </div>
            <div>
                <Item k="conn" v={connectionStatus} warn={connectionStatus !== 'connected'} />
                <Item k="snapshot age" v={age != null ? `${age}ms` : '-'} warn={age != null && age > 3000} />
                <Item k="batch p50/p95/p99 µs" v={`${fmt(perf?.batchP50)} / ${fmt(perf?.batchP95)} / ${fmt(perf?.batchP99)}`} />
                <Item k="aep events" v={fmt(perf?.aepEvents)} />
            </div>
            <div>
                <Item k="queue drops" v={fmt(perf?.queueDrops)} warn={!!perf && perf.queueDrops > 0} />
                <Item k="md overflow / trader depth" v={`${fmt(perf?.mdOverflow)} / ${fmt(perf?.traderDepth)}`} warn={!!perf && perf.mdOverflow > 0} />
                <Item k="ui event drops" v={fmt(perf?.eventDrops)} warn={!!perf && perf.eventDrops > 0} />
                <Item k="ui coalesced" v={fmt(perf?.snapshotCoalesced)} warn={!!perf && perf.snapshotCoalesced > 10} />
            </div>
            <div>
                <Item k="TPS" v={`${risk?.tps ?? '-'}/${risk?.tpsMax ?? '-'}`} />
                <Item k="orders/fills/cxl/rej" v={`${risk?.ordersSent ?? '-'}/${risk?.fills ?? '-'}/${risk?.cancels ?? '-'}/${risk?.rejects ?? '-'}`} />
                <Item k="fillRatio / cancelRatio" v={`${fmt(risk?.fillRatio, 3)} / ${fmt(risk?.cancelRatio, 3)}`} />
                {/* P1/UI-1: severity (C6) + PositionGuard health (§7-2) + journal reconcile (P0-3) */}
                <Item k="risk severity" v={fmt(risk?.severity, 2)} warn={!!risk && (risk.severity ?? 0) >= 1} />
                <Item k="guard notOK/total" v={`${risk?.guardNotOk ?? '-'}/${risk?.guardTotal ?? '-'}`} warn={!!risk && (risk.guardNotOk ?? 0) > 0} />
                <Item k="pnl seed pending/timedOut" v={`${risk?.riskSeedPending ?? 0}/${risk?.riskSeedTimedOut ?? 0}`} warn={!!risk && ((risk.riskSeedTimedOut ?? 0) > 0 || (risk.riskSeedPending ?? 0) > 0)} />
                <Item k="oqm stuck/pending" v={`${risk?.oqmCancelStuck ?? 0}/${risk?.oqmCancelPending ?? 0}${(risk?.oqmStuckMaxSec ?? 0) > 0 ? ` (${fmt(risk?.oqmStuckMaxSec)}s)` : ''}`}
                    warn={!!risk && (risk.oqmCancelStuck ?? 0) > 0}
                    title={risk?.oqmStuckCodes ? `frozen contracts: ${risk.oqmStuckCodes}` : undefined} />
                <Item k="reconcile unknownLive" v={fmt(risk?.reconcile?.unknownLive)} warn={!!risk && (risk.reconcile?.unknownLive ?? 0) > 0} />
                {/* T5.5 (remediation): suspect checkpoint PnL contracts */}
                <Item k="pnl unreconciled" v={risk?.reconcile?.pnlUnreconciled != null
                    ? `${risk.reconcile.pnlUnreconciled}${(risk.reconcile.downtimeSuspect ?? 0) > 0 ? ` (downtime:${risk.reconcile.downtimeSuspect})` : ''}`
                    : '-'} warn={!!risk && (risk.reconcile?.pnlUnreconciled ?? 0) > 0} />
                {/* P1/§2.10: alert webhook health (broken external monitor is visible) */}
                <Item k="alert webhook fails" v={fmt(snapshot?.alertWebhook?.failures)} warn={!!snapshot && (snapshot.alertWebhook?.failures ?? 0) > 0} />
                {/* §2.10: event-domain gap detection (dropped bridge events) */}
                <Item k="event gaps (dropped)" v={fmt(eventGapCount)} warn={eventGapCount > 0} />
                {/* §1.3: risk-source registry — worst source line (aggregate
                    severity is already shown above; this names the culprit). */}
                {(risk?.riskSources ?? [])
                    .filter((s) => s.severity > 0)
                    .slice(0, 2)
                    .map((s) => (
                        <Item key={s.name} k={`risk src ${s.name}`}
                              v={`${s.severity.toFixed(2)} · ${s.line || '-'}`}
                              warn={s.severity >= 1} />
                    ))}
                {/* §2.10 落点 A: five-exit telemetry watermarks — a channel whose
                    age keeps growing while others advance is the stuck one. */}
                {(perf?.telemetry ?? []).map((ch) => (
                    <Item key={ch.channel} k={`telemetry ${ch.channel}`}
                          v={`#${ch.seq} · ${(ch.ageMs / 1000).toFixed(0)}s ago`}
                          warn={ch.ageMs > 120000} />
                ))}
            </div>
        </div>
    );
};
