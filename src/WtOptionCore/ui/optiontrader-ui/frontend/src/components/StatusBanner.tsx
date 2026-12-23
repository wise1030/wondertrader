import React, { useEffect, useMemo } from 'react';
import { useData } from '../context/DataContext';
import { sound } from '../services/sound';
import { summarizePendingRfqs } from './rfqShared';

const STATE_COLORS: Record<string, string> = {
    Normal: 'bg-green-600',
    Recovering: 'bg-yellow-500',
    Panic: 'bg-red-600',
    SessionStopped: 'bg-gray-500',
    Disabled: 'bg-gray-400',
    GetFlat: 'bg-orange-500',   // close-flatten mode — distinct from Disabled grey
};

const Lamp: React.FC<{ label: string; on: boolean; okColor?: string }> = ({ label, on, okColor = 'bg-green-500' }) => (
    <span className="flex items-center gap-1">
        <span className={`w-2.5 h-2.5 rounded-full ${on ? okColor : 'bg-gray-300'}`} />
        <span className="text-[10px] text-gray-200">{label}</span>
    </span>
);

export const StatusBanner: React.FC<{ onRfqClick?: () => void }> = ({ onRfqClick }) => {
    const { snapshot, connectionStatus } = useData();
    // Live age (audit batch B, H1): recompute every second instead of showing
    // the static per-frame snapshotAgeMs — a stalled upstream must turn the
    // banner red, not freeze on the last healthy value.
    const st = snapshot?.state;
    const trading = st?.trading ?? '-';
    const color = STATE_COLORS[trading] ?? 'bg-gray-600';

    // P4 (2026-12-21): RFQ 待回应告警灯 — 无待办绿色 / 有待办黄色 /
    // 任一待回应 remainMs<1000 或 waitMs>rfq_warn_ms 红色。快照流（约 1Hz）驱动
    // 提示音 re-arm；sound.rfq 内部按品种 5s 节流，隐藏 tab 静音。
    const warnMs = snapshot?.rfqObligation?.warnMs;
    const pending = useMemo(() => summarizePendingRfqs(snapshot?.rfqs, warnMs), [snapshot?.rfqs, warnMs]);
    useEffect(() => {
        if (pending.count === 0) return;
        pending.products.forEach(p => sound.rfq(p));
    }, [snapshot, pending]);

    const connColor = connectionStatus === 'connected' ? 'bg-green-500'
        : connectionStatus === 'connecting' ? 'bg-yellow-500' : 'bg-red-500';

    return (
        <div className={`${color} text-white px-3 py-1.5 flex items-center gap-4 rounded`}>
            <div className="flex items-center gap-2">
                <span className={`w-2.5 h-2.5 rounded-full ${connColor}`} />
                <span className="font-bold text-sm tracking-wide">{trading}</span>
                {st?.reason ? <span className="text-[10px] opacity-80">({st.reason})</span> : null}
            </div>
            <Lamp label="channel" on={!!st?.channelReady} okColor="bg-green-300" />
            <Lamp label="underlying" on={!!st?.underlyingReady} okColor="bg-green-300" />
            {pending.count === 0 ? (
                <span className="flex items-center gap-1" title="RFQ: none pending">
                    <span className="w-2.5 h-2.5 rounded-full bg-green-300" />
                    <span className="text-[10px] text-gray-200">RFQ 待回应: 0</span>
                </span>
            ) : (
                <button
                    onClick={onRfqClick}
                    title={`${pending.count} RFQ(s) awaiting response${pending.urgent > 0 ? ` (${pending.urgent} urgent)` : ''} — click to open the RFQ panel`}
                    className={`flex items-center gap-1 px-1.5 py-0.5 rounded text-[10px] font-bold ${pending.urgent > 0 ? 'bg-red-600 text-white animate-pulse' : 'bg-yellow-400 text-gray-900'}`}>
                    <span className={`w-2 h-2 rounded-full ${pending.urgent > 0 ? 'bg-white' : 'bg-gray-900'}`} />
                    RFQ 待回应: {pending.count}{pending.urgent > 0 ? ` ⚠${pending.urgent}` : ''}
                </button>
            )}
            {st?.panicked ? <span className="text-xs font-bold bg-black/30 px-1.5 rounded">PANICKED</span> : null}
            <span className="text-[10px] opacity-80">tdate {st?.tdate ?? '-'}</span>
            {snapshot?.risk.sessionStopInSec != null && (
                <span className="text-[10px] bg-black/25 px-1.5 rounded">
                    session stop in {Math.floor(snapshot.risk.sessionStopInSec / 60)}:
                    {String(snapshot.risk.sessionStopInSec % 60).padStart(2, '0')}
                </span>
            )}
            {/* P1 UI redesign: conn/age moved to the bottom StatusFooter
                (one compact status line) — this banner keeps only the
                trading state and alert information. */}
            <span className="ml-auto text-[10px] opacity-80">
                {snapshot?.sid ?? ''}
            </span>
        </div>
    );
};
