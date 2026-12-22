#!/usr/bin/env bash
# sync_ops_scripts.sh — 将仓库托管的运维脚本同步到生产服务器（默认只对比不写入）
#
# 设计原则:
#   1. 仓库 = 源权威，线上 dist/monitor 与 dist/WtRunnerFutu 下的对应脚本为部署副本。
#   2. 默认 dry-run（只比对 sha256 并列出差异），加 --apply 才上传；
#   3. 上传前对远端现有文件打时间戳备份（.bak_YYYYmmdd_HHMMSS），同目录暂存后 mv 原子替换；
#   4. 绝不自动重启 Runner（wt_restart.sh 自身只更新脚本文件，下次调用/ cron 即生效）。
#
# 用法:
#   ./sync_ops_scripts.sh                          # dry-run 对比所有映射
#   ./sync_ops_scripts.sh --apply                  # 实际同步脚本（带远端备份）
#   ./sync_ops_scripts.sh --apply --with-binary scripts/deployment/esunny_cleanup/build/esunny_cleanup
#   SSHPASS='密码' ./sync_ops_scripts.sh --apply    # 可选：用 sshpass 认证；未设 SSHPASS 则走 ssh 密钥/交互
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

HOST="ubuntu@129.211.5.54"
APPLY=0
WITH_BINARY=""
MON_DIR="/home/ubuntu/projects/wondertrader/dist/monitor"
RUNNER_DIR="/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --apply) APPLY=1; shift ;;
    --host) HOST="$2"; shift 2 ;;
    --mon-dir) MON_DIR="$2"; shift 2 ;;
    --runner-dir) RUNNER_DIR="$2"; shift 2 ;;
    --with-binary) WITH_BINARY="$2"; shift 2 ;;
    -h|--help) sed -n '1,22p' "$0"; exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

SSH_CMD=(ssh -o StrictHostKeyChecking=no)
SCP_CMD=(scp -q -o StrictHostKeyChecking=no)
if [[ -n "${SSHPASS:-}" ]]; then
  command -v sshpass >/dev/null 2>&1 || { echo "ERROR: SSHPASS set but sshpass not installed" >&2; exit 2; }
  SSH_CMD=(sshpass -p "$SSHPASS" "${SSH_CMD[@]}")
  SCP_CMD=(sshpass -p "$SSHPASS" "${SCP_CMD[@]}")
fi

# local_rel|remote_abs
MAPPINGS=(
  "scripts/deployment/wt_restart.sh|$MON_DIR/wt_restart.sh"
  "scripts/deployment/channel_watchdog.sh|$MON_DIR/channel_watchdog.sh"
  "scripts/deployment/wt_runner_start.sh|$RUNNER_DIR/start.sh"
  "scripts/convert_trades.py|$RUNNER_DIR/convert_trades.py"
  "scripts/deployment/read_position_membin.py|$MON_DIR/read_position_membin.py"
  "scripts/deployment/futu_ui_guard.sh|$MON_DIR/futu_ui_guard.sh"
  "scripts/deployment/patch_monsvr_futu_proxy.py|$MON_DIR/patch_monsvr_futu_proxy.py"
  "scripts/deployment/esunny_cleanup/esunny_cleanup.cpp|$MON_DIR/esunny_cleanup/esunny_cleanup.cpp"
  "scripts/deployment/esunny_cleanup/build.sh|$MON_DIR/esunny_cleanup/build.sh"
  "scripts/deployment/esunny_cleanup/run_cleanup.sh|$MON_DIR/esunny_cleanup/run_cleanup.sh"
  "scripts/deployment/esunny_cleanup/README.md|$MON_DIR/esunny_cleanup/README.md"
)
if [[ -n "$WITH_BINARY" ]]; then
  [[ -f "$WITH_BINARY" ]] || { echo "ERROR: --with-binary not found: $WITH_BINARY" >&2; exit 2; }
  BIN_ABS="$(cd "$(dirname "$WITH_BINARY")" && pwd)/$(basename "$WITH_BINARY")"
  MAPPINGS+=("__ABS__$BIN_ABS|$MON_DIR/esunny_cleanup/esunny_cleanup")
fi

TS="$(date +%Y%m%d_%H%M%S)"
CHANGED=0
for m in "${MAPPINGS[@]}"; do
  l="${m%%|*}"
  r="${m##*|}"
  [[ "$l" == __ABS__* ]] && l="${l#__ABS__}" || l="$REPO_ROOT/$l"
  [[ -f "$l" ]] || { echo "ERROR: local file missing: $l" >&2; exit 1; }
  ls_local="$(sha256sum "$l" | awk '{print $1}')"
  ls_remote="$("${SSH_CMD[@]}" "$HOST" "sha256sum '$r' 2>/dev/null | awk '{print \$1}'" || true)"
  if [[ "$ls_local" == "$ls_remote" && -n "$ls_local" ]]; then
    echo "SAME    $r"
    continue
  fi
  CHANGED=$((CHANGED + 1))
  if [[ "$APPLY" == "0" ]]; then
    echo "DIFF    $r (dry-run; pass --apply to sync)"
  else
    "${SSH_CMD[@]}" "$HOST" "mkdir -p '$(dirname "$r")' && if [ -f '$r' ]; then cp -a '$r' '$r.bak_$TS'; fi"
    "${SCP_CMD[@]}" "$l" "$HOST:$r.new_ops_sync"
    "${SSH_CMD[@]}" "$HOST" "chmod +x '$r.new_ops_sync' && mv -f '$r.new_ops_sync' '$r'"
    echo "SYNCED  $r (backup .bak_$TS if existed)"
  fi
done

echo "Done. changed=$CHANGED mode=$([[ $APPLY == 1 ]] && echo APPLY || echo DRY-RUN) (Runner not restarted)"
