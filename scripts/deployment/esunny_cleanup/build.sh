#!/usr/bin/env bash
# build.sh — 用与线上 traders/libTraderEsunny.so 相同的基线头文件编译 esunny_cleanup
#
# 为什么必须隔离头文件:
#   本仓库开发分支的 Includes/ITraderApi.h 含有 RFQ 虚函数。本脚本用 `git archive <GIT_REF>` (默认基线
#   26f7b758) 把 Includes/Share/FasterLibs 解到独立临时目录, 仅以该目录为 include 根编译。
#
# ABI 风险的真实方向 (复核纠偏, 原 `nm -D quoteInsertRfq` 预检方向错误已删除):
#   - `quoteInsertRfq` 是 ITraderApi (插件/工具主动调 API 方向) 末尾追加的虚函数槽: 工具只调旧槽
#     (orderInsert 等), ITraderApi 末尾加虚函数不会改变旧槽偏移, 所以 `nm -D` 查不到/查得到
#     `quoteInsertRfq` 导出符号根本不能证明 ITraderApi 旧槽错位, 更不能保护回调方向。
#   - 真正的崩溃风险在**清场工具实现的 `ITraderSpi` vtable 槽数 vs 运行插件回调调用槽** (回调是插件调工具!):
#       `ITraderSpi` slot 18 (偏移 0x90 = 18*8) 是新增的 `onRtnRfq(const WTSRfqInfo*)`
#       (HEAD ITraderApi.h 共 19 槽 0..18; 基线 26f7b758 只有 18 槽 0..17)。
#     若清场工具用 26f7b758 头编译 → 工具 `Spi` vtable 只有 18 槽 (0..17, 无 slot 18);
#     而运行插件 `libTraderEsunny.so` 若编译自含 RFQ 的版本, 其 `TraderEsunny::OnRtnEnquiry` 末尾
#     会执行 `m_Sink->onRtnRfq(&rfq)` (源码 `TraderEsunny.cpp:2314`, 紧接日志 `"OnRtnEnquiry id="` :2312) —
#     反汇编即读取 vtable `0x90(%rax)` 并调用: 在 18 槽工具 vtable 上越界取函数指针 → 野跳转/段错误!
#     反之基线 26f7b758 的 `OnRtnEnquiry` 是空函数 `{}` (`git show 26f7b758:src/TraderEsunny/TraderEsunny.cpp:2081-2084`),
#     二进制中没有 `"OnRtnEnquiry id="` 字符串, 绝不会调 slot 18。
#   - 正确预检:
#       1) 提取编译所用 `ITraderApi.h` 中 `class ITraderSpi` 块, 统计 virtual 槽数与是否含 `onRtnRfq`;
#       2) 对目标 `libTraderEsunny.so` (即使 stripped 也有效) 用 `strings` 检查 RFQ 版 `OnRtnEnquiry id=` 特征串,
#          并用 `objdump -d` 统计 0x90 槽虚调用/槽加载作旁证打印;
#       3) 一致性断言: 头文件含 `onRtnRfq` 当且仅当目标插件 `.so` 具备 RFQ `OnRtnEnquiry` 特征; 不一致拒绝 build (exit 2)。
#
# 用法:
#   ./build.sh [GIT_REF] [OUT_DIR]
#   环境变量:
#     RUNNER_DIST     目标机 Runner 部署目录（写入二进制 rpath），默认 /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu
#     HOST_LIB_DIR    本机用于链接与 ABI 预检的库目录（含 libWtShareHelper.so 及 traders/libTraderEsunny.so），
#                     默认等于 RUNNER_DIST（在部署机上本地编译时无需设置；在开发机交叉预编译时指向存放远端库的目录）
#     CXX             编译器（默认 g++）
#     FORCE=1         跳过 vtable 特征一致性预检（仅在人工核实 OnRtnEnquiry 不会回调 slot 18 时使用）
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 提取 class ITraderSpi 声明块 (避免把 IOptTraderSpi / ITraderApi 算进去)
itrader_spi_block() {
  local hdr="$1"
  awk '/^class ITraderSpi([^A-Za-z0-9_]|$)/{f=1} f{print} f&&/^};/{exit}' "$hdr"
}

# precheck_spi_abi <ITraderApi.h path> <libTraderEsunny.so path>
# 返回 0 一致通过, 2 不一致拒绝 (FORCE=1 时打印警告放行返回 0)。
precheck_spi_abi() {
  local hdr="$1" so="$2"
  local spi_block hdr_slots hdr_has_rfq so_strings so_has_rfq so_dis so_slot18_evidence
  spi_block="$(itrader_spi_block "$hdr")"
  [[ -n "$spi_block" ]] || { echo "ERROR: cannot find 'class ITraderSpi' block in $hdr" >&2; return 2; }

  hdr_slots="$(printf '%s\n' "$spi_block" | grep -c '^[[:space:]]*virtual ' || true)"
  hdr_has_rfq=0
  printf '%s\n' "$spi_block" | grep -q "onRtnRfq" && hdr_has_rfq=1

  # RFQ 版 OnRtnEnquiry 日志特征串 (位于 m_Sink->onRtnRfq 调用前紧相邻处; 基线 26f7b758 OnRtnEnquiry 为空函数无此串)
  so_strings="$(strings "$so" 2>/dev/null || true)"
  so_has_rfq=0
  if grep -qF "OnRtnEnquiry id=" <<< "$so_strings"; then
    so_has_rfq=1
  fi

  # objdump 旁证: slot 18 偏移 0x90 的虚表槽加载/调用 (仅作诊断输出, 不作硬匹配因编译器可能间接寄存器调用)
  so_slot18_evidence="unavailable"
  if command -v objdump >/dev/null 2>&1; then
    so_dis="$(objdump -d "$so" 2>/dev/null || true)"
    so_slot18_evidence="$(printf '%s\n' "$so_dis" | awk '/call[[:space:]]+\*0x90\(/ {c++} /mov.*0x90\(%r/ {m++} END {printf "direct_call_0x90=%d, mov_0x90_reg=%d", c+0, m+0}')"
  fi

  echo "[build] ABI precheck (ITraderSpi callback direction): header virtual slots=$hdr_slots, header onRtnRfq=$hdr_has_rfq; libTraderEsunny.so RFQ OnRtnEnquiry feature=$so_has_rfq; $so_slot18_evidence"

  if [ "$hdr_has_rfq" != "$so_has_rfq" ]; then
    if [ "${FORCE:-0}" = "1" ]; then
      echo "WARN: FORCE=1 bypassing ITraderSpi ABI mismatch (header onRtnRfq=$hdr_has_rfq vs so feature=$so_has_rfq)!" >&2
      return 0
    fi
    echo "ERROR: ITraderSpi vtable ABI mismatch between header (GIT_REF) and $so!" >&2
    if [ "$hdr_has_rfq" -eq 0 ] && [ "$so_has_rfq" -eq 1 ]; then
      echo "       高危方向: 工具 SPI 只有 $hdr_slots 槽 (0..17, 无 slot 18), 而运行插件 OnRtnEnquiry 会调 slot 18 (0x90) → 回调越界段错误!" >&2
    else
      echo "       基线不一致: 工具头 ITraderSpi 含 onRtnRfq ($hdr_slots 槽), 但目标 libTraderEsunny.so 为无 RFQ 回调的旧基线编译。" >&2
    fi
    echo "       请用编译目标 libTraderEsunny.so 的**同一个 git ref** 重跑: ./build.sh <GIT_REF>" >&2
    echo "       (目标插件含 slot 18 回调时, 编译头的 ITraderSpi 也必须含 onRtnRfq, 让工具 vtable 第 18 槽落到默认空实现。)" >&2
    return 2
  fi
  return 0
}

main() {
  local GIT_REF="${1:-26f7b758}"
  local OUT_DIR="${2:-$SCRIPT_DIR/build}"
  local RUNNER_DIST="${RUNNER_DIST:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}"
  local CXX="${CXX:-g++}"
  local REPO_ROOT
  REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

  if [ ! -d "$REPO_ROOT/.git" ] && ! git -C "$REPO_ROOT" rev-parse --git-dir >/dev/null 2>&1; then
    echo "ERROR: $REPO_ROOT is not a git repo" >&2
    return 1
  fi

  local HOST_LIB_DIR="${HOST_LIB_DIR:-$RUNNER_DIST}"
  local TRADER_SO="$HOST_LIB_DIR/traders/libTraderEsunny.so"
  if [ ! -f "$TRADER_SO" ]; then
    echo "ERROR: libTraderEsunny.so not found at $TRADER_SO (set RUNNER_DIST on target, or HOST_LIB_DIR for cross-build)" >&2
    return 1
  fi

  local TMP_HDR
  TMP_HDR="$(mktemp -d /tmp/es_clean_hdr.XXXXXX)"
  trap 'rm -rf "$TMP_HDR"' EXIT

  echo "[build] extracting src/Includes, src/Share, src/FasterLibs from git ref $GIT_REF ..."
  git -C "$REPO_ROOT" archive "$GIT_REF" src/Includes src/Share src/FasterLibs | tar -x --strip-components=1 -C "$TMP_HDR"

  precheck_spi_abi "$TMP_HDR/Includes/ITraderApi.h" "$TRADER_SO"

  mkdir -p "$OUT_DIR"
  echo "[build] compiling with isolated headers from $TMP_HDR ..."
  "$CXX" -std=c++17 -O2 -w \
    -I"$TMP_HDR" \
    "$SCRIPT_DIR/esunny_cleanup.cpp" \
    -o "$OUT_DIR/esunny_cleanup" \
    -L"$HOST_LIB_DIR" -lWtShareHelper -ldl -lpthread \
    -Wl,-rpath,"$RUNNER_DIST" -Wl,-rpath,"$RUNNER_DIST/traders"

  local ldd_out
  ldd_out="$(LD_LIBRARY_PATH="$HOST_LIB_DIR:${LD_LIBRARY_PATH:-}" ldd "$OUT_DIR/esunny_cleanup" 2>&1 || true)"
  if grep -q "not found" <<< "$ldd_out"; then
    echo "ERROR: unresolved shared libraries:" >&2
    printf '%s\n' "$ldd_out" | grep "not found" >&2 || true
    return 3
  fi
  chmod +x "$OUT_DIR/esunny_cleanup"
  echo "[build] OK -> $OUT_DIR/esunny_cleanup"
}

if [ "${ES_CLEAN_LIB_ONLY:-0}" = "1" ]; then
  return 0 2>/dev/null || exit 0
fi

main "$@"
