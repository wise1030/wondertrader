#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/wt_runner_start.sh → 线上 <runner_dist>/start.sh (如 dist/WtRunnerFutu/start.sh)
# 自包含部署布局启动包装脚本, 由 wt_restart.sh 以 "nohup bash start.sh" 拉起 (exec 替换 shell, 无额外守护循环)。
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
cd "$SCRIPT_DIR"
export LD_LIBRARY_PATH="$SCRIPT_DIR/uft:$SCRIPT_DIR/parsers:$SCRIPT_DIR/traders:$SCRIPT_DIR:${LD_LIBRARY_PATH}"
echo "$(date): Starting WtFutuCore EC MM + Arb"
exec "$SCRIPT_DIR/WtUftRunner" -c "$SCRIPT_DIR/config.yaml" -l "$SCRIPT_DIR/logcfg.yaml"
