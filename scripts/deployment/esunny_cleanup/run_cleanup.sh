#!/usr/bin/env bash
# run_cleanup.sh — esunny_cleanup 安全编排包装（防互踢、防自动误重启、失败关闭）
#
# 适用场景（生产清场，须经人工确认）:
#   - check   只读查询当前账户持仓与在场挂单（同样要求 Runner 已停机，防会话互踢）
#   - cancel  撤掉全账户全部在场挂单（含旧进程孤儿挂单）后退出
#   - clean   先撤全账户在场挂单，再把指定合约柜台净仓平到目标净仓，达标且挂单为 0 后输出 CLEAN_OK
#
# 用法示例:
#   # 1) Runner 运行中: 拒绝执行（防止同账号互踢）
#   ./run_cleanup.sh --mode check
#
#   # 2) 明确授权短暂停机并查询，完成后不自动重启
#   ./run_cleanup.sh --mode check --stop-runner
#
#   # 3) 授权停机 → 全撤挂单 + MA701/MA705 平到净 0 → 校验 CLEAN_OK 后才自动重启 Runner
#   ./run_cleanup.sh --mode clean --stop-runner --restart --yes \
#       --spec CZCE.MA701:3426:0 --spec CZCE.MA705:2988:0
#
#   # 4) Runner 已被外部脚本停掉，只清场、不重启（留给人工检查后手动 wt_restart.sh）
#   ./run_cleanup.sh --mode cancel --yes
#
# 参数:
#   --bin <path>        esunny_cleanup 可执行文件路径
#                       （默认依次找 $MON/esunny_cleanup/esunny_cleanup、脚本目录 build/esunny_cleanup）
#   --dist <dir>        Runner 自包含部署目录（默认 /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu）
#   --restart-script <p> 重启脚本路径（默认 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh）
set -euo pipefail

DIST="/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu"
RESTART_SCRIPT="/home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN=""
MODE="check"
DO_STOP=0
DO_RESTART=0
ASSUME_YES=0
BAND=""
SPECS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) MODE="$2"; shift 2 ;;
    --spec) SPECS+=("$2"); shift 2 ;;
    --band) BAND="$2"; shift 2 ;;
    --bin) BIN="$2"; shift 2 ;;
    --dist) DIST="$2"; shift 2 ;;
    --restart-script) RESTART_SCRIPT="$2"; shift 2 ;;
    --stop-runner) DO_STOP=1; shift ;;
    --restart) DO_RESTART=1; shift ;;
    --yes) ASSUME_YES=1; shift ;;
    -h|--help) sed -n '1,35p' "$0"; exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$BIN" ]]; then
  MON="$(cd "$DIST/../monitor" 2>/dev/null && pwd || echo /home/ubuntu/projects/wondertrader/dist/monitor)"
  if [[ -x "$MON/esunny_cleanup/esunny_cleanup" ]]; then
    BIN="$MON/esunny_cleanup/esunny_cleanup"
  else
    BIN="$SCRIPT_DIR/build/esunny_cleanup"
  fi
fi
[[ -x "$BIN" ]] || { echo "ERROR: esunny_cleanup binary not found/executable at $BIN (build with build.sh first)" >&2; exit 2; }
[[ -d "$DIST/traders" ]] || { echo "ERROR: invalid --dist $DIST (no traders/ subdir)" >&2; exit 2; }

# 用精确进程名 pgrep -x WtUftRunner 判断，绝不用会被脚本自身命令行匹配到的 pkill -f 字面量
runner_pids() { pgrep -x WtUftRunner || true; }

PIDS="$(runner_pids)"
if [[ -n "$PIDS" ]]; then
  if [[ "$DO_STOP" != "1" ]]; then
    echo "REFUSE: WtUftRunner is running (PIDs: $PIDS)." >&2
    echo "        Running esunny_cleanup concurrently will kick trading sessions!" >&2
    echo "        Pass --stop-runner explicitly to stop it first." >&2
    exit 10
  fi
  echo "[stop] stopping WtUftRunner PIDs: $PIDS"
  kill $PIDS 2>/dev/null || true
  for _ in $(seq 1 16); do
    sleep 0.5
    PIDS="$(runner_pids)"
    [[ -z "$PIDS" ]] && break
  done
  PIDS="$(runner_pids)"
  if [[ -n "$PIDS" ]]; then
    echo "[stop] SIGKILL remaining: $PIDS"
    kill -9 $PIDS 2>/dev/null || true
    sleep 1
  fi
fi

if [[ -n "$(runner_pids)" ]]; then
  echo "ERROR: WtUftRunner still running after stop attempt, aborting before touching Esunny session." >&2
  exit 11
fi

if [[ "$MODE" != "check" && "$ASSUME_YES" != "1" ]]; then
  echo "REFUSE: mode '$MODE' modifies orders/positions; pass --yes to confirm." >&2
  exit 12
fi

LOG_DIR="${CLEANUP_LOG_DIR:-/tmp/es_cleanup_runs}"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/run_$(date +%Y%m%d_%H%M%S)_$$.log"

CMD=("$BIN" "$MODE")
if [[ -n "$BAND" ]]; then CMD+=(--band "$BAND"); fi
if [[ "$MODE" == "clean" ]]; then
  # 仅按用户显式传入的 --spec 执行 clean 目标; 按用户裁定不加持仓匹配 (柜台净仓==本地 membin) 硬闸。
  [[ ${#SPECS[@]} -gt 0 ]] || { echo "ERROR: --mode clean requires at least one --spec EXCH.CODE:REF:TARGET_NET" >&2; exit 2; }
  CMD+=("${SPECS[@]}")
fi

# 超时包装: 防 esunny_cleanup 挂死导致 Runner 永远停机无人管。
# timeout 超时退出码 124 (TERM 后超时) 或 137 (-k 后 SIGKILL) 均非 0, 会走下方 SUCCESS!=1 fail-safe 退出 20 而不重启。
TIMEOUT_SEC="${CLEANUP_TIMEOUT_SEC:-120}"
KILL_AFTER_SEC="${CLEANUP_KILL_AFTER_SEC:-5}"
TIMEOUT_CMD=()
if command -v timeout >/dev/null 2>&1; then
  TIMEOUT_CMD=(timeout -k "${KILL_AFTER_SEC}s" "${TIMEOUT_SEC}s")
else
  echo "WARN: 'timeout' command not found; running without timeout guard (install coreutils)" >&2
fi

echo "[run] $(date '+%F %T') executing: ${TIMEOUT_CMD[*]} ${CMD[*]} (cwd=$DIST, log=$LOG, timeout=${TIMEOUT_SEC}s kill-after=${KILL_AFTER_SEC}s)"
set +e
(
  cd "$DIST"
  export LD_LIBRARY_PATH="$DIST:$DIST/traders:$DIST/uft:${LD_LIBRARY_PATH:-}"
  "${TIMEOUT_CMD[@]}" "${CMD[@]}"
) > "$LOG" 2>&1
RC=$?
set -e

cat "$LOG"
echo "[run] exit code=$RC log=$LOG"

# 失败关闭：只有明确成功标记 + 退出码 0 且 Runner 当前停机时才允许 --restart
SUCCESS=0
if [[ "$RC" == "0" ]]; then
  if [[ "$MODE" == "check" ]] && grep -q "CHECK_DONE" "$LOG"; then SUCCESS=1; fi
  if [[ "$MODE" == "cancel" ]] && grep -q "^CANCEL_OK$" "$LOG"; then SUCCESS=1; fi
  if [[ "$MODE" == "clean" ]] && grep -q "^CLEAN_OK$" "$LOG"; then SUCCESS=1; fi
fi

if [[ "$SUCCESS" != "1" ]]; then
  echo "FAIL-SAFE: cleanup did not verify OK — NOT restarting Runner. Inspect $LOG and positions manually." >&2
  exit 20
fi

if [[ "$DO_RESTART" == "1" ]]; then
  [[ -x "$RESTART_SCRIPT" ]] || { echo "ERROR: restart script not executable: $RESTART_SCRIPT" >&2; exit 21; }
  echo "[restart] running $RESTART_SCRIPT ..."
  bash "$RESTART_SCRIPT"
else
  echo "[done] cleanup OK; Runner left STOPPED as requested (--restart not given). Start manually via wt_restart.sh when ready."
fi
