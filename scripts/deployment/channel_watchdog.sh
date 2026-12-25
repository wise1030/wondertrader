#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/channel_watchdog.sh → 线上 dist/monitor/channel_watchdog.sh
# 修改请改本仓库文件后经 scripts/deployment/sync_ops_scripts.sh 同步（线上同版本）。
# channel_watchdog.sh — 通道/管道 darkness 与策略停报告警
#
# 检测 (交易日时段内; 进程死亡/登录态/closeout 终态失败不受 in_session 早退吞掉):
#   1. settlement-stuck: 仅对 CTP 通道生效 (TraderCTP 打 "Querying confirming state";
#      Esunny querySettlement 直接 return 0 不打此串, 严禁靠 CTP 串在 Esunny 上假装探针有效)。
#      "Querying confirming state" 晚于最近 "Trading channel ready" 且距今 > 300s → ALERT
#   2. pipeline-dark: Runner 日志最新行距今 > 300s → ALERT (小节休市/午休豁免)
#   3. md-down: Runner 日志 [QUOTE] 心跳 > 420s 未到 → ALERT (小节开盘宽限/休市豁免)
#   4. td-dead: 最近一次 login failed|initialization failed|failed_final (不区分大小写, 覆盖 Esunny
#      "Login initialization failed" 与 "FAILED_FINAL") 晚于最近一次 login succeed → ALERT
#      (跨今日/昨日 Runner 日志防午夜误报)
#   5. no-process: 应有进程值守时段 pgrep -x WtUftRunner 为空 → ALERT (1800s 去重; 避开 08:40/20:40
#      计划重启与 20:00-20:42 计划维护停机窗口; 本脚本只告警不重启)
#   6. closeout-failed: 当日最新 Runner 日志出现 CLOSEOUT_FAILED_FINAL → ALERT
#   7. quoting-error-pause: 最近 3 分钟内同一策略出现 >=3 次 ERROR-PAUSED 且最后一次之后无
#      auto-resumed 恢复 → ALERT (按日志行内 UftFutuMmStrategy[<sid>] 精确归因策略, 1800s 限频)
# 告警写 Logs/channel_watchdog.log + 推送 FutuConsole (`:8080`) 告警面板 (/wd/alert) + syslog(user.err), 不自动重启。
# cron: 推荐 */2 * * * * (脚本内部已按 DOW/HM 精确豁免周末与休市时段; 旧 1-5 不含周日会使 DOW=7 夜盘分支不被触发)
#
# 测试注入: WD_TEST_HM / WD_NOW_HM (覆盖当前 HHMM), WD_TEST_DOW / WD_NOW_DOW (覆盖 ISO 星期 1..7),
#           WD_NOW_EPOCH (覆盖当前 epoch 秒), WD_DIST (未传 $1 时的部署目录), WD_ALERT_URL (告警 POST 地址, 空=关闭 POST),
#           WD_SKIP_PROC_CHECK=1 (跳过 NO-PROCESS 进程探测)。
# 2026-12-06 修复: 去重失效 bug (tr -d '[]' 剥方括号), 持续态告警复读间隔 1800s。
set -u
set -o pipefail

DIST="${1:-${WD_DIST:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}}"
LOGDIR="$DIST/Logs"
ALERT_LOG="$LOGDIR/channel_watchdog.log"
ALERT_URL="${WD_ALERT_URL:-http://127.0.0.1:8080/wd/alert}"
# 按文件名 ISO 日期倒序取最新/次新 Runner 日志 (不受同秒 mtime 并列影响)
RUNNER=$(ls -1 "$LOGDIR"/Runner_*.log 2>/dev/null | sort -r | head -1 || true)
YRUNNER=$(ls -1 "$LOGDIR"/Runner_*.log 2>/dev/null | sort -r | sed -n '2p' || true)
BILAT=$(ls -t "$LOGDIR"/bilateral_stats_*.log 2>/dev/null | head -1 || true)
NOW="${WD_NOW_EPOCH:-$(date +%s)}"
DOW="${WD_TEST_DOW:-${WD_NOW_DOW:-$(date +%u)}}"
HM="${WD_TEST_HM:-${WD_NOW_HM:-$(date +%H%M)}}"
HM=$((10#$HM))   # 去前导零, 避免八进制歧义
REPEAT_SEC="${WD_REPEAT_SEC:-1800}"  # 同类告警重复间隔 (持续态 30min 复读, 首报即时)

# 交易日时段 (当前 MA FN2300 夜盘 21:00-23:00, EC 白盘):
#   09:00-11:30 / 13:30-15:00 / 21:00-22:55
# 2026-12-22 修正: 删除凌晨 00:00-00:59 误报段与 22:56 后 closeout 静默误报。
in_session=0
if { [ "$HM" -ge 900 ] && [ "$HM" -le 1130 ]; } ||
   { [ "$HM" -ge 1330 ] && [ "$HM" -le 1500 ]; } ||
   { [ "$HM" -ge 2100 ] && [ "$HM" -le 2255 ]; }; then
    in_session=1
fi
# 国内期货夜盘归属下一交易日规则:
#   周五晚 (DOW=5, HM>=2100) 夜盘属于下周一交易日, 正常监控 (in_session=1);
#   周六 (DOW=6) 全天休市且周六晚无夜盘 → 全天 in_session=0;
#   周日 (DOW=7) 白天休市 (HM<2100 → in_session=0), 周日晚 21:00 起夜盘窗口 (21:00-22:55) 进入监控。
if [ "$DOW" -eq 6 ]; then
    in_session=0
elif [ "$DOW" -eq 7 ] && [ "$HM" -lt 2100 ]; then
    in_session=0
fi

# 小节开盘宽限: 首份统计/QUOTE 样本落盘前有空窗, 豁免 md-down
grace=0
if { [ "$HM" -ge 900 ] && [ "$HM" -le 910 ]; } ||
   { [ "$HM" -ge 1330 ] && [ "$HM" -le 1340 ]; } ||
   { [ "$HM" -ge 2100 ] && [ "$HM" -le 2110 ]; }; then
    grace=1
fi

# 小节休市窗与午休窗: 无 tick 属预期, 豁免 pipeline-dark/md-down (不豁免通道关键检查)
in_break=0
if { [ "$HM" -ge 1015 ] && [ "$HM" -le 1030 ]; } ||
   { [ "$HM" -ge 1130 ] && [ "$HM" -le 1330 ]; }; then
    in_break=1
fi

alert() {
    local kind="$1" detail="$2"
    local subkey="${3:-}"
    mkdir -p "$LOGDIR" 2>/dev/null || true
    # 去重键 = kind (+ 可选 subkey 如策略 sid / 合约 code): 不同策略/不同合约的同类告警互不吞掉。
    # 用 awk 固定串匹配 (index) 避免正则被 code/sid 特殊字符影响; 日志时间戳与 NOW 同源保证测试与线上比较一致。
    local last
    last=$(awk -v k="WD-$kind" -v sk="$subkey" '
        index($0, k) > 0 && (sk == "" || index($0, sk) > 0) { last = $0 }
        END { print last }
    ' "$ALERT_LOG" 2>/dev/null | grep -oE '[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}' | tail -1 || true)
    if [ -n "$last" ]; then
        local last_epoch
        last_epoch=$(date -d "$last" +%s 2>/dev/null || echo 0)
        if [ "$last_epoch" -gt 0 ]; then
            local diff=$((NOW - last_epoch))
            [ "$diff" -ge 0 ] && [ "$diff" -lt "$REPEAT_SEC" ] && return 0
        fi
    fi
    local ts_now
    ts_now=$(date -d "@$NOW" '+%F %T' 2>/dev/null || date '+%F %T')
    echo "[$ts_now] WD-$kind $detail" >> "$ALERT_LOG"
    # 页面告警桥: 推送 FutuConsole (`:8080`) 告警面板 (仅回环, 失败不阻塞文件告警)
    if [ -n "$ALERT_URL" ] && command -v python3 >/dev/null 2>&1; then
        python3 - "$ALERT_URL" "$kind" "$detail" <<'PYEOF' >/dev/null 2>&1 || true
import json
import sys
import urllib.request

url, kind, detail = sys.argv[1], sys.argv[2], sys.argv[3]
body = {
    "message": f"WD-{kind} {detail}"[:500],
    "source": "channel_watchdog",
    "project": "futu",
}
req = urllib.request.Request(
    url,
    data=json.dumps(body).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
urllib.request.urlopen(req, timeout=3).read()
PYEOF
    fi
    logger -p user.err "channel_watchdog: WD-$kind $detail" 2>/dev/null || true
    return 0
}

# ---------------------------------------------------------------------------
# A. 进程死亡值守检测 (在 in_session 早退之前; 避开 08:40/20:40 重启与 20:00-20:42 维护窗)
# ---------------------------------------------------------------------------
duty_window=0
if [ "$DOW" -le 5 ]; then
    { [ "$HM" -ge 850 ] && [ "$HM" -le 1505 ]; } && duty_window=1
    { [ "$HM" -ge 2050 ] && [ "$HM" -le 2255 ]; } && duty_window=1
elif [ "$DOW" -eq 7 ]; then
    { [ "$HM" -ge 2050 ] && [ "$HM" -le 2255 ]; } && duty_window=1
fi
# 显式计划维护豁免窗 (20:00-20:42, 含批次 0 停机 20:15-20:40)
if [ "$HM" -ge 2000 ] && [ "$HM" -le 2042 ]; then
    duty_window=0
fi

if [ "$duty_window" -eq 1 ] && [ "${WD_SKIP_PROC_CHECK:-0}" != "1" ]; then
    if ! pgrep -x WtUftRunner >/dev/null 2>&1; then
        alert NO-PROCESS "WtUftRunner 进程未运行 (DOW=$DOW HM=$HM 应在值守窗口内; 本脚本只告警不重启)"
    fi
fi

# ---------------------------------------------------------------------------
# B. 通道与终态关键检查 (不被 in_session 全局早退吞掉)
# ---------------------------------------------------------------------------

# B1) td-dead: 交易通道登录态 —— 最近一次失败晚于最近一次成功 (跨昨日+今日日志, 昨日在前今日在后)
if [ -n "$RUNNER" ]; then
    last_fail=$(grep -ahiE "login failed|initialization failed|failed_final" "$YRUNNER" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tail -1 || true)
    last_ok=$(grep -ahi "login succeed" "$YRUNNER" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tail -1 || true)
    if [ -n "$last_fail" ]; then
        lf=$(date -d "${last_fail//./-}" +%s 2>/dev/null || echo 0)
        lo=0
        [ -n "$last_ok" ] && lo=$(date -d "${last_ok//./-}" +%s 2>/dev/null || echo 0)
        if [ "$lf" -gt "$lo" ]; then
            alert TD-DEAD "last login failure ($last_fail: initialization failed / FAILED_FINAL / Login failed signature) later than last login succeed ($last_ok)"
        fi
    fi

    # B2) closeout-failed: closeout 最终失败闩锁 (22:58 等窗口在 in_session 外也必须报)
    last_co_fail=$(grep -a "CLOSEOUT_FAILED_FINAL" "$RUNNER" 2>/dev/null | tail -1 | cut -c1-200 || true)
    if [ -n "$last_co_fail" ]; then
        alert CLOSEOUT-FAILED "closeout 最终失败 CLOSEOUT_FAILED_FINAL ($RUNNER): $last_co_fail"
    fi

    # B3) Esunny 登录成功但通道未 ready 超时 (覆盖 login succeed 后卡在 AS_* 不到 Trading channel ready 的盲区):
    #     仅 Esunny 通道、值守/交易时段内; 最近一次 login succeed 在 60s~30min 前且晚于最近一次 Trading channel ready 60s 以上。
    is_ctp_early=0
    if grep -Eq "module:[[:space:]]*['\"]?TraderCTP" "$DIST/tdtraders.yaml" 2>/dev/null; then
        is_ctp_early=1
    fi
    if [ "$is_ctp_early" -eq 0 ] && { [ "$in_session" -eq 1 ] || [ "$duty_window" -eq 1 ]; }; then
        last_login_line=$(grep -ai "login succeed" "$RUNNER" 2>/dev/null | tail -1 || true)
        last_ready_line=$(grep -a "Trading channel ready" "$RUNNER" 2>/dev/null | tail -1 || true)
        l_ok_ts=$(echo "$last_login_line" | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tail -1 || true)
        l_rd_ts=$(echo "$last_ready_line" | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tail -1 || true)
        if [ -n "$l_ok_ts" ]; then
            lo_ep=$(date -d "${l_ok_ts//./-}" +%s 2>/dev/null || echo 0)
            lr_ep=0
            [ -n "$l_rd_ts" ] && lr_ep=$(date -d "${l_rd_ts//./-}" +%s 2>/dev/null || echo 0)
            since_login=$((NOW - lo_ep))
            gap_after_login=$((lo_ep - lr_ep))
            if [ "$lo_ep" -gt 0 ] && [ "$since_login" -ge 60 ] && [ "$since_login" -le 1800 ] && \
               { [ "$lr_ep" -eq 0 ] || [ "$gap_after_login" -gt 60 ]; }; then
                alert TD-READY-STUCK "Esunny login succeed at $l_ok_ts (${since_login}s ago) but no subsequent Trading channel ready (last ready=${l_rd_ts:-none})" "TD-READY-STUCK"
            fi
        fi
    fi
fi

# 非监控时段到此退出 (进程死亡 / 登录态 / closeout 终态已在上方独立检查)
[ "$in_session" -eq 0 ] && exit 0

if [ -z "$RUNNER" ]; then
    alert NO-RUNNER-LOG "no Runner_*.log under $LOGDIR"
    exit 0
fi

# ---------------------------------------------------------------------------
# C. 时段内探针
# ---------------------------------------------------------------------------

# C1) settlement-stuck (仅 CTP 通道; 小节休市不豁免)
is_ctp=0
if grep -Eq "module:[[:space:]]*['\"]?TraderCTP" "$DIST/tdtraders.yaml" "$DIST/config.yaml" 2>/dev/null; then
    is_ctp=1
elif grep -aq "TraderCTP" "$RUNNER" 2>/dev/null; then
    is_ctp=1
fi
if [ "$is_ctp" -eq 1 ]; then
    last_query=$(grep -a "Querying confirming state" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '^\[[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tr -d '[' | tail -1 || true)
    last_ready=$(grep -a "Trading channel ready" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '^\[[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tr -d '[' | tail -1 || true)
    if [ -n "$last_query" ]; then
        lq=$(date -d "${last_query//./-}" +%s 2>/dev/null || echo 0)
        lr=0
        [ -n "$last_ready" ] && lr=$(date -d "${last_ready//./-}" +%s 2>/dev/null || echo 0)
        if [ "$lq" -gt "$lr" ] && [ $((NOW - lq)) -gt 300 ]; then
            alert SETTLEMENT-STUCK "settlement-confirm at $last_query, no channel-ready since ($RUNNER, CTP only)"
        fi
    fi
fi

# C2) pipeline-dark: Runner 日志沉默 > 300s (小节休市/午休豁免)
mtime=$(stat -c %Y "$RUNNER" 2>/dev/null || echo "$NOW")
age=$((NOW - mtime))
if [ "$age" -gt 300 ] && [ "$in_break" -eq 0 ]; then
    alert PIPELINE-DARK "Runner log silent ${age}s ($RUNNER)"
fi

# C3) md-down: 逐合约桥快照 md_age_ms 探针 (不再 grep debug 级 [QUOTE] —— logcfg=info 下 [QUOTE] 零新增会导致全量误报)。
#     用 commodities/sessions 基础数据精确判断各合约当前是否处于其交易 section (自动排除无夜盘品种夜间误报)。
#     桥全部不可达时安全回退到 info 级 [BILATERAL_STATS] 周期心跳 (>420s 未更新才报), 绝不盲报。
if [ "$grace" -eq 0 ] && [ "$in_break" -eq 0 ] && [ "${WD_SKIP_MD_CHECK:-0}" != "1" ]; then
    md_limit_ms="${MD_AGE_LIMIT_MS:-420000}"
    if md_out=$(python3 - "$DIST" "$HM" "$md_limit_ms" <<'PYMD'
import json
import os
import socket
import sys
import time

dist, hm_s, limit_s = sys.argv[1], sys.argv[2], sys.argv[3]
hm_now = int(hm_s)
limit_ms = int(limit_s)
try:
    import yaml
except Exception:
    yaml = None


def load_json_any(path):
    raw = open(path, "rb").read()
    for enc, errs in (("utf-8-sig", "strict"), ("gb18030", "strict"), ("gb18030", "ignore")):
        try:
            return json.loads(raw.decode(enc, errors=errs))
        except Exception:
            continue
    return None


cfg = {}
cfg_path = os.path.join(dist, "config.yaml")
if yaml is not None and os.path.isfile(cfg_path):
    try:
        with open(cfg_path, "r", encoding="utf-8", errors="ignore") as f:
            cfg = yaml.safe_load(f) or {}
    except Exception:
        cfg = {}

strategies = (((cfg.get("strategies") or {}).get("uft")) or []) if isinstance(cfg, dict) else []
reg_ports = {}
reg_path = os.path.join(dist, "generated", "param_store", "ui_bridges.json")
if os.path.isfile(reg_path):
    try:
        reg = json.load(open(reg_path, encoding="utf-8", errors="ignore"))
        for it in reg.get("strategies", []) if isinstance(reg, dict) else []:
            if isinstance(it, dict) and it.get("sid") and isinstance(it.get("port"), int) and it["port"] > 0:
                reg_ports[it["sid"]] = it["port"]
    except Exception:
        pass

snaps = []
for s in strategies:
    if not isinstance(s, dict) or s.get("active", True) is False:
        continue
    sid = str(s.get("id") or "")
    params = s.get("params") or {}
    ui = params.get("ui") or {}
    if ui.get("enabled", True) is False:
        continue
    port = ui.get("port") or reg_ports.get(sid)
    try:
        port = int(port)
    except Exception:
        continue
    if port <= 0:
        continue
    token = str(ui.get("token") or "")
    sock = None
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=1.5)
        sock.settimeout(0.5)
        auth_msg = json.dumps({"cmd": "auth", "token": token, "role": "monitor", "want_market_data": True}).encode("utf-8") + b"\n"
        sock.sendall(auth_msg)
        buf = b""
        deadline = time.monotonic() + 2.0
        got_this = False
        while time.monotonic() < deadline and not got_this:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if not line.strip():
                    continue
                try:
                    frame = json.loads(line.decode("utf-8"))
                except Exception:
                    continue
                if isinstance(frame, dict) and frame.get("type") == "snapshot":
                    snaps.append((sid, frame))
                    got_this = True
                    break
    except Exception:
        pass
    finally:
        if sock is not None:
            try:
                sock.close()
            except Exception:
                pass

if not snaps:
    sys.exit(2)

basefiles = (cfg.get("basefiles") or {}) if isinstance(cfg, dict) else {}
comm_rel = basefiles.get("commodity") or "./common/commodities.json"
sess_rel = basefiles.get("session") or "./common/sessions.json"
comm_path = comm_rel if os.path.isabs(comm_rel) else os.path.join(dist, comm_rel)
sess_path = sess_rel if os.path.isabs(sess_rel) else os.path.join(dist, sess_rel)
comm = load_json_any(comm_path) if os.path.isfile(comm_path) else {}
sessions = load_json_any(sess_path) if os.path.isfile(sess_path) else {}
comm = comm if isinstance(comm, dict) else {}
sessions = sessions if isinstance(sessions, dict) else {}


def hhmm_to_min(v):
    v = int(v)
    return (v // 100) * 60 + (v % 100)


now_min = (hm_now // 100) * 60 + (hm_now % 100)


def in_own_section(full_code):
    parts = str(full_code or "").split(".")
    if len(parts) < 2:
        return True
    exchg = parts[0]
    mid_pid = parts[1] if len(parts) >= 3 else ""
    c_part = parts[-1]
    ex_map = comm.get(exchg)
    if not isinstance(ex_map, dict):
        return True
    pid = None
    if mid_pid and mid_pid in ex_map:
        pid = mid_pid
    else:
        matches = [k for k in ex_map.keys() if str(c_part).startswith(str(k))]
        if matches:
            pid = max(matches, key=len)
    if not pid:
        return True
    sname = (ex_map.get(pid) or {}).get("session")
    sess = sessions.get(sname) or {}
    sections = sess.get("sections") or []
    if not sections:
        return True
    for sec in sections:
        try:
            fmin = hhmm_to_min(sec.get("from"))
            tmin = hhmm_to_min(sec.get("to"))
        except Exception:
            continue
        if tmin <= fmin:
            tmin += 1440
        if fmin + 1 <= now_min < tmin - 1:
            return True
    return False


for sid, snap in snaps:
    for c in snap.get("contracts") or []:
        if not isinstance(c, dict):
            continue
        code = str(c.get("code") or "")
        if not code:
            continue
        if not in_own_section(code):
            continue
        age = c.get("md_age_ms", -1)
        try:
            age_i = int(age)
        except Exception:
            age_i = -1
        if age_i < 0 or age_i > limit_ms:
            print(f"{code}|{age_i}|{sid}")
sys.exit(0)
PYMD
); then
        if [ -n "$md_out" ]; then
            while IFS='|' read -r mcode mage msid; do
                [ -z "$mcode" ] && continue
                alert MD-DOWN "contract $mcode md_age_ms=${mage}ms (limit ${md_limit_ms}ms or never ticked, sid=${msid}, per-contract bridge snapshot)" "$mcode"
            done <<< "$md_out"
        fi
    else
        # 桥全部不可达的安全回退: 仅用 info 级 [BILATERAL_STATS] 周期心跳新鲜度 (不读 debug [QUOTE])。
        # [BILATERAL_STATS] 由 tick 驱动每 bilateralStatsLogIntervalSec(默认 300s) 写一行 info, 全合约断供 >420s 时停写。
        last_bilat=$(grep -a "\[BILATERAL_STATS\]" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' || true)
        if [ -n "$last_bilat" ]; then
            lb=$(date -d "${last_bilat//./-}" +%s 2>/dev/null || echo 0)
            if [ "$lb" -gt 0 ] && [ $((NOW - lb)) -gt 420 ]; then
                alert MD-DOWN "bridge snapshot unavailable and no fresh info [BILATERAL_STATS] heartbeat since $last_bilat (>420s)" "GLOBAL_BILAT"
            fi
        fi
    fi
fi

# C4) 单策略 ERROR-PAUSED 持续停报监控: 最近 3 分钟 >=3 次且最后一次之后无 auto-resumed 恢复
#     行内格式经源码核实: FutuRuntimeOps.cpp:944 / UftFutuMmStrategy.cpp:834
#       UftFutuMmStrategy[<sid>] Quoting ERROR-PAUSED due to consecutive order errors ...
#       UftFutuMmStrategy[<sid>] Quoting auto-resumed after ...ms ...
if command -v python3 >/dev/null 2>&1; then
    while IFS='|' read -r esid ecnt; do
        [ -z "$esid" ] && continue
        alert QUOTING-ERROR-PAUSE "策略 $esid 近 3 分钟出现 ${ecnt} 次 ERROR-PAUSED 停报且其后无 auto-resumed 恢复 (策略停报循环, 详见 $RUNNER)" "$esid"
    done < <(python3 - "$LOGDIR" "$RUNNER" "$NOW" <<'PYEOF' 2>/dev/null || true
import datetime
import os
import re
import sys
import time

logdir, runner_fallback, now_s = sys.argv[1], sys.argv[2], sys.argv[3]
now = int(now_s)
today = time.strftime("%Y-%m-%d", time.localtime(now))
path = os.path.join(logdir, f"Runner_{today}.log")
if not os.path.isfile(path):
    path = runner_fallback

ts_re = re.compile(r"\[(\d{4})\.(\d{2})\.(\d{2}) (\d{2}):(\d{2}):(\d{2})")
sid_re = re.compile(r"UftFutuMmStrategy\[([^\]]+)\]")
stats = {}  # sid -> [pause_cnt, last_pause_ts, last_resume_ts]
if path and os.path.isfile(path):
    with open(path, errors="replace") as f:
        for line in f:
            is_pause = "ERROR-PAUSED" in line
            is_resume = "auto-resumed" in line
            if not (is_pause or is_resume):
                continue
            m = ts_re.search(line)
            if not m:
                continue
            y, mo, d, hh, mm, ss = (int(x) for x in m.groups())
            try:
                epoch = int(time.mktime((y, mo, d, hh, mm, ss, 0, 0, -1)))
            except (ValueError, OverflowError):
                continue
            if epoch < now - 180 or epoch > now + 5:
                continue
            sm = sid_re.search(line)
            sid = sm.group(1) if sm else "<unspecified-sid>"
            st = stats.setdefault(sid, [0, 0, 0])
            if is_pause:
                st[0] += 1
                st[1] = max(st[1], epoch)
            if is_resume:
                st[2] = max(st[2], epoch)

for sid, (cnt, last_pause, last_resume) in sorted(stats.items()):
    if cnt >= 3 and last_resume < last_pause:
        print(f"{sid}|{cnt}")
PYEOF
    )
fi

exit 0
