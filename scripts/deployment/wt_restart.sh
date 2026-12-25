#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/wt_restart.sh → 线上 dist/monitor/wt_restart.sh
# 修改请改本仓库文件后经 scripts/deployment/sync_ops_scripts.sh 同步。
# WtUftRunner 重启脚本 (防重复实例)
# 用途: cron 定时调用 / 手动重启
#
# 安全纪律:
#   - 保持 set -u (不强加 set -e, 避免 grep 无匹配即中断值守); 补齐 pipefail, 条件判断均用无管道/here-string 写法。
#   - 进程匹配: 仅 pgrep -x WtUftRunner 取候选, 再按 /proc/<pid>/exe 为 $DIST/WtUftRunner 或 cmdline 含 $DIST/config.yaml 精确过滤;
#     kill 只对精确 PID 数组操作, 绝不用 pgrep -f 宽匹配。
#   - 登录成败检测: 读 Logs/Runner_<YYYY-MM-DD>.log 本次启动后追加的字节(跨零点同时覆盖旧/新日期文件, 不只看 $START_LOG)。
#     成功: 匹配 login succeed (兼容 "Login succeed..." 与 "Trader login succeed"); 一旦成功清零失败计数并退出 0。
#     失败: 匹配 login failed|initialization failed|failed_final (不区分大小写, 覆盖 Esunny "Login initialization failed"
#           与 "FAILED_FINAL"); 出现立即计入连续失败窗并退出非零。
#     轮询: 每 2s 检查一次最多 24s, 成功/失败/进程退出立即返回; 进程死亡或实例数 != 1 立即报 WD-RESTART-FAIL 退出非零。
#   - 停止旧进程: TERM 后轮询最多 15s (每 0.5s 检查, 全部退出立即 break), 仍有残留才 kill -9 并再确认;
#     启动新进程前确认匹配 PID 列表为空; 启动后确认恰好 1 个匹配实例。
#   - 连续 3 窗登录失败自动注释 crontab 值守行 (严格匹配未注释的 `^40 .*monitor/wt_restart.sh` 行,
#     不匹配 # 已注释行, 也不匹配 wt_restart_option.sh); 可用 WT_CRONTAB_CMD 注入 mock crontab 命令。
#   - 告警统一走 alert(): 追加 Logs/channel_watchdog.log + POST FutuConsole (:8080) /wd/alert + syslog, POST 失败不阻塞。
#   - 不在本脚本自动调用 esunny_cleanup, 不加持仓匹配硬闸 (用户裁定持仓匹配先不动)。
# 2026-12-06 新增 (审计报告 U1-2): 登录结果检测防 SimNow/Esunny 封禁期间盲目重启给封禁续期。
set -u
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
DIST="${WT_DIST:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}"
ALERT_LOG="${WT_ALERT_LOG:-$DIST/Logs/channel_watchdog.log}"
ALERT_URL="${WT_ALERT_URL:-http://127.0.0.1:8080/wd/alert}"
FAIL_COUNT_FILE="${WT_FAIL_COUNT_FILE:-/tmp/wt_restart_login_fail_count}"
# 2026-12-22: nohup 日志不再每次重启截断(历史崩溃堆栈曾因截断丢失)
START_LOG="${WT_START_LOG:-/tmp/wt_uft_cron_restart_$(date +%Y%m%d_%H%M%S)_$$.log}"
START_LOG_LINK="${WT_START_LOG_LINK:-/tmp/wt_uft_cron_restart.log}"
LOGIN_FAIL_RE="login failed|initialization failed|failed_final"
CRON_MATCH_RE='^40 .*monitor/wt_restart\.sh([[:space:]]|$)'
CRONTAB_SPEC="${WT_CRONTAB_CMD:-${CRONTAB_CMD:-crontab}}"

# 告警统一出口: 文件 + FutuConsole (:8080) POST + syslog; POST 失败不阻塞主流程
alert() {
    local msg="$1"
    mkdir -p "$(dirname "$ALERT_LOG")" 2>/dev/null || true
    echo "[$(date '+%F %T')] $msg" >> "$ALERT_LOG" 2>/dev/null || true
    if [ -n "$ALERT_URL" ] && command -v python3 >/dev/null 2>&1; then
        python3 - "$ALERT_URL" "$msg" <<'PYEOF' >/dev/null 2>&1 || true
import json
import sys
import urllib.request

url, msg = sys.argv[1], sys.argv[2]
body = {"message": msg[:500], "source": "wt_restart", "project": "futu"}
req = urllib.request.Request(
    url,
    data=json.dumps(body).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
urllib.request.urlopen(req, timeout=3).read()
PYEOF
    fi
    logger -p user.err "wt_restart: $msg" 2>/dev/null || true
}

# 以下两个函数隔离 /proc 读取, 便于单测在 source 后覆写或用 WT_PROC_FAKE_DIR 注入模拟进程表
pid_exe_path() {
    if [ -n "${WT_PROC_FAKE_DIR:-}" ]; then
        if [ -f "$WT_PROC_FAKE_DIR/$1.exe" ]; then cat "$WT_PROC_FAKE_DIR/$1.exe"; fi
        return 0
    fi
    readlink "/proc/$1/exe" 2>/dev/null || true
}

pid_cmdline_str() {
    if [ -n "${WT_PROC_FAKE_DIR:-}" ]; then
        if [ -f "$WT_PROC_FAKE_DIR/$1.cmdline" ]; then cat "$WT_PROC_FAKE_DIR/$1.cmdline"; fi
        return 0
    fi
    if [ -r "/proc/$1/cmdline" ]; then
        tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null || true
    fi
    return 0
}

# 打印属于 $DIST 的 WtUftRunner 精确 PID (每行一个, 去重排序)
find_matching_pids() {
    local raw pids p exe cmd dist_real
    raw=$(pgrep -x WtUftRunner 2>/dev/null || true)
    [ -z "$raw" ] && return 0
    dist_real=$(cd "$DIST" 2>/dev/null && pwd -P || echo "$DIST")
    pids=""
    for p in $raw; do
        case "$p" in
            ''|*[!0-9]*) continue ;;
        esac
        exe=$(pid_exe_path "$p")
        exe="${exe% (deleted)}"
        cmd=$(pid_cmdline_str "$p")
        if [ "$exe" = "$DIST/WtUftRunner" ] || [ "$exe" = "$dist_real/WtUftRunner" ] || [[ "$cmd" == *"$DIST/config.yaml"* ]]; then
            case " $pids " in
                *" $p "*) ;;
                *) pids="$pids $p" ;;
            esac
        fi
    done
    for p in $pids; do
        echo "$p"
    done
    return 0
}

# C1-S1 / D1-03: 策略 id 唯一 + 归一化合约冲突内嵌预检 (自包含 Python, 不依赖额外 .py 被拷入部署/fixture;
# 核心代码段与 scripts/deployment/check_strategy_uniqueness.py 逐字节一致, 无 PyYAML 时走内置缩进解析 fallback)。
strategy_uniqueness_precheck() {
    local cfg="$1"
    python3 - "$cfg" <<'PY_STRATEGY_UNIQUE'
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
}

# 预检 config.yaml 与重复 YAML 键 (必须在 kill 旧进程之前执行)
precheck_config() {
    local cfg="$DIST/config.yaml"
    if [ ! -f "$cfg" ] || [ ! -r "$cfg" ]; then
        alert "WD-RESTART-FAIL config.yaml 不存在或不可读: $cfg (未停止旧进程)"
        return 1
    fi
    local checker="" cand
    for cand in "${WT_DUPKEY_CHECKER:-}" "$SCRIPT_DIR/check_yaml_dupkeys.py" "$SCRIPT_DIR/../check_yaml_dupkeys.py" "$DIST/../monitor/check_yaml_dupkeys.py"; do
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            checker="$cand"
            break
        fi
    done
    if [ -n "$checker" ] && command -v python3 >/dev/null 2>&1 && python3 -c 'import yaml' >/dev/null 2>&1; then
        local out rc
        out=$(python3 "$checker" "$cfg" 2>&1) && rc=0 || rc=$?
        if [ "$rc" -ne 0 ]; then
            alert "WD-RESTART-FAIL config.yaml 重复键/YAML 预检失败，拒绝重启 (未停止旧进程): $(printf '%s\n' "$out" | tail -3 | tr '\n' ' ' | cut -c1-240)"
            return 1
        fi
    fi
    # C1-S1 / D1-03: 策略 id 唯一 + 归一合约冲突 fail-closed (python3 缺失/预检失败均拒绝重启, 不杀旧进程)
    if ! command -v python3 >/dev/null 2>&1; then
        alert "WD-RESTART-FAIL python3 不可用，无法执行策略 id/合约唯一性预检，拒绝重启 (未停止旧进程)"
        return 1
    fi
    local u_out u_rc
    u_out=$(strategy_uniqueness_precheck "$cfg" 2>&1) && u_rc=0 || u_rc=$?
    if [ "$u_rc" -ne 0 ]; then
        alert "WD-RESTART-FAIL 策略 id 重复/合约冲突/非法合约码预检失败，拒绝重启 (未停止旧进程): $(printf '%s\n' "$u_out" | tail -3 | tr '\n' ' ' | cut -c1-240)"
        printf '%s\n' "$u_out" >&2
        return 1
    fi
    return 0
}

# 停止匹配的旧实例: TERM -> 轮询最多 15s -> 必要时 KILL 并再确认; 启动前必须为空
stop_old_instances() {
    local -a old_pids=() remain=()
    mapfile -t old_pids < <(find_matching_pids)
    if [ "${#old_pids[@]}" -gt 0 ]; then
        echo "$(date): 停止旧进程: ${old_pids[*]}"
        kill "${old_pids[@]}" 2>/dev/null || true
        local i
        for i in $(seq 1 30); do
            sleep 0.5
            mapfile -t remain < <(find_matching_pids)
            [ "${#remain[@]}" -eq 0 ] && break
        done
        mapfile -t remain < <(find_matching_pids)
        if [ "${#remain[@]}" -gt 0 ]; then
            echo "$(date): 强杀残留 (TERM 等待超时): ${remain[*]}"
            kill -9 "${remain[@]}" 2>/dev/null || true
            for i in $(seq 1 10); do
                sleep 0.5
                mapfile -t remain < <(find_matching_pids)
                [ "${#remain[@]}" -eq 0 ] && break
            done
        fi
    fi
    mapfile -t remain < <(find_matching_pids)
    if [ "${#remain[@]}" -gt 0 ]; then
        alert "WD-RESTART-FAIL 旧 WtUftRunner 进程未能停止 (PIDs: ${remain[*]})，拒绝启动新实例"
        return 1
    fi
    return 0
}

# 读取日志文件自记录字节偏移之后追加的内容; 若文件变小(轮转/重建)则读全文
read_appended() {
    local path="$1" start_size="$2"
    [ -f "$path" ] || return 0
    local cur_size
    cur_size=$(stat -c %s "$path" 2>/dev/null || echo 0)
    cur_size=${cur_size:-0}
    if [ "$cur_size" -lt "$start_size" ] 2>/dev/null; then
        cat "$path" 2>/dev/null || true
    elif [ "$cur_size" -gt "$start_size" ] 2>/dev/null; then
        tail -c "+$((start_size + 1))" "$path" 2>/dev/null || true
    fi
    return 0
}

snapshot_log_sizes() {
    local out_file="$1" f sz
    : > "$out_file"
    for f in "$DIST/Logs"/Runner_*.log; do
        [ -f "$f" ] || continue
        sz=$(stat -c %s "$f" 2>/dev/null || echo 0)
        printf '%s\t%s\n' "$f" "${sz:-0}" >> "$out_file"
    done
    return 0
}

# 汇总本次启动后新增日志字节: 已存在文件读增量, 新日期/新轮转文件读全文 (跨午夜安全)
collect_new_runner_logs() {
    local state_file="$1" f sz cur
    if [ -f "$state_file" ]; then
        while IFS=$'\t' read -r f sz; do
            [ -n "$f" ] || continue
            read_appended "$f" "$sz"
        done < "$state_file"
    fi
    for cur in "$DIST/Logs"/Runner_*.log; do
        [ -f "$cur" ] || continue
        if ! awk -F '\t' -v p="$cur" '$1 == p {found=1} END {exit !found}' "$state_file" 2>/dev/null; then
            cat "$cur" 2>/dev/null || true
        fi
    done
    return 0
}

# 纯函数: stdin 过滤 crontab 文本, 只注释未注释的 ^40 .*monitor/wt_restart.sh 行
comment_restart_cron_lines() {
    local fails="${1:-3}" today_d
    today_d="$(date +%F)"
    sed -E "s|^(40 .*monitor/wt_restart\.sh([[:space:]].*)?)\$|# DISABLED-LOGINFAIL-${today_d}(连续${fails}窗登录失败,解封后人工恢复): \1|"
    return 0
}

handle_login_failure() {
    local log_chunk="$1"
    local fails
    fails=$(cat "$FAIL_COUNT_FILE" 2>/dev/null || echo 0)
    fails="${fails//[[:space:]]/}"
    case "$fails" in
        ''|*[!0-9]*) fails=0 ;;
    esac
    fails=$((fails + 1))
    echo "$fails" > "$FAIL_COUNT_FILE" 2>/dev/null || true
    local last_line
    last_line=$(printf '%s\n' "$log_chunk" | grep -aiE "$LOGIN_FAIL_RE" | tail -1 | cut -c1-160 || true)
    echo "$(date): 登录失败 (连续第 $fails 个值守窗)"
    alert "WD-TD-LOGIN-FAIL 登录失败 (连续 ${fails} 窗): ${last_line}"

    if [ "$fails" -ge 3 ]; then
        local -a ct_arr=()
        read -r -a ct_arr <<< "$CRONTAB_SPEC"
        local cron_cur
        cron_cur=$("${ct_arr[@]}" -l 2>/dev/null || true)
        if grep -qE "$CRON_MATCH_RE" <<< "$cron_cur"; then
            # 先在内存生成新 crontab 文本再写回, 不直接管道 `crontab -l | crontab -` (消除读写竞态窗口)
            local new_cron
            new_cron=$(printf '%s\n' "$cron_cur" | comment_restart_cron_lines "$fails")
            if printf '%s\n' "$new_cron" | "${ct_arr[@]}" -; then
                echo "$(date): 已连续 $fails 窗登录失败, 值守行已自动注释 (crontab 标记 DISABLED-LOGINFAIL)"
                alert "WD-TD-CRON-DISABLED 连续 ${fails} 窗登录失败, wt_restart 值守行已自动注释 —— 停止无效重试给封禁续期; 解封后人工恢复 crontab 并重启"
            else
                alert "WD-RESTART-FAIL 连续 ${fails} 窗登录失败但自动注释 crontab 值守行失败，请人工立即停用值守 cron!"
            fi
        fi
    fi
    return 0
}

# 全局状态目录变量 (不用 local: main 返回后 EXIT trap 在 set -u 下仍须能读取并清理, 避免 unbound variable 与临时目录残留)
STATE_DIR=""

main() {
    STATE_DIR=$(mktemp -d "${TMPDIR:-/tmp}/wt_restart_state.XXXXXX") || return 1
    trap 'if [ -n "${STATE_DIR:-}" ]; then rm -rf "$STATE_DIR"; fi' EXIT

    echo "$(date): === 重启 WtUftRunner ==="

    # 预检必须在停止旧进程之前 (失败时保留旧进程继续运行并告警)
    precheck_config || return 1
    stop_old_instances || return 1

    cd "$DIST" || { alert "WD-RESTART-FAIL 无法进入 $DIST"; return 1; }
    mkdir -p "$DIST/Logs" 2>/dev/null || true
    # 12-06 U1-6: CTP flow 目录在 tmpfs (tdtraders.yaml flowdir=/dev/shm/ctp_flow), 启动前确保存在
    mkdir -p "${WT_CTP_FLOW_DIR:-/dev/shm/ctp_flow}" 2>/dev/null || true

    # 启动前记录现有 Runner_*.log 字节大小
    snapshot_log_sizes "$STATE_DIR/before_sizes"

    nohup bash start.sh > "$START_LOG" 2>&1 &
    ln -sf "$START_LOG" "$START_LOG_LINK" 2>/dev/null || true
    if [ "${WT_SKIP_TMP_CLEANUP:-0}" != "1" ]; then
        find /tmp -maxdepth 1 -name 'wt_uft_cron_restart_2*.log' -mtime +7 -delete 2>/dev/null || true
    fi

    local wait_sec="${WT_LOGIN_WAIT_SEC:-24}"
    local poll_sec="${WT_LOGIN_POLL_SEC:-2}"
    local t0 now
    t0=$(date +%s)

    while :; do
        local -a pids_now=()
        mapfile -t pids_now < <(find_matching_pids)
        local n_pids="${#pids_now[@]}"
        if [ "$n_pids" -eq 0 ]; then
            alert "WD-RESTART-FAIL WtUftRunner 进程启动后未存活 (见 $START_LOG 与 Logs/Runner_*.log)"
            return 1
        fi
        if [ "$n_pids" -ne 1 ]; then
            alert "WD-RESTART-FAIL WtUftRunner 匹配实例数异常 (${n_pids} 个, PIDs: ${pids_now[*]})，要求恰好 1 个实例"
            return 1
        fi

        local log_chunk login_ok login_fail
        log_chunk=$(collect_new_runner_logs "$STATE_DIR/before_sizes")
        login_ok=$(printf '%s\n' "$log_chunk" | grep -aci "login succeed" || true)
        login_fail=$(printf '%s\n' "$log_chunk" | grep -aciE "$LOGIN_FAIL_RE" || true)
        login_ok="${login_ok//[[:space:]]/}"
        login_fail="${login_fail//[[:space:]]/}"
        case "$login_ok" in ''|*[!0-9]*) login_ok=0 ;; esac
        case "$login_fail" in ''|*[!0-9]*) login_fail=0 ;; esac

        # 成功优先: 同批字节内若先失败后重试成功, 以最终成功清零计数
        if [ "$login_ok" -gt 0 ]; then
            echo "$(date): 登录成功 (进程 ${pids_now[0]})"
            echo 0 > "$FAIL_COUNT_FILE" 2>/dev/null || true
            return 0
        fi
        if [ "$login_fail" -gt 0 ]; then
            handle_login_failure "$log_chunk"
            return 1
        fi

        now=$(date +%s)
        [ $((now - t0)) -ge "$wait_sec" ] && break
        sleep "$poll_sec"
    done

    # 轮询超时仍未见登录成败行: 最后再确认实例恰好 1 个且存活
    local -a final_pids=()
    mapfile -t final_pids < <(find_matching_pids)
    if [ "${#final_pids[@]}" -ne 1 ]; then
        alert "WD-RESTART-FAIL 启动等待结束时匹配实例数为 ${#final_pids[@]} (要求恰好 1 个)"
        return 1
    fi
    echo "$(date): 登录结果未知 (${wait_sec}s 内无 login succeed/失败行, 进程 ${final_pids[0]} 存活), 不计数"
    return 0
}

if [ "${WT_RESTART_LIB_ONLY:-0}" = "1" ]; then
    return 0 2>/dev/null || exit 0
fi

main "$@"
exit $?
