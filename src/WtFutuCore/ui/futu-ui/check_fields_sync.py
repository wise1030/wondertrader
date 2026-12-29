#!/usr/bin/env python3
"""check_fields_sync.py — FutuConsole 前后端协议字段漂移自检（借鉴 WtOptionCore check_protocol_sync.py）

无需编译即可运行（静态提取 C++ 函数体内 RapidJSON writeK/w.Key 的键名 + app.js 字段引用）：
  1) 前端契约清单 EXPECTED 中的每个字段必须在对应 C++ 序列化函数里真实发出；
  2) 前端契约清单中的核心读取字段必须在 web/app.js 中真实被引用（防止前端读错字段名显示 undefined）；
  3) 若本机有 node，顺带执行 `node --check app.js` 校验 JS 语法。

运行：python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py
任一不一致以非零码退出（可挂到上线前检查脚本中）。
"""
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CPP_LIVE = os.path.abspath(os.path.join(HERE, "..", "..", "config", "FutuHotParamLive.cpp"))
CPP_BRIDGE = os.path.abspath(os.path.join(HERE, "..", "..", "monitor", "FutuUiBridge.cpp"))
APP_JS = os.path.join(HERE, "web", "app.js")

# (载荷名, 来源键) -> 必须同时存在于 C++ 输出与前端引用（C++ 仅检查发出的键集合）
PARAM_STATE_TOP = [
    "type", "sid", "version", "persisted_version", "persisted", "ts", "can_undo", "undo_is_redo", "allow_risk",
    "control_enabled", "last_apply_us", "max_apply_us", "params", "per_contract",
]
PARAM_ITEM = ["key", "value", "base", "overridden", "lo", "hi", "unit", "group", "risk_tier", "per_contract"]
PARAM_PC_SPREAD = ["value", "fallback", "overridden"]
# ACK_CPP_REQUIRED 必须全部在 C++ 输出（含 Python middleware / CLI 消费的传输字段）；
# ACK_JS_CONSUMED 额外要求在前端 JS 中被引用（HTTP 返回体里的字段）。
ACK_CPP_REQUIRED = ["type", "cmd_seq", "req_id", "ok", "dry_run", "changed", "code", "message", "version", "ts",
                    "apply_us", "diff_total", "diff", "warnings"]
ACK_JS_CONSUMED = ["ok", "dry_run", "changed", "code", "message", "version", "apply_us", "diff_total", "diff", "warnings"]
DIFF_ITEM = ["full_key", "old", "new"]


def extract_func_body(src: str, signature_substr: str) -> str:
    idx = src.find(signature_substr)
    if idx < 0:
        raise RuntimeError(f"function not found in C++: {signature_substr}")
    brace = src.find("{", idx)
    depth = 0
    for i in range(brace, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[brace:i + 1]
    raise RuntimeError(f"unbalanced braces in function: {signature_substr}")


def emitted_keys(body: str) -> set:
    keys = set(re.findall(r'writeK\(\s*w\s*,\s*"([^"]+)"', body))
    keys.update(re.findall(r'\bw\.Key\(\s*"([^"]+)"', body))
    return keys


def main() -> int:
    live_src = open(CPP_LIVE, encoding="utf-8").read()
    br_src = open(CPP_BRIDGE, encoding="utf-8").read()
    js_src = open(APP_JS, encoding="utf-8").read()

    ps_body = extract_func_body(live_src, "std::string formatHotParamStateJson(")
    ack_body = extract_func_body(live_src, "std::string formatHotAckJson(")

    cpp_ps_keys = emitted_keys(ps_body)
    cpp_ack_keys = emitted_keys(ack_body)

    errors = []

    def check_set(label, required, cpp_keys, check_js_fields):
        for k in required:
            if k not in cpp_keys:
                errors.append(f"[C++ missing] {label}: key '{k}' not emitted")
            if k not in js_src:
                errors.append(f"[JS missing] {label}: key '{k}' not referenced anywhere in app.js")

    check_set("param_state (top+item+pc)", PARAM_STATE_TOP + PARAM_ITEM + PARAM_PC_SPREAD, cpp_ps_keys, None)
    for k in ACK_CPP_REQUIRED + DIFF_ITEM:
        if k not in cpp_ack_keys:
            errors.append(f"[C++ ack] key '{k}' not emitted in formatHotAckJson")
    for k in ACK_JS_CONSUMED + DIFF_ITEM:
        if k not in js_src:
            errors.append(f"[JS ack] key '{k}' not referenced in app.js")

    # JS 显式访问模式校验：app.js 里 param_state 的常用属性写法必须真实出现
    for token in ("param_state", ".persisted_version", ".persisted", ".last_apply_us", ".max_apply_us",
                  ".can_undo", ".allow_risk", ".control_enabled", ".overridden", ".fallback", ".full_key"):
        if token not in js_src:
            errors.append(f"[JS usage] expected access token {token!r} not found in app.js")

    # snapshotToJson 中原有面板字段不被意外删改
    snap_body = extract_func_body(br_src, "std::string FutuUiBridge::snapshotToJson(")
    snap_keys = emitted_keys(snap_body)
    for k in ("engine", "portfolio", "contracts", "ui_health", "base_spread_src", "base_qty_src", "close_basis_valid"):
        if k not in snap_keys:
            errors.append(f"[C++ snapshot] key '{k}' missing from snapshotToJson")

    if shutil.which("node"):
        rc = subprocess.call(["node", "--check", APP_JS])
        if rc != 0:
            errors.append("node --check app.js failed")

    if errors:
        print("PROTOCOL FIELD SYNC FAILED:")
        for e in errors:
            print("  -", e)
        return 1
    print("PROTOCOL FIELD SYNC OK (param_state/ack/snapshot keys present in C++ and referenced in app.js; JS syntax OK)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
