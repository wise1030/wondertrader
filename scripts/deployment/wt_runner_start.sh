#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/wt_runner_start.sh → 线上 <runner_dist>/start.sh (如 dist/WtRunnerFutu/start.sh)
# 自包含部署布局启动包装脚本, 由 wt_restart.sh 以 "nohup bash start.sh" 拉起 (exec 替换 shell, 无额外守护循环)。
# 时区与库遮蔽警示:
#   - 线上北京时区固定 export TZ=CST-8 (与批次 0 一致, 避免系统默认 UTC 导致 HHMMSS/交易日窗口偏移)。
#   - 切勿把旧版 `libWtUftCore.so` 放进 `uft/` 子目录! `uft/` 只放策略插件 `libWtFutuCore.so`;
#     引擎 `libWtUftCore.so` 只在根目录 `$SCRIPT_DIR/`。若 `uft/` 残留旧引擎库且 LD_LIBRARY_PATH 中 uft 在前,
#     会遮蔽根目录同批引擎库造成跨版本混用崩溃。下方同时将 `$SCRIPT_DIR` 放在最前双保险。
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
cd "$SCRIPT_DIR"
export TZ=CST-8
export LD_LIBRARY_PATH="$SCRIPT_DIR:$SCRIPT_DIR/parsers:$SCRIPT_DIR/traders:$SCRIPT_DIR/uft:${LD_LIBRARY_PATH:-}"
# C1-S1 / D1-03: 策略 id 唯一 + 归一化合约冲突预检 (exec Runner 前 fail-closed, 失败 exit 2 不启动 Runner)。
# config.yaml 不存在时仅 WARN 跳过 (兼容只验证 TZ/LD_LIBRARY_PATH 的最小包装脚本 fixture); 存在则严格 fail-closed。
CONFIG="$SCRIPT_DIR/config.yaml"
if [ -f "$CONFIG" ]; then
    if [ ! -r "$CONFIG" ] || ! command -v python3 >/dev/null 2>&1; then
        echo "$(date): STRATEGY_UNIQUENESS FAIL: config 不可读或 python3 不可用，拒绝启动 WtUftRunner: $CONFIG" >&2
        exit 2
    fi
    python3 - "$CONFIG" <<'PY_STRATEGY_UNIQUE'
# === STRATEGY_UNIQUENESS_CORE_BEGIN ===
import sys

try:
    import yaml
except ImportError:
    yaml = None


def _runner_active(val):
    """对齐 WtUftRunner `cfgItem->getBoolean("active")` 的 WTSVariant::asBoolean (F5 统一口径)。

    asBoolean 认 true/yes/on/1 (忽略大小写) 或非零数值为真, false/no/off/0/空/非数值串为假。
    yaml_to_variant 把所有 YAML 标量原文存为 VT_String; PyYAML 会把 YAML true/yes/on 解析为 bool True、
    数字解析为 int/float, 此处把三种 Python 类型归一到与 C++ 完全相同的真值表。
    """
    if val is None:
        return False
    if isinstance(val, bool):
        return val
    if isinstance(val, (int, float)):
        return val != 0
    s = str(val).strip().lower()
    if s in ("true", "yes", "on", "1"):
        return True
    if s in ("false", "no", "off", "0", ""):
        return False
    try:
        return float(s) != 0.0
    except ValueError:
        return False


def _normalize_two_seg_code(raw):
    """逐行对应 FutuConfigLoader::normalizeTwoSegCode (FutuConfigLoader.cpp:18-71)。"""
    if raw is None or isinstance(raw, (dict, list, tuple, bool)):
        return None
    s = str(raw).strip(" \t\r\n")
    if "." not in s:
        return None
    dot_count = s.count(".")
    first_dot = s.find(".")
    last_dot = s.rfind(".")
    if dot_count == 1:
        exch = s[:first_dot]
        code = s[first_dot + 1:]
        if not exch or not code:
            return None
        return exch + "." + code
    if dot_count == 2:
        exch = s[:first_dot]
        seg2 = s[first_dot + 1:last_dot]
        code = s[last_dot + 1:]
        if not exch or not seg2 or not code:
            return None
        # C++: (code[0] >= '0' && code[0] <= '9') ? (seg2 + code) : code
        bare = (seg2 + code) if code[0] in "0123456789" else code
        return exch + "." + bare
    return None


def _strip_comment(line):
    quote = None
    for i, ch in enumerate(line):
        if quote:
            if ch == quote:
                quote = None
        elif ch in ("'", '"'):
            quote = ch
        elif ch == "#":
            return line[:i]
    return line


def _unquote(v):
    v = v.strip()
    if len(v) >= 2 and ((v[0] == "'" and v[-1] == "'") or (v[0] == '"' and v[-1] == '"')):
        return v[1:-1]
    return v


def _kv_from_text(text):
    if ":" not in text:
        return None, None
    k, v = text.split(":", 1)
    return k.strip(), _unquote(v)


def _extract_contract_code(seg):
    body = seg.strip()
    if body.startswith("{") and body.endswith("}"):
        body = body[1:-1]
    for part in body.split(","):
        k, v = _kv_from_text(part)
        if k == "code":
            return v
    return None


def _set_top_field(cur, k, v):
    if k == "id":
        cur["id"] = v
    elif k == "active":
        cur["active"] = v


def _load_uft_list_fallback(text):
    """无 PyYAML 轻量缩进解析: strategies -> uft -> 列表项顶层 id/active 与 params.contracts[].code。"""
    items = []
    in_s = in_u = False
    s_ind = u_ind = 0
    dash_ind = None
    field_ind = None
    cur = None
    in_params = False
    params_ind = -1
    contracts_ind = None
    pending_code_pos = None  # (contract_index_in_list, line_indent) 处理 `- code:` 值折到下一行的写法

    def flush():
        nonlocal cur, field_ind, in_params, params_ind, contracts_ind, pending_code_pos
        if cur is not None:
            items.append(cur)
        cur = None
        field_ind = None
        in_params = False
        params_ind = -1
        contracts_ind = None
        pending_code_pos = None

    for raw in text.splitlines():
        line = _strip_comment(raw).rstrip()
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        content = line[indent:]
        is_dash = content == "-" or content.startswith("- ")

        if not in_s:
            if not is_dash and ":" in content:
                k, v = content.split(":", 1)
                if k.strip() == "strategies" and v.strip() == "":
                    in_s = True
                    s_ind = indent
            continue

        if indent <= s_ind:
            flush()
            break

        if not in_u:
            if not is_dash and ":" in content:
                k, v = content.split(":", 1)
                if k.strip() == "uft" and v.strip() in ("", "[]"):
                    in_u = True
                    u_ind = indent
            continue

        # 离开 uft: 非列表线且缩进 <= uft 键缩进; 或列表线缩进 < 列表首 dash 缩进
        if is_dash and dash_ind is not None and indent < dash_ind:
            flush()
            break
        if not is_dash and indent <= u_ind:
            flush()
            break

        # 新策略列表项 (兼容 YAML 允许 dash 与父键同缩进的 indentless sequence)
        if is_dash and (dash_ind is None or indent == dash_ind):
            if cur is not None:
                flush()
            dash_ind = indent
            j = indent + 1
            while j < len(line) and line[j] == " ":
                j += 1
            field_ind = j if j < len(line) else indent + 2
            cur = {"id": None, "active": None, "params": {"contracts": []}}
            rest = line[j:].strip() if j < len(line) else ""
            if rest.startswith("{") and rest.endswith("}"):
                for part in rest[1:-1].split(","):
                    k, v = _kv_from_text(part)
                    _set_top_field(cur, k, v)
            else:
                k, v = _kv_from_text(rest)
                if k is not None:
                    _set_top_field(cur, k, v)
                    if k == "params":
                        if v == "":
                            in_params = True
                            params_ind = field_ind
                        else:
                            in_params = False
            continue

        if cur is None:
            continue

        # 策略项直属顶层键 (严格 indent == field_ind, 防 params 内同名 id/active/code 污染)
        if not is_dash and field_ind is not None and indent == field_ind:
            contracts_ind = None
            if in_params and indent <= params_ind:
                in_params = False
            k, v = _kv_from_text(content)
            if k is None:
                continue
            _set_top_field(cur, k, v)
            if k == "params":
                if v == "":
                    in_params = True
                    params_ind = indent
                else:
                    in_params = False
            continue

        # item 内部更深子块
        if pending_code_pos is not None:
            pidx, pind = pending_code_pos
            pending_code_pos = None
            if not is_dash and indent > pind and ":" not in content:
                cur["params"]["contracts"][pidx]["code"] = _unquote(content)
                continue

        if not is_dash:
            # 非 dash 键行: 缩进 <= contracts: 缩进则离开 contracts 块
            if contracts_ind is not None and indent <= contracts_ind:
                contracts_ind = None
            if in_params and indent <= params_ind:
                in_params = False
            if in_params and indent > params_ind and ":" in content:
                k, v = content.split(":", 1)
                if k.strip() == "contracts":
                    if v.strip() == "" or v.strip() == "[]":
                        contracts_ind = indent
                        continue
                    # 行内 flow 形式 contracts: [{code: X}, ...] 的轻量兼容
                    seg_text = v.strip()
                    if "code" in seg_text:
                        for sub in seg_text.strip("[]").split("}"):
                            code = _extract_contract_code(sub.strip().strip(","))
                            if code is not None:
                                cur["params"]["contracts"].append({"code": code})
                        continue

        # contracts 列表项兼容普通缩进 (indent > contracts_ind) 与 YAML indentless dash (indent == contracts_ind)
        in_contracts_item = (contracts_ind is not None and
                             (indent > contracts_ind or (is_dash and indent == contracts_ind)))
        if in_contracts_item:
            seg = content[1:].lstrip() if is_dash else content
            code = _extract_contract_code(seg)
            if code is not None:
                cur["params"]["contracts"].append({"code": code})
                # `- code:` 空值占位: 若下一行是更深缩进的纯标量则回填, 否则保留空串触发 fail-closed
                stripped_seg = seg.strip()
                if ":" in stripped_seg:
                    k0, v0 = stripped_seg.split(":", 1)
                    if k0.strip() == "code" and v0.strip() in ("", "{}"):
                        pending_code_pos = (len(cur["params"]["contracts"]) - 1, indent)

    flush()
    return items


def _load_uft_list(text):
    """返回 (uft_list, error_message); error_message 非空表示结构/文件级错误 (退出码 1)。"""
    if yaml is not None:
        data = yaml.safe_load(text)
        if data is None:
            return [], None
        if not isinstance(data, dict):
            return None, "YAML root is not a mapping"
        strategies = data.get("strategies")
        if strategies is None:
            return [], None
        if not isinstance(strategies, dict):
            return None, "'strategies' is not a mapping"
        uft = strategies.get("uft")
        if uft is None:
            return [], None
        if not isinstance(uft, list):
            return None, "'strategies.uft' is not a list"
        return uft, None
    return _load_uft_list_fallback(text), None


def _check_uniqueness(uft, allow_inactive_conflicts=False):
    """返回 (exit_code, message)。只检查会被 Runner 实例化 (active 经 getBoolean 为真) 的策略。"""
    loaded = []
    seen_ids = {}
    for idx, item in enumerate(uft):
        if not isinstance(item, dict):
            # C++ cfgItem 非 object -> getBoolean("active") 返回 false -> continue
            continue
        if not _runner_active(item.get("active")):
            continue
        raw_id = item.get("id")
        if raw_id is None or isinstance(raw_id, (dict, list, tuple, bool)):
            return 2, "loaded strategy at strategies.uft[%d] has missing/invalid id %r" % (idx, raw_id)
        sid = str(raw_id)
        if sid.strip() == "":
            return 2, "loaded strategy at strategies.uft[%d] has empty id %r" % (idx, sid)
        if sid in seen_ids:
            return 2, ("duplicate strategy id %r at strategies.uft indices %d and %d "
                       "(both loaded by Runner; same id causes UftStrategyMgr overwrite/delete UAF "
                       "and shared membin corruption)") % (sid, seen_ids[sid], idx)
        seen_ids[sid] = idx
        loaded.append((idx, sid, item))

    owner = {}  # normalized EXCH.CODE -> (first sid, first idx)
    for idx, sid, item in loaded:
        params = item.get("params")
        if params is None:
            params = {}
        if not isinstance(params, dict):
            return 2, "strategy %r (uft[%d]) params is not a mapping" % (sid, idx)
        contracts = params.get("contracts")
        if contracts is None:
            contracts = []
        if not isinstance(contracts, list):
            return 2, "strategy %r (uft[%d]) params.contracts is not a list" % (sid, idx)

        local_seen = {}
        for ci, c in enumerate(contracts):
            raw_code = c.get("code") if isinstance(c, dict) else None
            if raw_code is None or isinstance(raw_code, (dict, list, tuple, bool)) or str(raw_code).strip() == "":
                return 2, ("strategy %r (uft[%d]) contracts[%d] missing/invalid code %r "
                           "(expect object with code)") % (sid, idx, ci, raw_code)
            raw_s = str(raw_code)
            norm = _normalize_two_seg_code(raw_s)
            if not norm:
                return 2, ("strategy %r (uft[%d]) contracts[%d] invalid contract code %r "
                           "(expect EXCH.CODE or EXCH.product.CODE; bare code/empty segment forbidden)"
                           % (sid, idx, ci, raw_s))
            if norm in local_seen:
                return 2, ("strategy %r has duplicate contract %r (within same strategy: %r and %r)"
                           % (sid, norm, local_seen[norm], raw_s))
            local_seen[norm] = raw_s
            if norm in owner:
                prev_sid, prev_idx = owner[norm]
                # 这里双方均为 Runner 会实例化的策略, --allow-inactive-conflicts 绝不放宽
                return 2, ("contract conflict on normalized code %r between strategy %r (uft[%d]) and "
                           "strategy %r (uft[%d])" % (norm, prev_sid, prev_idx, sid, idx))
            owner[norm] = (sid, idx)

    return 0, ("STRATEGY_UNIQUENESS OK (checked %d active/loaded strategies, %d contracts)"
               % (len(loaded), len(owner)))


def _cli(argv):
    pos = []
    allow_inactive = False
    for a in argv:
        if a == "--allow-inactive-conflicts":
            allow_inactive = True
        elif a.startswith("-"):
            sys.stderr.write("ERROR: unknown option %s\n" % a)
            sys.stderr.write("usage: check_strategy_uniqueness.py <config.yaml> [--allow-inactive-conflicts]\n")
            return 1
        else:
            pos.append(a)
    if len(pos) != 1:
        sys.stderr.write("usage: check_strategy_uniqueness.py <config.yaml> [--allow-inactive-conflicts]\n")
        return 1

    path = pos[0]
    try:
        with open(path, "r", encoding="utf-8-sig", errors="replace") as f:
            text = f.read()
    except OSError as e:
        sys.stderr.write("ERROR: cannot read config %s: %s\n" % (path, e))
        return 1

    try:
        uft, err = _load_uft_list(text)
    except Exception as e:
        sys.stderr.write("ERROR: YAML parse failed for %s: %s\n" % (path, e))
        return 1
    if err:
        sys.stderr.write("ERROR: %s (%s)\n" % (err, path))
        return 1

    try:
        rc, msg = _check_uniqueness(uft, allow_inactive)
    except Exception as e:
        sys.stderr.write("ERROR: strategy uniqueness check failed internally: %s\n" % e)
        return 1

    if rc == 0:
        print(msg)
    else:
        sys.stderr.write("STRATEGY_UNIQUENESS FAIL: %s\n" % msg)
    return rc
# === STRATEGY_UNIQUENESS_CORE_END ===
sys.exit(_cli(sys.argv[1:]))
PY_STRATEGY_UNIQUE
    u_rc=$?
    if [ "$u_rc" -ne 0 ]; then
        echo "$(date): STRATEGY_UNIQUENESS 预检失败 (rc=$u_rc)，拒绝启动 WtUftRunner: $CONFIG" >&2
        exit 2
    fi
else
    echo "$(date): WARN STRATEGY_UNIQUENESS skipped: $CONFIG 不存在" >&2
fi

echo "$(date): Starting WtFutuCore (TZ=$TZ)"
exec "$SCRIPT_DIR/WtUftRunner" -c "$SCRIPT_DIR/config.yaml" -l "$SCRIPT_DIR/logcfg.yaml"
