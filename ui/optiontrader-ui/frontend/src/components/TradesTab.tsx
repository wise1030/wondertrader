import React, { useEffect, useMemo, useState } from 'react';
import { useData } from '../context/DataContext';
import { OrdersTable } from './OrdersTable';

// P1 batch-4.3: order-source attribution.  0/undefined=Unknown 1=MM 2=Hedge 3=Scanner.
const TAG_LABEL = ['?', 'MM', 'H', 'SC'] as const;
const TAG_CLASS = [
  'bg-gray-100 text-gray-500 border-gray-200',
  'bg-blue-50 text-blue-700 border-blue-200',
  'bg-amber-50 text-amber-700 border-amber-200',
  'bg-purple-50 text-purple-700 border-purple-200',
] as const;

export const tagLabel = (t?: number) => TAG_LABEL[(t ?? 0) & 3];
export const tagClass = (t?: number) => TAG_CLASS[(t ?? 0) & 3];

export const TradesTab: React.FC<{
  onNotify?: (msg: string, type: 'info' | 'error') => void;
}> = ({ onNotify }) => {
  const { fills, snapshot } = useData();
  // Audit 11-22: the tag filter used to reset on every remount (tab switch).
  // Session-scoped persistence keeps the operator's view stable.
  const [tagFilter, setTagFilter] = useState<number>(() => {
    const v = Number(sessionStorage.getItem('opt_tagFilter'));
    return Number.isFinite(v) ? v : -1;
  });   // -1 = all
  useEffect(() => {
    try { sessionStorage.setItem('opt_tagFilter', String(tagFilter)); } catch { /* private mode */ }
  }, [tagFilter]);
  const recent = useMemo(
    // 2026-12-09: chronological order (oldest first) — operator asked for
    // 按时间顺序; the reducer appends in arrival order so this is a plain
    // tail-slice, no reverse.
    () => fills.filter(f => tagFilter < 0 || (f.tag ?? 0) === tagFilter).slice(-500),
    [fills, tagFilter]);

  // Per-source summary chips from the snapshot risk buckets.
  const fillsByTag = snapshot?.risk?.fillsByTag;
  const liveByTag = snapshot?.risk?.liveByTag;
  const chip = (tag: number, label: string) => (
    <button key={tag} onClick={() => setTagFilter(tagFilter === tag ? -1 : tag)}
      className={`px-1.5 py-0.5 border rounded text-[10px] font-bold ${tagFilter === tag ? tagClass(tag) : 'bg-white text-gray-400 border-gray-200'}`}
      title={`filter: ${label}`}>
      {label} <span className="font-normal">F{fillsByTag?.[tag] ?? 0}/L{liveByTag?.[tag] ?? 0}</span>
    </button>
  );

  return (
    // 2026-12-09: left-right layout — live orders LEFT, recent fills RIGHT.
    // Both cards fill the tab body and scroll internally.
    <div className="h-full grid grid-cols-1 lg:grid-cols-2 gap-2 p-2 overflow-hidden">
      <div className="bg-white border border-gray-200 rounded p-2 flex flex-col overflow-hidden min-h-0">
        <OrdersTable onNotify={onNotify} />
      </div>
      <div className="bg-white border border-gray-200 rounded p-2 flex flex-col overflow-hidden min-h-0">
        <div className="flex items-center gap-1 mb-1 flex-wrap shrink-0">
          <span className="text-xs font-bold text-gray-600 mr-1">Recent fills (oldest first, max 500)</span>
          {chip(1, 'MM')}{chip(2, 'Hedge')}{chip(3, 'Scanner')}{chip(0, 'Unknown')}
          {tagFilter >= 0 && <button onClick={() => setTagFilter(-1)}
            className="px-1.5 py-0.5 border rounded text-[10px] text-gray-500 border-gray-300">clear</button>}
        </div>
        {/* 2026-12-09: one fill PER ROW (row list, scrollable down) — the
            chip grid wasted vertical space and truncated at one line. */}
        <div className="flex-1 min-h-0 overflow-y-auto">
          {recent.map((f, i) => (
            <div key={i} className={`flex items-center gap-2 px-1.5 py-0.5 text-[10px] border-b border-gray-100 ${f.buy ? 'bg-green-50' : 'bg-red-50'}`}>
              <span className="text-gray-400 font-mono shrink-0">{new Date(f.t * 1000).toTimeString().slice(0, 8)}</span>
              <span className="font-mono truncate">{f.code}</span>
              <span className={`px-0.5 border rounded text-[9px] shrink-0 ${tagClass(f.tag)}`}>{tagLabel(f.tag)}</span>
              <span className={`font-bold shrink-0 ${f.buy ? 'text-green-700' : 'text-red-700'}`}>{f.buy ? 'B' : 'S'}</span>
              <span className="ml-auto font-mono">{f.qty}@{f.px}</span>
            </div>
          ))}
          {recent.length === 0 && <div className="text-gray-400 text-[11px] py-2">{tagFilter >= 0 ? 'no fills for this source' : 'no fills yet'}</div>}
        </div>
      </div>
    </div>
  );
};
