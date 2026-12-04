#!/usr/bin/env bash
# P1 UI middleware 启动（运维纪律与 dist/start.sh 一致：setsid nohup + kill -9 停止）
#
# P0-5 前端改动纪律：frontend/ 源码改动后、部署 dist 前必须
#   cd frontend && npm run typecheck && npm run test && npm run build
# （typecheck=tsc -b；根 tsconfig 是 project-references 壳，裸 `tsc --noEmit`
#  恒 rc=0 什么都不查——11-22 曾因此让未定义标识符流到线上。dist 为
#  gitignore 构建产物，服务器侧需同步重建。）
set -euo pipefail
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PIDFILE="$DIR/middleware.pid"
LOG="$DIR/middleware.log"

stop() {
    if [ -f "$PIDFILE" ]; then
        kill -9 "$(cat "$PIDFILE")" 2>/dev/null || true
        rm -f "$PIDFILE"
        echo "stopped"
    else
        echo "no pidfile (already stopped?)"
    fi
}

# optional env: WTOPTION_LISTEN_HOST / WTOPTION_LISTEN_PORT / WTOPTION_UI_TOKEN
if [ -f "$DIR/middleware.env" ]; then
    set -a; . "$DIR/middleware.env"; set +a
fi

case "${1:-start}" in
    stop) stop; exit 0 ;;
    start) ;;
    *) echo "usage: $0 [start|stop]"; exit 2 ;;
esac

stop >/dev/null 2>&1 || true
cd "$DIR/middleware"
PY=$(command -v python3)
setsid nohup "$PY" main.py > "$LOG" 2>&1 < /dev/null &
echo $! > "$PIDFILE"
echo "middleware starting (pid $(cat "$PIDFILE")), log: $LOG"
