#!/usr/bin/env bash
# build.sh — 用与线上 traders/libTraderEsunny.so 相同的基线头文件编译 esunny_cleanup
#
# 为什么必须隔离头文件:
#   本仓库开发分支的 Includes/ITraderApi.h 可能含有尚未部署到期权的虚函数（如 RFQ），
#   直接 -I src/ 编译会使 ITraderApi / ITraderSpi 虚表槽位与线上 libTraderEsunny.so 错位，
#   运行期回调错位或调用错函数直接段错误（2026-12-22 实测踩坑）。
#   本脚本用 `git archive <GIT_REF>` 把 Includes/Share/FasterLibs 解到独立临时目录，
#   编译时仅以该目录为 include 根，并在编译前用 nm 校验 quoteInsertRfq 特征是否与远端 .so 匹配。
#
# 用法:
#   ./build.sh [GIT_REF] [OUT_DIR]
#   环境变量:
#     RUNNER_DIST     目标机 Runner 部署目录（写入二进制 rpath），默认 /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu
#     HOST_LIB_DIR    本机用于链接与 ABI 预检的库目录（含 libWtShareHelper.so 及 traders/libTraderEsunny.so），
#                     默认等于 RUNNER_DIST（在部署机上本地编译时无需设置；在开发机交叉预编译时指向存放远端库的目录）
#     CXX          编译器（默认 g++）
#     FORCE=1      跳过 vtable 特征预检（仅在确认 ITraderApi 虚表未变时使用）
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

GIT_REF="${1:-26f7b758}"
OUT_DIR="${2:-$SCRIPT_DIR/build}"
RUNNER_DIST="${RUNNER_DIST:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}"
CXX="${CXX:-g++}"

if [ ! -d "$REPO_ROOT/.git" ] && ! git -C "$REPO_ROOT" rev-parse --git-dir >/dev/null 2>&1; then
  echo "ERROR: $REPO_ROOT is not a git repo" >&2
  exit 1
fi

HOST_LIB_DIR="${HOST_LIB_DIR:-$RUNNER_DIST}"
TRADER_SO="$HOST_LIB_DIR/traders/libTraderEsunny.so"
if [ ! -f "$TRADER_SO" ]; then
  echo "ERROR: libTraderEsunny.so not found at $TRADER_SO (set RUNNER_DIST on target, or HOST_LIB_DIR for cross-build)" >&2
  exit 1
fi

TMP_HDR="$(mktemp -d /tmp/es_clean_hdr.XXXXXX)"
trap 'rm -rf "$TMP_HDR"' EXIT

echo "[build] extracting src/Includes, src/Share, src/FasterLibs from git ref $GIT_REF ..."
git -C "$REPO_ROOT" archive "$GIT_REF" src/Includes src/Share src/FasterLibs | tar -x --strip-components=1 -C "$TMP_HDR"

# vtable 特征一致性预检：基线 26f7b758 的 ITraderApi 无 quoteInsertRfq，远端 .so 也不应有该导出
HDR_HAS_RFQ=$(grep -c "quoteInsertRfq" "$TMP_HDR/Includes/ITraderApi.h" || true)
SO_HAS_RFQ=$(nm -D -C "$TRADER_SO" 2>/dev/null | grep -c "quoteInsertRfq" || true)
echo "[build] ABI precheck: header quoteInsertRfq refs=$HDR_HAS_RFQ, libTraderEsunny.so symbols=$SO_HAS_RFQ"
if [ "${FORCE:-0}" != "1" ] && { [ "$HDR_HAS_RFQ" -eq 0 ] && [ "$SO_HAS_RFQ" -gt 0 ] || [ "$HDR_HAS_RFQ" -gt 0 ] && [ "$SO_HAS_RFQ" -eq 0 ]; }; then
  echo "ERROR: ITraderApi vtable mismatch between header ref ($GIT_REF) and $TRADER_SO!" >&2
  echo "       Re-run with the exact git ref that built remote libTraderEsunny.so: ./build.sh <REF>" >&2
  exit 2
fi

mkdir -p "$OUT_DIR"
echo "[build] compiling with isolated headers from $TMP_HDR ..."
"$CXX" -std=c++17 -O2 -w \
  -I"$TMP_HDR" \
  "$SCRIPT_DIR/esunny_cleanup.cpp" \
  -o "$OUT_DIR/esunny_cleanup" \
  -L"$HOST_LIB_DIR" -lWtShareHelper -ldl -lpthread \
  -Wl,-rpath,"$RUNNER_DIST" -Wl,-rpath,"$RUNNER_DIST/traders"

if LD_LIBRARY_PATH="$HOST_LIB_DIR:${LD_LIBRARY_PATH:-}" ldd "$OUT_DIR/esunny_cleanup" | grep -q "not found"; then
  echo "ERROR: unresolved shared libraries:" >&2
  LD_LIBRARY_PATH="$HOST_LIB_DIR:${LD_LIBRARY_PATH:-}" ldd "$OUT_DIR/esunny_cleanup" | grep "not found" >&2
  exit 3
fi
chmod +x "$OUT_DIR/esunny_cleanup"
echo "[build] OK -> $OUT_DIR/esunny_cleanup"
