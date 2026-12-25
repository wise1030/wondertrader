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

# 仓内防回冲预检: 防止线上 12-22 热修的通道/登录检测被仓库旧版反向覆盖回潮。
# 在 --apply 任何 ssh/scp 动作之前执行; 任一不满足立即非零退出, 绝不发起远程连接。
precheck_repo_scripts() {
  local wd="$SCRIPT_DIR/channel_watchdog.sh"
  local wr="$SCRIPT_DIR/wt_restart.sh"
  [[ -f "$wd" ]] || { echo "ERROR: precheck missing $wd" >&2; return 1; }
  [[ -f "$wr" ]] || { echo "ERROR: precheck missing $wr" >&2; return 1; }
  if ! grep -q "initialization failed" "$wd"; then
    echo "ERROR: precheck failed: $wd missing 'initialization failed' (would roll back TD-DEAD Esunny fix)" >&2
    return 1
  fi
  if ! grep -q "FAILED_FINAL" "$wd"; then
    echo "ERROR: precheck failed: $wd missing 'FAILED_FINAL' (would roll back TD-DEAD failed_final fix)" >&2
    return 1
  fi
  if ! grep -q "Runner_" "$wr"; then
    echo "ERROR: precheck failed: $wr missing 'Runner_' log login check (would roll back Runner log login check)" >&2
    return 1
  fi
  if grep -Eq 'START_LOG.*Login succeed|Login succeed.*START_LOG' "$wr"; then
    echo "ERROR: precheck failed: $wr still checks Login succeed only on \$START_LOG (legacy pattern forbidden)" >&2
    return 1
  fi
  # C1-S1 / D1-03: 禁止把缺失策略 id/合约唯一性预检的旧脚本回推到线上
  local su="$SCRIPT_DIR/check_strategy_uniqueness.py"
  local ws="$SCRIPT_DIR/wt_runner_start.sh"
  [[ -f "$su" ]] || { echo "ERROR: precheck missing $su" >&2; return 1; }
  [[ -f "$ws" ]] || { echo "ERROR: precheck missing $ws" >&2; return 1; }
  if ! grep -q "STRATEGY_UNIQUENESS" "$su" || ! grep -q "strategy_uniqueness_precheck" "$wr" || ! grep -q "STRATEGY_UNIQUENESS" "$ws"; then
    echo "ERROR: precheck failed: strategy uniqueness precheck missing in sync scripts" >&2
    return 1
  fi
  return 0
}

SSH_CMD=(ssh -o StrictHostKeyChecking=no)
SCP_CMD=(scp -q -o StrictHostKeyChecking=no)
if [[ -n "${SSHPASS:-}" ]]; then
  command -v sshpass >/dev/null 2>&1 || { echo "ERROR: SSHPASS set but sshpass not installed" >&2; exit 2; }
  SSH_CMD=(sshpass -p "$SSHPASS" "${SSH_CMD[@]}")
  SCP_CMD=(sshpass -p "$SSHPASS" "${SCP_CMD[@]}")
fi

# local_rel|remote_abs
# 映射核对 (local_rel|remote_abs):
#   - convert_trades.py 源为仓库 scripts/convert_trades.py, 目标为自包含 Runner 根目录 $RUNNER_DIR/convert_trades.py
#     (不是 dist/monitor/; 同步后用绝对路径调用 $RUNNER_DIR/convert_trades.py, 默认扫描该目录 generated/outputs)。
MAPPINGS=(
  "scripts/deployment/wt_restart.sh|$MON_DIR/wt_restart.sh"
  "scripts/deployment/channel_watchdog.sh|$MON_DIR/channel_watchdog.sh"
  "scripts/deployment/wt_runner_start.sh|$RUNNER_DIR/start.sh"
  "scripts/convert_trades.py|$RUNNER_DIR/convert_trades.py"
  "scripts/deployment/read_position_membin.py|$MON_DIR/read_position_membin.py"
  "scripts/deployment/reconcile_journals.py|$MON_DIR/reconcile_journals.py"
  "scripts/deployment/validate_mannual.py|$MON_DIR/validate_mannual.py"
  "scripts/deployment/futu_ui_guard.sh|$MON_DIR/futu_ui_guard.sh"
  "scripts/deployment/hotparam_cli.py|$MON_DIR/hotparam_cli.py"
  "scripts/check_yaml_dupkeys.py|$MON_DIR/check_yaml_dupkeys.py"
  "scripts/deployment/check_strategy_uniqueness.py|$MON_DIR/check_strategy_uniqueness.py"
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

# --apply 前强制仓内预检 + 全部本地映射文件存在性检查 (任何 SSH/SCP 之前)
if [[ "$APPLY" == "1" || "${SYNC_OPS_PRECHECK_ONLY:-0}" == "1" ]]; then
  precheck_repo_scripts || exit 3
  for m in "${MAPPINGS[@]}"; do
    l="${m%%|*}"
    if [[ "$l" == __ABS__* ]]; then l="${l#__ABS__}"; else l="$REPO_ROOT/$l"; fi
    [[ -f "$l" ]] || { echo "ERROR: local file missing before apply: $l" >&2; exit 3; }
  done
  if [[ "${SYNC_OPS_PRECHECK_ONLY:-0}" == "1" ]]; then
    echo "Precheck OK (no sync performed)"
    exit 0
  fi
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
