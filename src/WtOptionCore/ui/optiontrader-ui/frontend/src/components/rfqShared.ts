// P4 (2026-12-21): RFQ 可观测/人工接管的纯展示与命令辅助 —— 由 RfqPanel、
// StatusBanner 与 vitest 共享（无 React/socket 依赖，可独立单测）。
// 状态字符串来自 OptionRfqLedger::rfqStateName()；终态集合与 C++ 的
// isRfqTerminalState() 对齐。

import type { RfqView } from '../types';

// 人工命令动词。走 CommandBus 裸 CSV（UiBridge::translateCommand 对非 '{'
// 行原样透传；JSON cmd 没有 rfqrespond/rfqignore 分支会被拒）。前端绝不传价。
export const RFQ_CMD_RESPOND = 'RFQRESPOND';
export const RFQ_CMD_IGNORE = 'RFQIGNORE';
export type RfqCommandVerb = typeof RFQ_CMD_RESPOND | typeof RFQ_CMD_IGNORE;

export function rfqCommandLine(verb: RfqCommandVerb, rfqKey: string): string {
    return `${verb},${rfqKey}`;
}

// 终态（OptionRfqLedger.h isRfqTerminalState）。
const TERMINAL = new Set([
    'Filled', 'Canceled', 'Rejected', 'Expired', 'Unsupported',
    'BlockedByRisk', 'BlockedByRateLimit', 'Overflow', 'Manual',
    'CoveredByContinuous',
]);

export function isRfqTerminal(state: string): boolean {
    return TERMINAL.has(state);
}

// 待回应：非终态且策略尚未出回应单（Received/Queued/Sending）。
// Quoted/Acked 已有回应在场/在途，不计入告警，也不提供人工按钮。
export function isRfqPending(r: Pick<RfqView, 'state'>): boolean {
    return !isRfqTerminal(r.state)
        && (r.state === 'Received' || r.state === 'Queued' || r.state === 'Sending');
}

// 紧急判定阈值（ms）：末段固定 remainMs<1000；已等待过久阈值取后端下发的 rfq_warn_ms（warnMs 字段）。
export const RFQ_URGENT_REMAIN_MS = 1000;
export const DEFAULT_RFQ_WARN_MS = 2000;

export function rfqWarnThresholdMs(warnMs?: number | null): number {
    return warnMs != null && Number.isFinite(warnMs) && warnMs >= 0 ? warnMs : DEFAULT_RFQ_WARN_MS;
}

// 紧急：待回应且 (remainMs<1000 即将超回应窗口 || waitMs>warnMs 已等待过久)。
export function isRfqUrgent(
    r: Pick<RfqView, 'state' | 'remainMs' | 'waitMs'>,
    warnMs?: number | null,
): boolean {
    return isRfqPending(r)
        && (r.remainMs < RFQ_URGENT_REMAIN_MS || r.waitMs > rfqWarnThresholdMs(warnMs));
}

// 品种（product）抽取：stdCode 形如 SHFE.cu2701C70000 / CZCE.CF607C14000 /
// CFFEX.IO2606-C-4000 — 取交易所点号后缀的字母前缀（提示音按品种节流）。
export function rfqProductOf(stdCode: string): string {
    const tail = (stdCode || '').split('.').pop() ?? '';
    const m = tail.match(/^[A-Za-z]+/);
    return m ? m[0] : tail || '?';
}

// 状态徽标配色：红色常驻=失败终态；黄=待回应/在途；绿=已回应；灰=人工/取消。
const STATE_CLASS: Record<string, string> = {
    Expired: 'bg-red-600 text-white',
    Rejected: 'bg-red-600 text-white',
    Unsupported: 'bg-red-600 text-white',
    BlockedByRisk: 'bg-red-600 text-white',
    BlockedByRateLimit: 'bg-red-600 text-white',
    Overflow: 'bg-red-600 text-white',
    Received: 'bg-yellow-400 text-gray-900',
    Queued: 'bg-yellow-400 text-gray-900',
    Sending: 'bg-yellow-400 text-gray-900',
    Quoted: 'bg-green-600 text-white',
    Acked: 'bg-green-600 text-white',
    Filled: 'bg-green-600 text-white',
    CoveredByContinuous: 'bg-green-600 text-white',
    Canceled: 'bg-gray-400 text-white',
    Manual: 'bg-gray-500 text-white',
};

export function rfqStateClass(state: string): string {
    return STATE_CLASS[state] ?? 'bg-gray-300 text-gray-700';
}

// 方向徽标：0=双边询价, 66('B')=买方向询价, 83('S')=卖方向询价。
export function rfqDirectLabel(direct: number): { text: string; cls: string } {
    if (direct === 66) return { text: '买', cls: 'text-green-700' };
    if (direct === 83) return { text: '卖', cls: 'text-red-700' };
    return { text: '双边', cls: 'text-blue-700' };
}

// 回应价量：null / 非有限 / <=0 视为未出单（backend numOrNull 未出单时发 0）。
export function rfqPxQty(px: number | null, qty: number | null): string {
    if (px == null || !Number.isFinite(px) || px <= 0) return '-';
    const q = qty != null && Number.isFinite(qty) ? qty : '-';
    return `${px}×${q}`;
}

export const rfqFmtMs = (v: number | null | undefined): string =>
    v == null ? '-' : String(Math.trunc(v));

export const rfqFmtRate = (v: number | null | undefined): string =>
    v == null ? '-' : `${(v * 100).toFixed(1)}%`;

// 命令失败展示（ack.err）：裸 CSV 的 ack 不带可关联 cmdSeq（恒 0）。
export function rfqAckErrorText(verb: RfqCommandVerb, rfqId: string, err: string): string {
    return `${verb} ${rfqId || '?'} failed — ${err || 'rejected'}`;
}

export interface RfqPendingSummary {
    count: number;      // 待回应条数
    urgent: number;     // 其中紧急条数
    products: string[]; // 待回应品种（去重排序 — 提示音按品种 5s 节流）
}

export function summarizePendingRfqs(
    rfqs: RfqView[] | null | undefined,
    warnMs?: number | null,
): RfqPendingSummary {
    const pending = (rfqs ?? []).filter(isRfqPending);
    return {
        count: pending.length,
        urgent: pending.filter(r => isRfqUrgent(r, warnMs)).length,
        products: Array.from(new Set(pending.map(r => rfqProductOf(r.stdCode)))).sort(),
    };
}
