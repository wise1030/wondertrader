#!/usr/bin/env bash
# futu_ui_guard.sh — FutuConsole middleware 进程守护（只重启 UI 中间件，绝不影响交易进程）
#
# 判定与纪律:
#   以本机监听端口为准（无论手动还是脚本拉起都算活），端口不在听才经 start_ui.sh 拉起；
#   端口变量统一优先 `WTFUTU_LISTEN_PORT`（与 middleware main.py / start_ui.sh 一致），兼容旧变量
#   `WTFUTU_UI_PORT`，默认 **8080**（FutuConsole 唯一入口，:8003 已不再监听，无 8003 fallback）。
#   连续拉起失败超阈值（默认 5 次）时暂停高频自愈并向 FutuConsole `/wd/alert` 推送告警
#   (source=futu_ui_guard, project=futu)，之后按 REPEAT_SEC 节流复读，防静默停摆。
set -u
set -o pipefail

DIR="${WTFUTU_UI_DIR:-/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui}"
ENV_FILE="${WTFUTU_UI_ENV:-$DIR/futu_ui.env}"
if [ -f "$ENV_FILE" ]; then
  set -a
  # shellcheck disable=SC1090
  . "$ENV_FILE"
  set +a
fi
PORT="${WTFUTU_LISTEN_PORT:-${WTFUTU_UI_PORT:-8080}}"
LOGDIR="$DIR/logs"
LOG="$LOGDIR/guard.log"
FAIL_FILE="$LOGDIR/guard_fail_count"
ALERT_STATE_FILE="$LOGDIR/guard_last_alert_epoch"
MAX_FAILS="${WTFUTU_GUARD_MAX_FAILS:-5}"
REPEAT_SEC="${WTFUTU_GUARD_ALERT_REPEAT_SEC:-1800}"
ALERT_URL="${WTFUTU_ALERT_URL:-http://127.0.0.1:8080/wd/alert}"
GUARD_SLEEP="${WTFUTU_GUARD_SLEEP:-2}"
mkdir -p "$LOGDIR" 2>/dev/null || true

port_listening() {
  local ss_out
  ss_out="$(ss -tln 2>/dev/null || true)"
  # 本机任意地址 (0.0.0.0 或 127.0.0.1) 监听该端口均视为活; here-string 无管道不受 pipefail/SIGPIPE 影响
  grep -q ":${PORT} " <<< "$ss_out"
}

post_alert() {
  local msg="$1"
  logger -p user.err "futu_ui_guard: $msg" 2>/dev/null || true
  if [ -n "$ALERT_URL" ] && command -v python3 >/dev/null 2>&1; then
    python3 - "$ALERT_URL" "$msg" <<'PYEOF' >/dev/null 2>&1 || true
import json
import sys
import urllib.request

url, msg = sys.argv[1], sys.argv[2]
body = {"message": msg[:500], "source": "futu_ui_guard", "project": "futu"}
req = urllib.request.Request(
    url,
    data=json.dumps(body).encode("utf-8"),
    headers={"Content-Type": "application/json"},
    method="POST",
)
urllib.request.urlopen(req, timeout=3).read()
PYEOF
  fi
}

maybe_alert_stuck() {
  local fails="$1" reason="$2"
  local now last
  now="$(date +%s)"
  last="$(cat "$ALERT_STATE_FILE" 2>/dev/null || echo 0)"
  case "$last" in ''|*[!0-9]*) last=0 ;; esac
  if [ "$last" -gt 0 ] && [ $((now - last)) -lt "$REPEAT_SEC" ]; then
    return 0
  fi
  echo "$now" > "$ALERT_STATE_FILE" 2>/dev/null || true
  post_alert "WD-UI-GUARD-FAIL FutuConsole 中间件 :$PORT 拉起失败 (连续 $fails 次, 阈值 $MAX_FAILS, $reason)；已暂停高频自愈等待人工介入，详细见 $LOG"
  echo "[$(date '+%F %T')] ALERT: WD-UI-GUARD-FAIL sent (fails=$fails, reason=$reason)" >> "$LOG"
}

if port_listening; then
  echo 0 > "$FAIL_FILE" 2>/dev/null || true
  rm -f "$ALERT_STATE_FILE" 2>/dev/null || true
  exit 0
fi

# 交易 Runner 尚未启动/重启窗口内也允许 UI 中间件独立运行（桥断线会自动重连），所以不依赖 Runner 存活。
FAILS="$(cat "$FAIL_FILE" 2>/dev/null || echo 0)"
case "$FAILS" in ''|*[!0-9]*) FAILS=0 ;; esac
if [ "$FAILS" -ge "$MAX_FAILS" ]; then
  echo "[$(date '+%F %T')] :$PORT still not listening, fail_count=$FAILS >= $MAX_FAILS, auto-restart paused" >> "$LOG"
  maybe_alert_stuck "$FAILS" "auto-restart paused"
  exit 0
fi

echo "[$(date '+%F %T')] :$PORT not listening, restarting futu-ui middleware (prior fails=$FAILS)" >> "$LOG"
if [ -f "$DIR/start_ui.sh" ]; then
  bash "$DIR/start_ui.sh" start >> "$LOG" 2>&1 || true
else
  echo "[$(date '+%F %T')] start_ui.sh not found at $DIR" >> "$LOG"
fi
sleep "$GUARD_SLEEP"

if port_listening; then
  echo "[$(date '+%F %T')] restart OK, :$PORT listening" >> "$LOG"
  echo 0 > "$FAIL_FILE"
  rm -f "$ALERT_STATE_FILE" 2>/dev/null || true
else
  NEW_FAILS=$((FAILS + 1))
  echo "$NEW_FAILS" > "$FAIL_FILE"
  echo "[$(date '+%F %T')] WARN: restart failed (fail_count=$NEW_FAILS/$MAX_FAILS)" >> "$LOG"
  if [ "$NEW_FAILS" -ge "$MAX_FAILS" ]; then
    maybe_alert_stuck "$NEW_FAILS" "threshold reached"
  fi
fi
exit 0
