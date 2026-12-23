/**
 * P4 (2026-12-21): RFQ 前端可观测/人工接管测试 —
 *  1. rfqShared 纯辅助（终态集合 / 待回应 / 紧急度 / 品种抽取 / 徽标配色 /
 *     方向 / 价量 / 命令行 / 待回应聚合）。
 *  2. sound.rfq 提示音：按品种 5s 节流、隐藏 tab 静音、无 AudioContext
 *     绝不抛异常（浏览器自动播放限制兜底）。
 *  3. RfqPanel 渲染（react-dom/server 静态渲染，DataContext mock 与
 *     HealthPanel.test.tsx 同法）：义务摘要、状态徽标配色、remainMs<1000
 *     红色高亮、操作按钮显隐与 readonly 禁用、完整 rfqKey 走 title。
 */
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { renderToStaticMarkup } from 'react-dom/server';
import React from 'react';
import {
    RFQ_CMD_IGNORE,
    RFQ_CMD_RESPOND,
    isRfqPending,
    isRfqTerminal,
    isRfqUrgent,
    rfqAckErrorText,
    rfqCommandLine,
    rfqDirectLabel,
    rfqFmtMs,
    rfqFmtRate,
    rfqPxQty,
    rfqProductOf,
    rfqStateClass,
    summarizePendingRfqs,
} from './rfqShared';
import { RfqPanel } from './RfqPanel';
import { sound } from '../services/sound';
import type { RfqObligationView, RfqView } from '../types';

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

const ROW = (over: Partial<RfqView>): RfqView => ({
    rfqKey: '20261221|SHFE.cu2701C70000|RFQ-9',
    rfqId: 'RFQ-9',
    stdCode: 'SHFE.cu2701C70000',
    state: 'Queued',
    reason: '',
    direct: 0,
    recvMs: 1766294400000,
    waitMs: 300,
    remainMs: 4700,
    bidLocalId: 0,
    askLocalId: 0,
    bidPrice: null,
    askPrice: null,
    bidQty: null,
    askQty: null,
    ...over,
});

const OBL: RfqObligationView = {
    received: 4, answered: 3, onTime: 2, expired: 1, rejected: 1, blocked: 1,
    responseRate: 0.5, onTimeRate: 0.4, p50Ms: 120.4, p95Ms: 350.9, continuousPairs: 5, rfqActivePairs: 2,
};

// ---------------------------------------------------------------------------
// rfqShared pure helpers
// ---------------------------------------------------------------------------

describe('rfqShared terminal/pending/urgent sets (mirror OptionRfqLedger.h)', () => {
    it('terminal set covers the C++ enum terminal states', () => {
        for (const st of ['Filled', 'Canceled', 'Rejected', 'Expired', 'Unsupported',
            'BlockedByRisk', 'BlockedByRateLimit', 'Overflow', 'Manual', 'CoveredByContinuous'])
            expect(isRfqTerminal(st)).toBe(true);
        for (const st of ['Received', 'Queued', 'Sending', 'Quoted', 'Acked'])
            expect(isRfqTerminal(st)).toBe(false);
        expect(isRfqTerminal('Unknown')).toBe(false);   // future state must not crash
    });

    it('pending = non-terminal Received/Queued/Sending only', () => {
        expect(isRfqPending({ state: 'Received' })).toBe(true);
        expect(isRfqPending({ state: 'Queued' })).toBe(true);
        expect(isRfqPending({ state: 'Sending' })).toBe(true);
        expect(isRfqPending({ state: 'Quoted' })).toBe(false);    // already answered
        expect(isRfqPending({ state: 'Acked' })).toBe(false);
        expect(isRfqPending({ state: 'Expired' })).toBe(false);   // terminal
    });

    it('urgent = pending AND (remainMs<1000 OR waitMs>2000)', () => {
        expect(isRfqUrgent({ state: 'Queued', remainMs: 900, waitMs: 100 })).toBe(true);
        expect(isRfqUrgent({ state: 'Queued', remainMs: 4900, waitMs: 2100 })).toBe(true);
        expect(isRfqUrgent({ state: 'Queued', remainMs: 4900, waitMs: 100 })).toBe(false);
        expect(isRfqUrgent({ state: 'Expired', remainMs: -1, waitMs: 9999 })).toBe(false);  // terminal never urgent
        // rfq_warn_ms（warnMs 参数）接线：自定义阈值生效，null 回退 2000，末段 remainMs<1000 恒紧急
        expect(isRfqUrgent({ state: 'Queued', remainMs: 4900, waitMs: 1500 }, 3000)).toBe(false);
        expect(isRfqUrgent({ state: 'Queued', remainMs: 4900, waitMs: 3100 }, 3000)).toBe(true);
        expect(isRfqUrgent({ state: 'Queued', remainMs: 900, waitMs: 0 }, 99999)).toBe(true);
        expect(isRfqUrgent({ state: 'Queued', remainMs: 4900, waitMs: 2100 }, null)).toBe(true);
    });
});

describe('rfqShared display helpers', () => {
    it('rfqProductOf extracts the product prefix from stdCode', () => {
        expect(rfqProductOf('SHFE.cu2701C70000')).toBe('cu');
        expect(rfqProductOf('CZCE.CF607C14000')).toBe('CF');
        expect(rfqProductOf('CFFEX.IO2606-C-4000')).toBe('IO');
        expect(rfqProductOf('')).toBe('?');
    });

    it('rfqStateClass maps the badge palette (red terminal / yellow pending / green answered / grey manual)', () => {
        expect(rfqStateClass('Expired')).toBe('bg-red-600 text-white');
        expect(rfqStateClass('BlockedByRateLimit')).toBe('bg-red-600 text-white');
        expect(rfqStateClass('Queued')).toBe('bg-yellow-400 text-gray-900');
        expect(rfqStateClass('Sending')).toBe('bg-yellow-400 text-gray-900');
        expect(rfqStateClass('Acked')).toBe('bg-green-600 text-white');
        expect(rfqStateClass('CoveredByContinuous')).toBe('bg-green-600 text-white');
        expect(isRfqPending({ state: 'CoveredByContinuous' })).toBe(false);
        expect(rfqStateClass('Manual')).toBe('bg-gray-500 text-white');
        expect(rfqStateClass('SomethingNew')).toBe('bg-gray-300 text-gray-700');   // fallback
    });

    it('rfqDirectLabel maps 0=bilateral 66=buy 83=sell', () => {
        expect(rfqDirectLabel(0).text).toBe('双边');
        expect(rfqDirectLabel(66).text).toBe('买');
        expect(rfqDirectLabel(83).text).toBe('卖');
    });

    it('rfqPxQty treats null/NaN/<=0 as not-yet-quoted', () => {
        expect(rfqPxQty(null, null)).toBe('-');
        expect(rfqPxQty(0, 2)).toBe('-');
        expect(rfqPxQty(Number.NaN, 2)).toBe('-');
        expect(rfqPxQty(12.5, 2)).toBe('12.5×2');
        expect(rfqPxQty(12.5, null)).toBe('12.5×-');
    });

    it('rfqFmtMs truncates (negative overdue remainMs stays visible)', () => {
        expect(rfqFmtMs(null)).toBe('-');
        expect(rfqFmtMs(800.7)).toBe('800');
        expect(rfqFmtMs(-120)).toBe('-120');
    });

    it('rfqFmtRate renders a ratio as %, null as dash', () => {
        expect(rfqFmtRate(null)).toBe('-');
        expect(rfqFmtRate(2 / 3)).toBe('66.7%');
    });

    it('rfqCommandLine is bare CSV — the ONLY wire format UiBridge passes through (never a browser price)', () => {
        expect(rfqCommandLine(RFQ_CMD_RESPOND, '20261221|SHFE.cu2701C70000|RFQ-1'))
            .toBe('RFQRESPOND,20261221|SHFE.cu2701C70000|RFQ-1');
        expect(rfqCommandLine(RFQ_CMD_IGNORE, 'K2')).toBe('RFQIGNORE,K2');
    });

    it('rfqAckErrorText surfaces ack.err', () => {
        expect(rfqAckErrorText(RFQ_CMD_RESPOND, 'RFQ-1', 'rfq expired'))
            .toBe('RFQRESPOND RFQ-1 failed — rfq expired');
        expect(rfqAckErrorText(RFQ_CMD_IGNORE, '', '')).toBe('RFQIGNORE ? failed — rejected');
    });

    it('summarizePendingRfqs counts, flags urgent and dedups/sorts products', () => {
        const rows = [
            ROW({ rfqKey: 'A', state: 'Queued', remainMs: 900 }),                       // urgent (remain)
            ROW({ rfqKey: 'B', state: 'Sending', waitMs: 2500, stdCode: 'CZCE.CF607C14000' }), // urgent (wait) + CF
            ROW({ rfqKey: 'C', state: 'Received', stdCode: 'SHFE.cu2701C70000' }),      // pending cu
            ROW({ rfqKey: 'D', state: 'Quoted' }),                                      // not pending
            ROW({ rfqKey: 'E', state: 'Expired' }),                                     // terminal
        ];
        const sum = summarizePendingRfqs(rows);
        expect(sum.count).toBe(3);
        expect(sum.urgent).toBe(2);
        expect(sum.products).toEqual(['CF', 'cu']);
        expect(summarizePendingRfqs(null).count).toBe(0);
        expect(summarizePendingRfqs(undefined).products).toEqual([]);
    });
});

// ---------------------------------------------------------------------------
// sound.rfq throttle (WebAudio beep, per-product 5s)
// ---------------------------------------------------------------------------

class MockOsc {
    type = '';
    frequency = { value: 0 };
    connect(x: unknown) { return x; }
    start() { MockAudio.starts++; }
    stop() { /* noop */ }
}
class MockGain {
    gain = { setValueAtTime: () => { }, exponentialRampToValueAtTime: () => { } };
    connect(x: unknown) { return x; }
}
class MockAudio {
    static starts = 0;
    state = 'running';
    currentTime = 0;
    destination = {};
    resume() { return Promise.resolve(); }
    createOscillator() { return new MockOsc() as unknown as OscillatorNode; }
    createGain() { return new MockGain() as unknown as GainNode; }
}

describe('sound.rfq alert (P4: max one beep per 5s per product)', () => {
    beforeEach(() => {
        vi.useFakeTimers();
        vi.setSystemTime(new Date('2026-12-22T02:00:00Z'));
        MockAudio.starts = 0;
        vi.stubGlobal('AudioContext', MockAudio);
        vi.stubGlobal('document', { hidden: false });
        sound.__resetRfqThrottle();
    });
    afterEach(() => {
        vi.useRealTimers();
        vi.unstubAllGlobals();
    });

    it('throttles per product independently', () => {
        sound.rfq('cu');
        expect(MockAudio.starts).toBe(1);
        vi.setSystemTime(new Date('2026-12-22T02:00:03Z'));
        sound.rfq('cu');
        expect(MockAudio.starts).toBe(1);            // <5s — throttled
        vi.setSystemTime(new Date('2026-12-22T02:00:04Z'));
        sound.rfq('CF');                              // other product unaffected
        expect(MockAudio.starts).toBe(2);
        vi.setSystemTime(new Date('2026-12-22T02:00:06Z'));
        sound.rfq('cu');
        expect(MockAudio.starts).toBe(3);            // 5s elapsed for cu
    });

    it('is silent while the tab is hidden', () => {
        (globalThis.document as { hidden: boolean }).hidden = true;
        sound.rfq('cu');
        expect(MockAudio.starts).toBe(0);
    });

    it('never throws when AudioContext is unavailable (autoplay policy / old browser)', () => {
        vi.unstubAllGlobals();                        // no AudioContext at all
        (globalThis as { document?: unknown }).document = { hidden: false };
        expect(() => sound.rfq('cu')).not.toThrow();
        expect(MockAudio.starts).toBe(0);
    });
});

// ---------------------------------------------------------------------------
// RfqPanel rendering (react-dom/server — no jsdom in this repo)
// ---------------------------------------------------------------------------

const mockData: Record<string, unknown> = {};
vi.mock('../context/DataContext', () => ({ useData: () => mockData as never }));

function renderPanel(snapshot: unknown, readonly = false): string {
    mockData.snapshot = snapshot;
    mockData.readonly = readonly;
    mockData.connectionStatus = 'connected';
    mockData.sendCommand = () => true;
    mockData.lastAckError = null;
    return renderToStaticMarkup(React.createElement(RfqPanel, { onNotify: () => { } }));
}

describe('RfqPanel rendering', () => {
    it('summary chips render obligation aggregates (rate as %, ms rounded)', () => {
        const html = renderPanel({ rfqs: [ROW({})], rfqObligation: OBL });
        expect(html).toContain('RFQ 义务');
        expect(html).toContain('收到');
        expect(html).toContain('回应率');
        expect(html).toContain('50.0%');
        expect(html).toContain('120ms');
        expect(html).toContain('351ms');              // Math.round(350.9)
        expect(html).toContain('连续报价');
        expect(html).toContain('RFQ活跃');
        expect(html).toContain('待回应 1');
    });

    it('state badges: red terminal-failure / yellow pending / green answered / grey manual', () => {
        const html = renderPanel({
            rfqs: [
                ROW({ rfqKey: 'K1', state: 'Expired' }),
                ROW({ rfqKey: 'K2', state: 'BlockedByRateLimit' }),
                ROW({ rfqKey: 'K3', state: 'Queued' }),
                ROW({ rfqKey: 'K4', state: 'Filled' }),
                ROW({ rfqKey: 'K5', state: 'Manual' }),
            ],
            rfqObligation: OBL,
        });
        expect(html).toContain('bg-red-600');
        expect(html).toContain('bg-yellow-400');
        expect(html).toContain('bg-green-600');
        expect(html).toContain('bg-gray-500');
    });

    it('remainMs < 1000 renders the red highlight; waitMs > 2000 too', () => {
        const html = renderPanel({
            rfqs: [ROW({ remainMs: 800 }), ROW({ rfqKey: 'K2', waitMs: 2500 })],
            rfqObligation: OBL,
        });
        expect(html).toContain('text-red-600');
    });

    it('respond/ignore buttons only on non-terminal Received/Queued/Sending rows', () => {
        const html = renderPanel({
            rfqs: [
                ROW({ rfqKey: 'K1', state: 'Received' }),
                ROW({ rfqKey: 'K2', state: 'Sending' }),
                ROW({ rfqKey: 'K3', state: 'Quoted' }),   // non-terminal but answered — no buttons
                ROW({ rfqKey: 'K4', state: 'Expired' }),  // terminal — no buttons
            ],
            rfqObligation: OBL,
        });
        expect(html.match(/>回应<\/button>/g)).toHaveLength(2);
        expect(html.match(/>忽略<\/button>/g)).toHaveLength(2);
    });

    it('readonly keeps the buttons visible but disabled', () => {
        const html = renderPanel({ rfqs: [ROW({ state: 'Queued' })], rfqObligation: OBL }, true);
        expect(html).toContain('disabled=""');
        expect(html.match(/>回应<\/button>/g)).toHaveLength(1);
        expect(html).toContain('readonly — 人工命令已禁用');
    });

    it('询价号 cell shows the short id with the full rfqKey in title', () => {
        const html = renderPanel({
            rfqs: [ROW({ rfqKey: '20261221|SHFE.cu2701C70000|RFQ-9', rfqId: 'RFQ-9' })],
            rfqObligation: OBL,
        });
        expect(html).toContain('RFQ-9');
        expect(html).toContain('title="20261221|SHFE.cu2701C70000|RFQ-9');
    });

    it('renders px×qty from the response pair and a dash before quoting', () => {
        const html = renderPanel({
            rfqs: [
                ROW({ rfqKey: 'K1', bidPrice: 12.5, bidQty: 2, askPrice: 13, askQty: 2, bidLocalId: 101, askLocalId: 102 }),
                ROW({ rfqKey: 'K2' }),
            ],
            rfqObligation: OBL,
        });
        expect(html).toContain('12.5×2');
        expect(html).toContain('13×2');
    });

    it('legacy snapshot without rfq fields renders an empty state without crashing', () => {
        const html = renderPanel({ rfqs: undefined, rfqObligation: undefined });
        expect(html).toContain('no RFQs yet');
    });
});
