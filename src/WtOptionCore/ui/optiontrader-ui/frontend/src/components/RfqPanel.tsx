import React, { useEffect, useMemo, useState } from 'react';
import { useData } from '../context/DataContext';
import {
  RFQ_CMD_IGNORE,
  RFQ_CMD_RESPOND,
  isRfqPending,
  rfqAckErrorText,
  rfqCommandLine,
  rfqDirectLabel,
  rfqFmtMs,
  rfqFmtRate,
  rfqPxQty,
  rfqStateClass,
  rfqWarnThresholdMs,
  summarizePendingRfqs,
} from './rfqShared';
import type { RfqView } from '../types';

interface Props {
  onNotify?: (msg: string, type: 'info' | 'error') => void;
}

// P4 (2026-12-21): RFQ 可观测与人工接管面板 —— 顶部做市义务摘要 + 逐笔表格
// + 回应/忽略人工命令。快照为权威（1Hz 全量刷新 + rfq 事件即时翻转行内
// 状态）；命令走 CommandBus 裸 CSV（RFQRESPOND,<rfqKey> / RFQIGNORE,<rfqKey>），
// 价格由策略 worker 用当前 theo/风控实时计算，前端绝不传价。
export const RfqPanel: React.FC<Props> = ({ onNotify }) => {
  const { snapshot, readonly, sendCommand, connectionStatus, lastAckError } = useData();
  const connected = connectionStatus === 'connected';
  const disabled = readonly || !connected;
  // 旧 .so 兼容：字段缺失时给空兜底，面板不崩。
  const rfqs = useMemo(() => snapshot?.rfqs ?? [], [snapshot?.rfqs]);
  const obl = snapshot?.rfqObligation ?? null;
  const warnMsVal = rfqWarnThresholdMs(obl?.warnMs);
  const pending = useMemo(() => summarizePendingRfqs(rfqs, obl?.warnMs), [rfqs, obl?.warnMs]);

  // 命令 ack 展示：裸 CSV 无 cmdSeq（恒 0）无法精确关联，按发送时间窗消费
  // 全局 lastAckError（与 App 的 command-rejected toast 同源），失败时行内
  // 红条展示 ack.err。
  const [inflight, setInflight] = useState<{ verb: 'RFQRESPOND' | 'RFQIGNORE'; rfqId: string; at: number } | null>(null);
  const [cmdErr, setCmdErr] = useState<string | null>(null);
  useEffect(() => {
    if (!lastAckError || !inflight) return;
    if (lastAckError.ms < inflight.at - 500 || lastAckError.ms > inflight.at + 10000) return;
    setCmdErr(rfqAckErrorText(inflight.verb, inflight.rfqId, lastAckError.msg));
    setInflight(null);
  }, [lastAckError, inflight]);
  useEffect(() => {
    if (!cmdErr) return;
    const t = setTimeout(() => setCmdErr(null), 8000);
    return () => clearTimeout(t);
  }, [cmdErr]);

  const send = (verb: 'RFQRESPOND' | 'RFQIGNORE', r: RfqView) => {
    const id = r.rfqId || r.rfqKey;
    if (readonly) { onNotify?.(`${verb} ${id} gated — readonly mode`, 'info'); return; }
    if (!connected) { onNotify?.(`not connected — ${verb} ${id} NOT sent`, 'error'); return; }
    // P4 人工接管二次确认：回应会立即动用策略实时定价的回应额度。
    const hint = verb === RFQ_CMD_RESPOND
      ? `Respond to RFQ ${id} (${r.stdCode})?\nThe strategy worker prices from live theo/risk — the browser never sends a price.`
      : `Ignore RFQ ${id} (${r.stdCode})?\nAuto-response stops for this rfqKey and an audit line is written.`;
    if (!window.confirm(hint)) return;
    const ok = sendCommand(rfqCommandLine(verb, r.rfqKey));
    if (!ok) { onNotify?.(`not connected — ${verb} ${id} NOT sent`, 'error'); return; }
    setInflight({ verb, rfqId: id, at: Date.now() });
    onNotify?.(`${verb} ${id} sent`, 'info');
  };

  const chip = (label: string, value: string, warn = false) => (
    <span key={label} className={`px-1.5 py-0.5 border rounded text-[10px] ${warn ? 'bg-red-50 text-red-700 border-red-300 font-bold' : 'bg-white text-gray-600 border-gray-200'}`}>
      {label} <b>{value}</b>
    </span>
  );

  return (
    <div className="h-full flex flex-col p-2 gap-1 overflow-hidden">
      {/* 做市义务摘要 */}
      <div className="flex items-center gap-1 flex-wrap shrink-0">
        <span className="text-xs font-bold text-gray-600 mr-1">RFQ 义务</span>
        {pending.count > 0 && (
          <span className={`px-1.5 py-0.5 border rounded text-[10px] font-bold ${pending.urgent > 0 ? 'bg-red-600 text-white border-red-600 animate-pulse' : 'bg-yellow-100 text-yellow-800 border-yellow-300'}`}>
            待回应 {pending.count}{pending.urgent > 0 ? ` (紧急 ${pending.urgent})` : ''}
          </span>
        )}
        {chip('收到', String(obl?.received ?? 0))}
        {chip('已回应', String(obl?.answered ?? 0))}
        {chip('按时', String(obl?.onTime ?? 0))}
        {chip('回应率', rfqFmtRate(obl?.responseRate))}
        {chip('按时率', rfqFmtRate(obl?.onTimeRate))}
        {chip('超时', String(obl?.expired ?? 0), (obl?.expired ?? 0) > 0)}
        {chip('被拒', String(obl?.rejected ?? 0), (obl?.rejected ?? 0) > 0)}
        {chip('拦截', String(obl?.blocked ?? 0), (obl?.blocked ?? 0) > 0)}
        {chip('p50', obl?.p50Ms != null ? `${Math.round(obl.p50Ms)}ms` : '-')}
        {chip('p95', obl?.p95Ms != null ? `${Math.round(obl.p95Ms)}ms` : '-')}
        {chip('连续报价', String(obl?.continuousPairs ?? 0))}
        {chip('RFQ活跃', String(obl?.rfqActivePairs ?? 0))}
        {readonly && <span className="text-[10px] text-gray-400">(readonly — 人工命令已禁用)</span>}
      </div>

      {cmdErr && (
        <div className="shrink-0 bg-red-50 border border-red-300 text-red-700 rounded px-2 py-1 text-[11px] font-bold">
          {cmdErr}
        </div>
      )}

      {/* 逐笔表格（后端上限 200 条，活跃优先、接收时间倒序） */}
      <div className="flex-1 min-h-0 overflow-y-auto bg-white border border-gray-200 rounded">
        <table className="w-full border-collapse text-[11px]">
          <thead>
            <tr className="bg-gray-200 text-gray-700">
              <th className="border border-gray-300 px-1 py-0.5 text-left">合约</th>
              <th className="border border-gray-300 px-1 py-0.5 text-left">询价号</th>
              <th className="border border-gray-300 px-1 py-0.5">方向</th>
              <th className="border border-gray-300 px-1 py-0.5">状态</th>
              <th className="border border-gray-300 px-1 py-0.5" title={`超过 rfq_warn_ms=${warnMsVal}ms 红色加粗`}>已等待ms</th>
              <th className="border border-gray-300 px-1 py-0.5">剩余ms</th>
              <th className="border border-gray-300 px-1 py-0.5">买 价×量</th>
              <th className="border border-gray-300 px-1 py-0.5">卖 价×量</th>
              <th className="border border-gray-300 px-1 py-0.5 text-left">reason</th>
              <th className="border border-gray-300 px-1 py-0.5">操作</th>
            </tr>
          </thead>
          <tbody>
            {rfqs.map(r => {
              const act = isRfqPending(r);
              const dir = rfqDirectLabel(r.direct);
              const remainHot = r.remainMs < 1000;
              return (
                <tr key={r.rfqKey} className="hover:bg-yellow-50">
                  <td className="border border-gray-200 px-1 font-mono">{r.stdCode}</td>
                  <td className="border border-gray-200 px-1 font-mono"
                    title={`${r.rfqKey}\nrecv ${new Date(r.recvMs).toLocaleTimeString('en-GB', { hour12: false })}`}>
                    {r.rfqId || (r.rfqKey.split('|').pop() ?? r.rfqKey)}
                  </td>
                  <td className={`border border-gray-200 px-1 text-center font-bold ${dir.cls}`}>{dir.text}</td>
                  <td className="border border-gray-200 px-1 text-center">
                    <span className={`px-1 rounded text-[9px] font-bold ${rfqStateClass(r.state)}`}
                      title={r.reason || r.state}>{r.state}</span>
                  </td>
                  <td className={`border border-gray-200 px-1 text-right ${r.waitMs > warnMsVal ? 'text-red-600 font-bold' : ''}`}>{rfqFmtMs(r.waitMs)}</td>
                  <td className={`border border-gray-200 px-1 text-right ${remainHot ? 'text-red-600 font-bold bg-red-50' : ''}`}>{rfqFmtMs(r.remainMs)}</td>
                  <td className="border border-gray-200 px-1 text-right" title={`bidLocalId ${r.bidLocalId || '-'}`}>{rfqPxQty(r.bidPrice, r.bidQty)}</td>
                  <td className="border border-gray-200 px-1 text-right" title={`askLocalId ${r.askLocalId || '-'}`}>{rfqPxQty(r.askPrice, r.askQty)}</td>
                  <td className="border border-gray-200 px-1 text-gray-500 max-w-[220px] truncate" title={r.reason}>{r.reason || '-'}</td>
                  <td className="border border-gray-200 px-1 text-center whitespace-nowrap">
                    {act && (
                      <>
                        <button
                          disabled={disabled}
                          title={disabled ? (readonly ? 'readonly mode — command gated' : 'not connected') : `RFQRESPOND ${r.rfqKey} — strategy real-time pricing (browser never sends a price)`}
                          className={`px-1.5 py-0.5 rounded text-[10px] mr-1 ${disabled ? 'bg-gray-200 text-gray-400 cursor-not-allowed' : 'bg-blue-600 text-white hover:bg-blue-500'}`}
                          onClick={() => send(RFQ_CMD_RESPOND, r)}>回应</button>
                        <button
                          disabled={disabled}
                          title={disabled ? (readonly ? 'readonly mode — command gated' : 'not connected') : `RFQIGNORE ${r.rfqKey} — stop auto-response, audit logged`}
                          className={`px-1.5 py-0.5 rounded text-[10px] border ${disabled ? 'bg-gray-200 text-gray-400 border-gray-300 cursor-not-allowed' : 'bg-white text-red-700 border-red-300 hover:bg-red-50'}`}
                          onClick={() => send(RFQ_CMD_IGNORE, r)}>忽略</button>
                      </>
                    )}
                  </td>
                </tr>
              );
            })}
            {rfqs.length === 0 && (
              <tr><td colSpan={10} className="text-center py-6 text-gray-400">
                {snapshot ? 'no RFQs yet (auto-response disabled or no inbound RFQ flow)' : 'waiting for snapshot…'}
              </td></tr>
            )}
          </tbody>
        </table>
      </div>
    </div>
  );
};
