#!/usr/bin/env bash
# futu_ui_guard.sh — FutuConsole middleware 进程守护（只重启 UI 中间件，绝不影响交易进程）
#
# 判定与纪律对齐期权 ui_middleware_guard.sh：
#   以监听端口为准（无论手动还是脚本拉起都算活），端口不在听才经 start_ui.sh 拉起；
#   连续 5 次拉起失败则暂停自愈并写告警（防配置错误导致每 2 分钟刷爆日志）。
set -u

DIR="${WTFUTU_UI_DIR:-/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui}"
ENV_FILE="${WTFUTU_UI_ENV:-$DIR/futu_ui.env}"
if [ -f "$ENV_FILE" ]; then
  set -a
  . "$ENV_FILE"
  set +a
fi
PORT="${WTFUTU_UI_PORT:-${WTFUTU_LISTEN_PORT:-8003}}"
LOGDIR="$DIR/logs"
LOG="$LOGDIR/guard.log"
FAIL_FILE="$LOGDIR/guard_fail_count"
mkdir -p "$LOGDIR"

if ss -tln 2>/dev/null | grep -q ":${PORT} "; then
  echo 0 > "$FAIL_FILE" 2>/dev/null || true
  exit 0
fi

# 交易 Runner 尚未启动/重启窗口内也允许 UI 中间件独立运行（桥断线会自动重连），所以不依赖 Runner 存活。
FAILS="$(cat "$FAIL_FILE" 2>/dev/null || echo 0)"
if [ "$FAILS" -ge 5 ]; then
  exit 0
fi

echo "[$(date '+%F %T')] :$PORT not listening, restarting futu-ui middleware (prior fails=$FAILS)" >> "$LOG"
if [ -f "$DIR/start_ui.sh" ]; then
  bash "$DIR/start_ui.sh" start >> "$LOG" 2>&1 || true
else
  echo "[$(date '+%F %T')] start_ui.sh not found at $DIR" >> "$LOG"
fi
sleep 2

if ss -tln 2>/dev/null | grep -q ":${PORT} "; then
  echo "[$(date '+%F %T')] restart OK, :$PORT listening" >> "$LOG"
  echo 0 > "$FAIL_FILE"
else
  echo $((FAILS + 1)) > "$FAIL_FILE"
  echo "[$(date '+%F %T')] WARN: restart failed (fail_count=$((FAILS + 1))/5)" >> "$LOG"
fi
exit 0
