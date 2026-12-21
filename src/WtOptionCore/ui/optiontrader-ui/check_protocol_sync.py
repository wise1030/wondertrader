#!/usr/bin/env python3
"""P1/UI-2 (framework-alignment-upgrade-plan-20261204 §2.11): protocol
field-drift guard between the C++ snapshot builder and the frontend types.

Transitional single-source check (the full schema-codegen is the end state):
  - backend fields (UiSnapshotBuilder w.key("...")) NOT in types.ts
    -> emitted but untyped; the frontend may be missing them (drift) or
       consuming via `any` (acceptable, listed for review);
  - TS fields NOT emitted by the builder
    -> the frontend reads a field the backend never sends (broken/undefined).

Exit 1 when the TS-not-emitted set is non-empty (hard drift); backend-only
fields are warnings.  Run in the UI check suite alongside vitest/tsc.
"""
import os
import re
import sys

_UI_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_UI_APP = os.path.dirname(os.path.abspath(__file__))
BUILDER = os.path.join(_UI_DIR, "UiSnapshotBuilder.cpp")
BRIDGE = os.path.join(_UI_DIR, "UiBridge.cpp")
TYPES = os.path.join(_UI_APP, "frontend", "src", "types.ts")

# 后端帧里由 middleware/策略注入而非 builder 直写的字段(白名单)
BACKEND_INJECTED = {"snapshotAgeMs", "type"}
# TS 里由 middleware/连接层产生(非 snapshot builder 发射)的字段:
# snapshotAgeMs(middleware 转发时注入), alertWebhook(§2.10 middleware 注入),
# status/url(conn_state 连接诊断帧)
TS_INJECTED = {"snapshotAgeMs", "alertWebhook", "status", "url"}

def backend_fields():
    # P4: 同扫 UiSnapshotBuilder.cpp（快照 + encodeEvent）与 UiBridge.cpp，封堵事件帧协议盲区
    fields = set()
    for path in (BUILDER, BRIDGE):
        if os.path.exists(path):
            txt = open(path).read()
            fields.update(re.findall(r'w\.(?:key|nullable|numOrNull)\("([a-zA-Z_]+)"', txt))
    return fields

def ts_fields():
    txt = open(TYPES).read()
    fields = set()
    # interface 字段: 任意缩进的 `name:` 或 `name?:`(含嵌套子对象字段)
    for m in re.finditer(r'^\s+([a-zA-Z_]+)\??:', txt, re.M):
        fields.add(m.group(1))
    return fields

def main():
    be = backend_fields()
    ts = ts_fields()
    be_only = sorted(be - ts - BACKEND_INJECTED)
    ts_only = sorted(ts - be - TS_INJECTED)
    print(f"backend fields: {len(be)}  ts fields: {len(ts)}")
    print(f"\n[warn] backend-only (emitted, untyped in TS): {len(be_only)}")
    for f in be_only:
        print(f"  - {f}")
    print(f"\n[{'FAIL' if ts_only else 'ok'}] ts-only (frontend expects, backend never emits): {len(ts_only)}")
    for f in ts_only:
        print(f"  - {f}")
    if ts_only:
        print("\nDRIFT: frontend reads fields the backend does not emit — fix types.ts or the builder.")
        return 1
    print("\nprotocol sync OK (no broken frontend fields)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
