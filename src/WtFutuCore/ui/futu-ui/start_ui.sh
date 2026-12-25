#!/usr/bin/env bash
# FutuConsole 中间件启停脚本（只管理 UI 中间件进程，绝不影响 WtUftRunner）
#
# 密钥不进 ps 命令行：token 写在同目录 futu_ui.env（chmod 600），脚本自动 source。
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENV_FILE="${WTFUTU_UI_ENV:-$SCRIPT_DIR/futu_ui.env}"
if [ -f "$ENV_FILE" ]; then
  set -a
  # shellcheck disable=SC1090
  . "$ENV_FILE"
  set +a
fi

PY="${WTFUTU_PYTHON:-/home/ubuntu/hermes-venv/bin/python3}"
if [ ! -x "$PY" ]; then PY="$(command -v python3)"; fi

HOST="${WTFUTU_LISTEN_HOST:-0.0.0.0}"
PORT="${WTFUTU_LISTEN_PORT:-${WTFUTU_UI_PORT:-8080}}"
PIDFILE="$SCRIPT_DIR/futu-ui.pid"
LOGDIR="$SCRIPT_DIR/logs"
LOGFILE="$LOGDIR/middleware.log"

is_running() {
  if [ -f "$PIDFILE" ]; then
    local pid
    pid="$(cat "$PIDFILE" 2>/dev/null || true)"
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
      # 二次确认 PID 对应的是本 UI uvicorn，防 PID 复用误杀其它进程
      if ps -p "$pid" -o args= 2>/dev/null | grep -q "uvicorn main:app"; then
        return 0
      fi
    fi
  fi
  return 1
}

port_listening() {
  ss -tln 2>/dev/null | grep -q ":${PORT} "
}

start() {
  mkdir -p "$LOGDIR"
  if is_running || port_listening; then
    echo "futu-ui middleware already running on :$PORT (skip start)"
    return 0
  fi
  if [ -z "${WTFUTU_UI_TOKEN:-}" ] && [ "$HOST" != "127.0.0.1" ] && [ "$HOST" != "localhost" ]; then
    echo "WARN: starting on $HOST:$PORT WITHOUT WTFUTU_UI_TOKEN (unauthenticated!)" >&2
  fi
  cd "$SCRIPT_DIR/middleware"
  echo "$(date '+%F %T') starting FutuConsole middleware on $HOST:$PORT" >> "$LOGFILE"
  nohup "$PY" -m uvicorn main:app --host "$HOST" --port "$PORT" >> "$LOGFILE" 2>&1 &
  local pid=$!
  echo "$pid" > "$PIDFILE"
  sleep 2
  if is_running && port_listening; then
    echo "futu-ui middleware started (pid=$pid, http://$HOST:$PORT)"
    return 0
  fi
  echo "futu-ui middleware failed to listen on :$PORT, tail log:" >&2
  tail -20 "$LOGFILE" >&2
  return 1
}

stop() {
  if [ -f "$PIDFILE" ]; then
    local pid
    pid="$(cat "$PIDFILE" 2>/dev/null || true)"
    if [ -n "$pid" ] && ps -p "$pid" -o args= 2>/dev/null | grep -q "uvicorn main:app"; then
      kill "$pid" 2>/dev/null || true
      for _ in $(seq 1 20); do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.25
      done
      if kill -0 "$pid" 2>/dev/null; then kill -9 "$pid" 2>/dev/null || true; fi
      echo "stopped futu-ui middleware (pid=$pid)"
    fi
    rm -f "$PIDFILE"
  fi
}

status() {
  if is_running; then
    local pid
    pid="$(cat "$PIDFILE")"
    echo "futu-ui middleware RUNNING pid=$pid port=$PORT"
  elif port_listening; then
    echo "port $PORT is listening (managed by another pid/process, not pidfile)"
  else
    echo "futu-ui middleware STOPPED"
    return 1
  fi
}

case "${1:-status}" in
  start) start ;;
  stop) stop ;;
  restart) stop; sleep 1; start ;;
  status) status ;;
  logs) tail -n "${2:-80}" "$LOGFILE" ;;
  *) echo "Usage: $0 {start|stop|restart|status|logs}"; exit 2 ;;
esac
