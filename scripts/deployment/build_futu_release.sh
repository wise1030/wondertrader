#!/usr/bin/env bash
# build_futu_release.sh — Linux 原生文件系统全量构建 5 件套 + 防呆打包 (+ 可选停机原子部署)
#
# 核心纪律 (CORE-04 / §5.5):
#   1. 构建工作目录必须在 Linux 原生文件系统: 路径在 /mnt 下或文件系统为 drvfs/9p 直接拒绝
#      (drvfs/WSL 时间戳不可靠, make 增量混编会产出混合布局 .o 导致玄学 ABI 故障)。
#   2. rsync 干净拷贝 src/ 到独立工作目录, cmake 显式 Release 全量构建同批产物。
#   3. 输出到独立 staging 目录 (--out 必须不存在或为空目录), **绝不原地覆盖运行中的生产 $DIST**。
#   4. 可选部署模式 (--deploy-dist ... --confirm-stopped-deploy): 必须先确认 `pgrep -x WtUftRunner` 为空
#      (停机状态, 复查两次), 备份旧文件到 `bak_<时间戳>/`, 再以「同目录复制 `.new_release` 临时名 + mv 原子 rename」
#      落盘, 绝不 `cp` 原地覆盖运行 inode。脚本本身不自动启动 Runner。
#   5. 生成 manifest.json / MANIFEST.md: git commit、构建时间、编译器版本、CXXFLAGS、5 件套 sha256 与映射、
#      ABI/vtable 槽位警示 (不可分单库回滚/混用)。
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

WORKDIR=""
OUT_DIR=""
REPO_ROOT="$DEFAULT_REPO_ROOT"
JOBS=2
DEPLOY_DIST=""
CONFIRM_STOPPED=0

print_usage() {
  cat <<'EOF'
Usage: build_futu_release.sh --workdir <native_build_dir> --out <empty_staging_dir> [options]

必填:
  --workdir DIR     构建工作目录 (必须在 Linux 原生文件系统; 在 /mnt/ 下或 drvfs/9p 直接拒绝)
  --out DIR         输出 staging 目录 (不存在则创建, 已存在则必须为空; 绝不指向运行中的生产目录)

可选:
  --repo-root DIR   仓库根目录 (含 src/CMakeLists.txt; 默认按脚本位置 ../.. 推导)
  --jobs N          并行编译数 (默认 2; 大内存机器可调大)
  --deploy-dist DIR 可选部署目标 (自包含 Runner 根目录, 如 .../dist/WtRunnerFutu)
  --confirm-stopped-deploy  部署模式必需确认开关; 仅当 pgrep -x WtUftRunner 为空时才原子替换落盘
  -h, --help        打印本帮助并退出

包内统一布局 (与生产自包含 $DIST 相对路径一一对应):
  WtUftRunner                 <- bin/WtUftRunner/WtUftRunner
  libWtUftCore.so             <- bin/libWtUftCore.so
  uft/libWtFutuCore.so        <- bin/WtUftRunner/futu/libWtFutuCore.so
  traders/libTraderEsunny.so  <- bin/libTraderEsunny.so (或 bin/WtUftRunner/traders/)
  parsers/libParserEsunny.so  <- bin/libParserEsunny.so (或 bin/WtUftRunner/parsers/)
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --workdir) WORKDIR="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --repo-root) REPO_ROOT="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --deploy-dist) DEPLOY_DIST="$2"; shift 2 ;;
    --confirm-stopped-deploy) CONFIRM_STOPPED=1; shift ;;
    -h|--help) print_usage; exit 0 ;;
    *) echo "ERROR: unknown arg: $1" >&2; print_usage >&2; exit 2 ;;
  esac
done

[[ -n "$WORKDIR" && -n "$OUT_DIR" ]] || { echo "ERROR: --workdir and --out are required" >&2; print_usage >&2; exit 2; }
[[ -f "$REPO_ROOT/src/CMakeLists.txt" ]] || { echo "ERROR: invalid --repo-root (no src/CMakeLists.txt): $REPO_ROOT" >&2; exit 2; }
command -v rsync >/dev/null 2>&1 || { echo "ERROR: rsync is required" >&2; exit 2; }
command -v cmake >/dev/null 2>&1 || { echo "ERROR: cmake is required" >&2; exit 2; }
command -v python3 >/dev/null 2>&1 || { echo "ERROR: python3 is required" >&2; exit 2; }

# 1. 原生文件系统检查 (/mnt 字符串预检在 mkdir 之前, 绝不在 /mnt 创建任何测试/构建目录)
case "$WORKDIR" in
  /mnt|/mnt/*) echo "ERROR: --workdir must be on Linux native fs, /mnt is forbidden (drvfs timestamp hazard): $WORKDIR" >&2; exit 2 ;;
esac
mkdir -p "$WORKDIR"
WORK_ABS="$(cd "$WORKDIR" && pwd -P)"
case "$WORK_ABS" in
  /mnt|/mnt/*) echo "ERROR: --workdir must be on Linux native fs, /mnt is forbidden (drvfs timestamp hazard): $WORK_ABS" >&2; exit 2 ;;
esac
FS_TYPE="$(df -P -T "$WORK_ABS" 2>/dev/null | awk 'NR==2{print $2}' || true)"
case "$FS_TYPE" in
  drvfs|9p|fuse.*|fuse) echo "ERROR: --workdir filesystem '$FS_TYPE' is not native Linux fs: $WORK_ABS" >&2; exit 2 ;;
esac
echo "[build] workdir=$WORK_ABS fs_type=${FS_TYPE:-unknown} (native fs OK)"

# 2. staging 输出目录检查 (必须不存在或为空, 防原地覆盖)
if [[ -e "$OUT_DIR" ]]; then
  [[ -d "$OUT_DIR" ]] || { echo "ERROR: --out exists and is not a directory: $OUT_DIR" >&2; exit 2; }
  if [[ -n "$(find "$OUT_DIR" -mindepth 1 -print -quit 2>/dev/null)" ]]; then
    echo "ERROR: --out directory is not empty (refuse to overwrite): $OUT_DIR" >&2
    exit 2
  fi
else
  mkdir -p "$OUT_DIR"
fi
OUT_ABS="$(cd "$OUT_DIR" && pwd -P)"
case "$OUT_ABS" in
  "$WORK_ABS/src"|"$WORK_ABS/src"/*) echo "ERROR: --out cannot be inside source copy" >&2; exit 2 ;;
esac

# 部署参数前置校验 (先做只读校验, 通过后再花时间编译)
if [[ -n "$DEPLOY_DIST" ]]; then
  [[ "$CONFIRM_STOPPED" == "1" ]] || { echo "ERROR: --deploy-dist requires --confirm-stopped-deploy" >&2; exit 2; }
  [[ -d "$DEPLOY_DIST" ]] || { echo "ERROR: --deploy-dist not a directory: $DEPLOY_DIST" >&2; exit 2; }
  DEPLOY_ABS="$(cd "$DEPLOY_DIST" && pwd -P)"
  if [[ "$OUT_ABS" == "$DEPLOY_ABS" || "$OUT_ABS" == "$DEPLOY_ABS"/* ]]; then
    echo "ERROR: staging --out must not be inside --deploy-dist" >&2
    exit 2
  fi
fi

# 3. 干净 rsync 源码 + Release 构建
SRC_COPY="$WORK_ABS/src"
BUILD_DIR="$WORK_ABS/build"
mkdir -p "$SRC_COPY"
echo "[build] rsync src/ -> $SRC_COPY (exclude build_*, build, .git) ..."
rsync -a --delete --exclude='build_*' --exclude='build' --exclude='.git' "$REPO_ROOT/src/" "$SRC_COPY/"

echo "[build] cmake configure Release ..."
cmake -S "$SRC_COPY" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release

# 核对目标名 (先打印 target help 供核对; 实际构建失败也会硬退出)
echo "[build] available relevant targets from target help:"
cmake --build "$BUILD_DIR" --target help 2>/dev/null | grep -E "WtUftRunner|WtUftCore|WtFutuCore|TraderEsunny|ParserEsunny" || true

# 核心 5 件套目标 + TraderCTP/ParserCTP (WtUftRunner POST_BUILD 会从 bin 拷贝它们, 见 src/WtUftRunner/CMakeLists.txt:58-65)
BUILD_TARGETS=(WtUftCore TraderEsunny ParserEsunny TraderCTP ParserCTP WtFutuCore WtUftRunner)
for t in "${BUILD_TARGETS[@]}"; do
  echo "[build] building target $t (-j $JOBS) ..."
  cmake --build "$BUILD_DIR" --target "$t" -j "$JOBS"
done

# 4. 收集 5 件套到统一包内布局
BIN_DIR="$BUILD_DIR/build_x64/Release/bin"
if [[ ! -d "$BIN_DIR" ]]; then
  BIN_DIR="$(find "$BUILD_DIR" -maxdepth 5 -type d -name bin -path '*/Release/bin' | head -1)"
fi
[[ -d "$BIN_DIR" ]] || { echo "ERROR: cannot locate Release bin output dir under $BUILD_DIR" >&2; exit 1; }

find_artifact() {
  local name="$1"; shift
  local cand
  for cand in "$@"; do
    if [[ -f "$cand" ]]; then
      echo "$cand"
      return 0
    fi
  done
  cand="$(find "$BUILD_DIR" -type f -name "$name" ! -path '*/CMakeFiles/*' 2>/dev/null | head -1 || true)"
  [[ -n "$cand" ]] && { echo "$cand"; return 0; }
  return 1
}

P_WT_UFT_RUNNER="$(find_artifact WtUftRunner "$BIN_DIR/WtUftRunner/WtUftRunner")" || { echo "ERROR: WtUftRunner binary missing" >&2; exit 1; }
P_WT_UFT_CORE="$(find_artifact libWtUftCore.so "$BIN_DIR/libWtUftCore.so")" || { echo "ERROR: libWtUftCore.so missing" >&2; exit 1; }
P_WT_FUTU_CORE="$(find_artifact libWtFutuCore.so "$BIN_DIR/WtUftRunner/futu/libWtFutuCore.so" "$BIN_DIR/uft/libWtFutuCore.so")" || { echo "ERROR: libWtFutuCore.so missing" >&2; exit 1; }
P_TRADER_ES="$(find_artifact libTraderEsunny.so "$BIN_DIR/libTraderEsunny.so" "$BIN_DIR/WtUftRunner/traders/libTraderEsunny.so")" || { echo "ERROR: libTraderEsunny.so missing" >&2; exit 1; }
P_PARSER_ES="$(find_artifact libParserEsunny.so "$BIN_DIR/libParserEsunny.so" "$BIN_DIR/WtUftRunner/parsers/libParserEsunny.so")" || { echo "ERROR: libParserEsunny.so missing" >&2; exit 1; }

mkdir -p "$OUT_ABS/uft" "$OUT_ABS/traders" "$OUT_ABS/parsers"
cp -a "$P_WT_UFT_RUNNER" "$OUT_ABS/WtUftRunner"
cp -a "$P_WT_UFT_CORE" "$OUT_ABS/libWtUftCore.so"
cp -a "$P_WT_FUTU_CORE" "$OUT_ABS/uft/libWtFutuCore.so"
cp -a "$P_TRADER_ES" "$OUT_ABS/traders/libTraderEsunny.so"
cp -a "$P_PARSER_ES" "$OUT_ABS/parsers/libParserEsunny.so"
chmod 755 "$OUT_ABS/WtUftRunner"

# 5. RPATH 处理 (.so -> $ORIGIN:$ORIGIN/..; 无 patchelf 跳过并写警告)
PATCHELF_APPLIED=0
if command -v patchelf >/dev/null 2>&1; then
  for so_rel in libWtUftCore.so uft/libWtFutuCore.so traders/libTraderEsunny.so parsers/libParserEsunny.so; do
    patchelf --set-rpath '$ORIGIN:$ORIGIN/..' "$OUT_ABS/$so_rel"
  done
  PATCHELF_APPLIED=1
  echo "[build] patchelf RPATH set to \$ORIGIN:\$ORIGIN/.. on package .so files"
else
  echo "WARN: 'patchelf' not installed — skipped setting .so RPATH; ensure runtime LD_LIBRARY_PATH/start.sh covers root, parsers, traders, uft" >&2
fi

# 6. manifest.json 与 MANIFEST.md
GIT_COMMIT="$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
GIT_DIRTY="$(git -C "$REPO_ROOT" status --porcelain 2>/dev/null | head -1 || true)"
if [[ -n "$GIT_DIRTY" ]]; then GIT_DIRTY_FLAG=true; else GIT_DIRTY_FLAG=false; fi

CMAKE_CXX_COMPILER="$(grep '^CMAKE_CXX_COMPILER:' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null | cut -d= -f2 || true)"
CMAKE_CXX_COMPILER="${CMAKE_CXX_COMPILER:-${CXX:-g++}}"
COMPILER_VER="$("$CMAKE_CXX_COMPILER" --version 2>/dev/null | head -1 || true)"
CXXFLAGS_EFFECTIVE="${CXXFLAGS:-} $(grep -E '^CMAKE_CXX_FLAGS(:|_RELEASE:)' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null | tr '\n' ' ' || true)"

BF_SRC_MAP="WtUftRunner|$P_WT_UFT_RUNNER
libWtUftCore.so|$P_WT_UFT_CORE
uft/libWtFutuCore.so|$P_WT_FUTU_CORE
traders/libTraderEsunny.so|$P_TRADER_ES
parsers/libParserEsunny.so|$P_PARSER_ES" \
BF_WORK_ABS="$WORK_ABS" BF_OUT_ABS="$OUT_ABS" BF_GIT_COMMIT="$GIT_COMMIT" BF_GIT_DIRTY="$GIT_DIRTY_FLAG" \
BF_COMPILER_VER="$COMPILER_VER" BF_CXXFLAGS="$CXXFLAGS_EFFECTIVE" \
PATCHELF_APPLIED="$PATCHELF_APPLIED" \
python3 - <<'PYEOF'
import hashlib
import json
import os
from datetime import datetime, timezone

out_abs = os.environ["BF_OUT_ABS"]
source_map = {}
for line in os.environ.get("BF_SRC_MAP", "").splitlines():
    if "|" in line:
        k, v = line.split("|", 1)
        source_map[k.strip()] = v.strip()

items = [
    ("WtUftRunner", "WtUftRunner", "主机可执行程序 (与引擎同批 Release 构建)"),
    ("libWtUftCore.so", "libWtUftCore.so", "UFT 引擎共享库 (生产在根目录, 不在 uft/)"),
    ("uft/libWtFutuCore.so", "uft/libWtFutuCore.so", "期货策略插件 (生产在 uft/ 子目录)"),
    ("traders/libTraderEsunny.so", "traders/libTraderEsunny.so", "易盛交易网关插件"),
    ("parsers/libParserEsunny.so", "parsers/libParserEsunny.so", "易盛行情网关插件"),
]

manifest_files = []
for rel, dist_rel, desc in items:
    p = os.path.join(out_abs, rel)
    with open(p, "rb") as f:
        data = f.read()
    manifest_files.append({
        "package_path": rel,
        "dist_relative_path": dist_rel,
        "source_build_path": source_map.get(rel, ""),
        "sha256": hashlib.sha256(data).hexdigest(),
        "size_bytes": len(data),
        "description": desc,
    })

red_warning = (
    "不可分单库回滚/混用：策略 UftStrategy vtable 含 on_cancel_reject 中间槽、"
    "含 RFQ libTraderEsunny.so 不可配旧 libWtUftCore.so"
)

doc = {
    "git_commit": os.environ["BF_GIT_COMMIT"],
    "git_dirty": os.environ["BF_GIT_DIRTY"] == "True",
    "build_time_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "build_time_local": datetime.now().astimezone().isoformat(),
    "build_workdir": os.environ["BF_WORK_ABS"],
    "compiler": os.environ["BF_COMPILER_VER"],
    "cxxflags": os.environ["BF_CXXFLAGS"].strip(),
    "cmake_build_type": "Release",
    "patchelf_applied": os.environ.get("PATCHELF_APPLIED", "0") == "1",
    "files": manifest_files,
    "abi_vtable_notes": {
        "note_on__ZTV_and_sizeof": (
            "本 manifest 记录二进制 sha256 与槽位口径备注, 不伪造跨编译器固定 sizeof 数值: "
            "类大小 sizeof 与 _ZTV 虚表槽偏移随成员增删/虚函数插槽位置改变; 判断 ABI 兼容须同树 Release 全量编译, "
            "并以 _ZTV 符号表槽顺序和成员布局为准 (不可仅比导出函数符号)。"
        ),
        "UftStrategy_vtable": "策略接口 UftStrategy vtable 含 on_cancel_reject 中间插入槽 — 中间插槽会使其后所有虚函数槽位整体移位, WtUftRunner/WtUftCore/WtFutuCore 任一两边不一致即错调函数。",
        "ITraderSpi_slot18": "ITraderSpi slot 18 (0x90) 为 onRtnRfq: 含 RFQ 的 libTraderEsunny.so 会在 OnRtnEnquiry 回调 slot 18; 若配旧 ITraderSpi (18 槽) 的调用方 SPI 实现会越界。",
    },
    "red_warning": red_warning,
    "WARNING_RED": "!!! " + red_warning + " !!!",
}

with open(os.path.join(out_abs, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(doc, f, ensure_ascii=False, indent=2)

lines = [
    "# Futu Release Build Manifest",
    "",
    f"- **红字警告**: **{red_warning}**",
    f"- git commit: `{doc['git_commit']}` (dirty={doc['git_dirty']})",
    f"- build time: `{doc['build_time_local']}`",
    f"- compiler: `{doc['compiler']}`",
    f"- CXXFLAGS: `{doc['cxxflags']}`",
    f"- patchelf RPATH applied: `{doc['patchelf_applied']}`",
    "",
    "## 包内布局 ↔ 生产 $DIST 映射",
    "",
    "| 包内文件 | 生产相对路径 | sha256 | 字节数 |",
    "|---|---|---|---|",
]
for m in manifest_files:
    lines.append(f"| `{m['package_path']}` | `{m['dist_relative_path']}` | `{m['sha256']}` | {m['size_bytes']} |")
lines += [
    "",
    "## 部署纪律",
    "- 部署前确认 `pgrep -x WtUftRunner` 为空（Runner 已停机）。",
    "- 旧文件备份到 `bak_<时间戳>/`；新文件先复制到目标同目录 `.new_release.*` 再 `mv` 原子替换，绝不原地 `cp` 覆盖运行 inode。",
    "- `libWtUftCore.so` 放根目录，`libWtFutuCore.so` 放 `uft/`；严禁把旧 `libWtUftCore.so` 放进 `uft/` 遮蔽根目录引擎库。",
    "- 脚本不自动启动 Runner；部署后人工用 `monitor/wt_restart.sh` 启动并做登录/审计/单实例验收。",
]
with open(os.path.join(out_abs, "MANIFEST.md"), "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")
print(f"[build] manifest written -> {out_abs}/manifest.json, MANIFEST.md")
PYEOF

echo "[build] staged package ready at: $OUT_ABS"
ls -la "$OUT_ABS" "$OUT_ABS/uft" "$OUT_ABS/traders" "$OUT_ABS/parsers"

# 7. 可选部署模式: 停机确认 + 备份 + .new 原子替换
if [[ -n "$DEPLOY_DIST" ]]; then
  [[ "$CONFIRM_STOPPED" == "1" ]] || { echo "ERROR: deploy mode aborted: --confirm-stopped-deploy missing" >&2; exit 2; }
  PIDS_NOW="$(pgrep -x WtUftRunner 2>/dev/null || true)"
  if [[ -n "$PIDS_NOW" ]]; then
    echo "ERROR: deploy refused — WtUftRunner is running (PIDs: $PIDS_NOW). Stop Runner first." >&2
    exit 3
  fi
  sleep 1
  PIDS_NOW="$(pgrep -x WtUftRunner 2>/dev/null || true)"
  if [[ -n "$PIDS_NOW" ]]; then
    echo "ERROR: deploy refused — WtUftRunner started during check (PIDs: $PIDS_NOW)." >&2
    exit 3
  fi

  BAK_DIR="$DEPLOY_ABS/bak_$(date +%Y%m%d_%H%M%S)"
  mkdir -p "$BAK_DIR"
  cp -a "$OUT_ABS/manifest.json" "$BAK_DIR/release_manifest.json"
  echo "[deploy] backup dir: $BAK_DIR"

  REL_FILES=(WtUftRunner libWtUftCore.so uft/libWtFutuCore.so traders/libTraderEsunny.so parsers/libParserEsunny.so)
  for rel in "${REL_FILES[@]}"; do
    dst="$DEPLOY_ABS/$rel"
    mkdir -p "$(dirname "$dst")" "$(dirname "$BAK_DIR/$rel")"
    if [[ -e "$dst" ]]; then
      cp -a "$dst" "$BAK_DIR/$rel"
    fi
    # 同目录临时文件 + mv 同文件系统原子 rename (绝不 cp 原地覆盖运行 inode)
    tmp_dst="$dst.new_release.$$"
    cp "$OUT_ABS/$rel" "$tmp_dst"
    chmod 755 "$tmp_dst"
    mv -f "$tmp_dst" "$dst"
    echo "[deploy] atomically replaced $dst (backup in $BAK_DIR)"
  done
  echo "[deploy] DONE (Runner left STOPPED). Start manually via monitor/wt_restart.sh and run health checks."
fi
