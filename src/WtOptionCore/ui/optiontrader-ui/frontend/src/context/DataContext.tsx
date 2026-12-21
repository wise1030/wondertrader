import React, { createContext, useContext, useEffect, useMemo, useReducer, useRef, useCallback } from 'react';
import { socketService } from '../services/socket';
import { reducer, initialState } from './dataReducer';
import type { DataState, Action } from './dataReducer';

// Re-export so existing consumers (and the vitest suite) keep a single import
// site; the pure reducer lives in dataReducer.ts (no socket/window dependency).
export type { DataState, Action, MsgLog } from './dataReducer';
export { initialState, reducer } from './dataReducer';

interface DataContextValue extends DataState {
    /// false = the line was dropped locally (socket down), NOT sent upstream.
    sendCommand: (line: string) => boolean;
    refresh: () => void;
}

const DataContext = createContext<DataContextValue | null>(null);

export const DataProvider: React.FC<{ children: React.ReactNode }> = ({ children }) => {
    const [state, dispatch] = useReducer(reducer, initialState);
    // Batch bursts (event storms) into one dispatch per 100ms flush.
    const pending = useRef<Action[]>([]);

    const flush = useCallback(() => {
        const batch = pending.current;
        if (batch.length === 0) return;
        pending.current = [];
        // P1 fix (2026-11-19): useReducer's dispatch does NOT execute a
        // function action like useState's updater — a function lands in the
        // reducer's switch and falls through `default`, silently dropping
        // the WHOLE batch. That swallowed the CONNECTION action whenever it
        // queued behind hello/snapshot in the same 100ms window (every page
        // load), leaving conn stuck at 'disconnected' while data flowed.
        // Dispatch one by one; React 18 auto-batches a single re-render.
        for (const a of batch) dispatch(a);
    }, []);

    useEffect(() => {
        const timer = setInterval(flush, 100);
        const offFrame = socketService.onFrame((frame) => {
            switch (frame?.type) {
                case 'hello': pending.current.push({ type: 'HELLO', sid: frame.sid, readonly: frame.readonly }); break;
                case 'snapshot': pending.current.push({ type: 'SNAPSHOT', snap: frame, arrivalMs: Date.now() }); break;
                case 'order': pending.current.push({ type: 'ORDER', ev: frame }); break;
                case 'trade': pending.current.push({ type: 'TRADE', ev: frame }); break;
                case 'reject': pending.current.push({ type: 'REJECT', ev: frame }); break;
                case 'ack': pending.current.push({ type: 'ACK', ev: frame }); break;
                case 'fills': pending.current.push({ type: 'FILLS', items: frame.items ?? [] }); break;
                case 'alert': pending.current.push({ type: 'ALERT', level: frame.level ?? 0, msg: frame.msg ?? '', ms: Date.now(), eventSeq: frame.eventSeq }); break;
                case 'rfq': pending.current.push({ type: 'RFQ', ev: frame }); break;
                case 'conn_state': pending.current.push({ type: 'CONN_STATE', status: frame.status ?? 'unknown' }); break;
                default: break;
            }
        });
        const offStatus = socketService.onStatus((status) => {
            pending.current.push({ type: 'CONNECTION', status });
        });
        return () => { clearInterval(timer); offFrame(); offStatus(); };
    }, [flush]);

    const sendCommand = useCallback((line: string) => socketService.send(line), []);
    const refresh = useCallback(() => socketService.send(JSON.stringify({ cmd: 'refresh', cmdSeq: Date.now() % 100000 })), []);

    const value = useMemo<DataContextValue>(() => ({ ...state, sendCommand, refresh }), [state, sendCommand, refresh]);
    return <DataContext.Provider value={value}>{children}</DataContext.Provider>;
};

export function useData(): DataContextValue {
    const ctx = useContext(DataContext);
    if (!ctx) throw new Error('useData outside DataProvider');
    return ctx;
}
