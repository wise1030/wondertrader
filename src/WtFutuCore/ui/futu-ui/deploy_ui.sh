#!/usr/bin/env bash
# deploy_ui.sh — 将仓库中的 FutuConsole middleware + 静态前端部署到目标机并重启中间件
#
# 只操作 UI 中间件目录与 UI 进程（uvicorn :8003），绝不触碰 WtUftRunner、策略配置或交易通道。
#
# 用法:
#   SSHPASS='密码' ./deploy_ui.sh
#   SSHPASS='密码' ./deploy_ui.sh --host ubuntu@129.211.5.54 --dest /home/ubuntu/projects/wondertrader/dist/monitor/futu-ui
#   ./deploy_ui.sh --no-restart     # 只同步文件，不重启 middleware
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="ubuntu@129.211.5.54"
DEST="/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui"
DO_RESTART=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --host) HOST="$2"; shift 2 ;;
    --dest) DEST="$2"; shift 2 ;;
    --no-restart) DO_RESTART=0; shift ;;
    -h|--help) sed -n '1,16p' "$0"; exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

SSH=(ssh -o StrictHostKeyChecking=no)
SCP=(scp -q -o StrictHostKeyChecking=no)
if [[ -n "${SSHPASS:-}" ]]; then
  command -v sshpass >/dev/null 2>&1 || { echo "ERROR: sshpass required when SSHPASS set" >&2; exit 2; }
  SSH=(sshpass -p "$SSHPASS" "${SSH[@]}")
  SCP=(sshpass -p "$SSHPASS" "${SCP[@]}")
fi

TMP_TGZ="$(mktemp /tmp/futu_ui_deploy.XXXXXX.tgz)"
trap 'rm -f "$TMP_TGZ"' EXIT

tar -czf "$TMP_TGZ" -C "$SCRIPT_DIR" \
  middleware/main.py middleware/futu_ui_client.py middleware/monsvr_proxy.py middleware/requirements.txt \
  web/index.html web/app.js web/styles.css \
  start_ui.sh README.md

"${SSH[@]}" "$HOST" "mkdir -p '$DEST'"
"${SCP[@]}" "$TMP_TGZ" "$HOST:/tmp/futu_ui_deploy_pkg.tgz"
"${SSH[@]}" "$HOST" "chmod +x '$DEST/start_ui.sh' 2>/dev/null || true; tar -xzf /tmp/futu_ui_deploy_pkg.tgz -C '$DEST' && chmod +x '$DEST/start_ui.sh' && rm -f /tmp/futu_ui_deploy_pkg.tgz"

if [[ "$DO_RESTART" == "1" ]]; then
  "${SSH[@]}" "$HOST" "bash '$DEST/start_ui.sh' restart"
else
  echo "Files synced to $HOST:$DEST (middleware NOT restarted)."
fi

echo "Reminder: monsvr_proxy.py runs inside MonSvr (NOT futu-ui middleware)."
echo "If monsvr_proxy.py was changed, apply on target via: ssh $HOST 'sudo systemctl restart wt-monitor-turtle.service'"
echo "(Restart futu-ui middleware alone does NOT reload code already loaded inside MonSvr.)"
