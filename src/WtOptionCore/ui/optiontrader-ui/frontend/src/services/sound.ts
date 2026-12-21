// P1 (2026-11-19) batch-2: WebAudio beep alerts — trade fill & panic.
// No asset files: short oscillator blips. Rate-limited and suppressed while
// the tab is hidden so a fill storm can not spam audio.
// P4 (2026-12-21): RFQ pending alert — throttled PER UNDERLYING PRODUCT
// (max one beep per 5s per product), autoplay-policy safe (never throws).
let ctx: AudioContext | null = null;
let lastPlay = 0;
const RFQ_BEEP_INTERVAL_MS = 5000;
// P4: per-product throttle — a still-pending RFQ re-alerts at most once per
// interval instead of beeping on every 1Hz snapshot tick.
const rfqLastPlay: Record<string, number> = {};

function ensureCtx(): AudioContext | null {
    try {
        if (!ctx) {
            const AC: typeof AudioContext | undefined =
                globalThis.AudioContext ??
                (globalThis as { webkitAudioContext?: typeof AudioContext }).webkitAudioContext;
            if (!AC) return null;
            // 自动播放限制：无用户手势时创建出来是 suspended —— 不抛异常，
            // 下面的 resume 是 best-effort（reject 被吞），首次点击后由
            // 一次性 unlock 监听恢复发声。
            ctx = new AC();
        }
        if (ctx.state === 'suspended') void ctx.resume().catch(() => { /* best-effort */ });
        return ctx;
    } catch { return null; }
}

// One-time user-gesture unlock: without it the first beeps of a session are
// silently dropped on Chrome-family browsers (AudioContext autoplay gate).
if (typeof window !== 'undefined') {
    const unlock = () => {
        if (ctx && ctx.state === 'suspended') void ctx.resume().catch(() => { /* ignore */ });
    };
    window.addEventListener('pointerdown', unlock, { once: true });
    window.addEventListener('keydown', unlock, { once: true });
}

function beep(freq: number, durationMs: number, volume: number, type: OscillatorType = 'sine', minIntervalMs = 1500) {
    try {
        if (typeof document !== 'undefined' && document.hidden) return;
        const now = Date.now();
        if (now - lastPlay < minIntervalMs) return;      // rate limit
        const ac = ensureCtx();
        if (!ac) return;
        lastPlay = now;
        const osc = ac.createOscillator();
        const gain = ac.createGain();
        osc.type = type;
        osc.frequency.value = freq;
        gain.gain.setValueAtTime(volume, ac.currentTime);
        gain.gain.exponentialRampToValueAtTime(0.0001, ac.currentTime + durationMs / 1000);
        osc.connect(gain).connect(ac.destination);
        osc.start();
        osc.stop(ac.currentTime + durationMs / 1000);
    } catch { /* audio is best-effort */ }
}

// P4: pending-RFQ alert. minIntervalMs=0 bypasses the global 1.5s limiter —
// the per-product 5s throttle lives here so a second product is not silenced
// by a first product's recent beep.
function beepRfq(product: string) {
    try {
        const now = Date.now();
        if (now - (rfqLastPlay[product] ?? 0) < RFQ_BEEP_INTERVAL_MS) return;
        rfqLastPlay[product] = now;
        beep(660, 150, 0.06, 'sine', 0);
    } catch { /* never let audio break the UI */ }
}

export const sound = {
    trade: () => beep(880, 120, 0.05),
    panic: () => { beep(220, 400, 0.12, 'square'); setTimeout(() => beep(180, 500, 0.12, 'square'), 250); },
    // P4: pending RFQ — throttled to one beep per 5s per underlying product.
    rfq: (product: string) => beepRfq(product || '?'),
    // test hook: vitest asserts the throttle without module-state bleed.
    __resetRfqThrottle: () => {
        for (const k of Object.keys(rfqLastPlay)) delete rfqLastPlay[k];
        lastPlay = 0;
        ctx = null;
    },
};
