#!/usr/bin/env bash
# ============================================================
# deploy-futu.sh — 编译产物 + 配置 + 脚本 → 本地或远程部署
# 【⚠ 布局警告】本脚本面向早期 "共享 bin/ + conf/" 部署布局（默认 ~/projects/wondertrader/futu），
#   并非当前线上自包含目录 /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu 的发布脚本！
#   期货生产发布请按 docs/FUTU_OPS_MANUAL.md §3 执行；运维脚本同步请用同目录 sync_ops_scripts.sh。
# ============================================================
# 从 src/build 编译产物 + 本地生产配置，完整部署到目标环境。
#
# 【基本用法】
#   ./deploy-futu.sh local                         本地 Debug 部署
#   ./deploy-futu.sh remote                        远程 Debug 部署
#   ./deploy-futu.sh remote --release              远程 Release 部署
#   ./deploy-futu.sh remote --with-ctp             远程 + CTP SDK
#   ./deploy-futu.sh remote --release --with-ctp   远程实盘全量
#
# 【自定义目标】
#   ./deploy-futu.sh local --dest /opt/wt/futu
#   ./deploy-futu.sh remote --dest /data/wt/futu
#   ./deploy-futu.sh remote --host ubuntu@10.0.0.1 --dest /home/ubuntu/wt
#
# 【硬阻断与凭据纪律】
#   - 默认直接 exit 1 拒绝执行: 本脚本面向旧 bin/lib/conf 布局, 非原子覆盖 (cp/scp 直接写目标文件),
#     禁止用于自包含 dist/WtRunnerFutu 生产部署! 生产发布请用 scripts/deployment/build_futu_release.sh 或
#     docs/FUTU_OPS_MANUAL.md §3。
#   - 历史参考传 `--i-know-legacy` 时: 必须显式在环境变量 `SSHPASS` 提供密码 (无任何内置密码, 不回显到 ps),
#     强制 Release 编译产物, 并打印非原子覆盖提醒。
#   - 历史 `--pass` 命令行参数仅为兼容保留, 不建议使用 (会留在 shell history / ps); 优先 SSHPASS 环境变量。
# ============================================================
set -euo pipefail

# 硬阻断: 默认拒绝直接执行, 必须在任何编译/目录写入/网络连接之前退出
LEGACY_OK=0
for _a in "$@"; do
    if [[ "$_a" == "--i-know-legacy" ]]; then
        LEGACY_OK=1
    fi
done
if [[ "$LEGACY_OK" != "1" ]]; then
    echo "================================================================" >&2
    echo "DEPRECATED / DISABLED BY DEFAULT: 该脚本面向旧 bin/lib/conf 布局且已废弃," >&2
    echo "禁止用于自包含 dist/WtRunnerFutu 生产部署 (非原子覆盖会破坏运行中进程文件)。" >&2
    echo "生产构建发布请使用: scripts/deployment/build_futu_release.sh (见 docs/FUTU_OPS_MANUAL.md §3)。" >&2
    echo "如需历史参考必须显式传 --i-know-legacy, 并通过环境变量 SSHPASS 显式提供密码。" >&2
    echo "================================================================" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$(dirname "$SCRIPT_DIR")")"

# 默认值 (无任何内置密码)
LOCAL_DEPLOY="/home/wondertrader/futu"
REMOTE_HOST="ubuntu@129.211.5.54"
REMOTE_DEPLOY="/home/ubuntu/projects/wondertrader/futu"
# 仅从显式环境变量 SSHPASS 取密码 (不硬编码)
REMOTE_PASS="${SSHPASS:-}"
BUILD_DIR_OVERRIDE=""

# ============================================================
# 解析参数
# ============================================================
TARGET=""
BUILD_TYPE="release"  # legacy 模式也强制 Release, 杜绝 Debug 上生产
WITH_CTP=false
DEST_OVERRIDE=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        local|remote) TARGET="$1"; shift ;;
        --release|release) BUILD_TYPE="release"; shift ;;
        --i-know-legacy) shift ;;
        --with-ctp) WITH_CTP=true; shift ;;
        --dest) DEST_OVERRIDE="$2"; shift 2 ;;
        --host) REMOTE_HOST="$2"; shift 2 ;;
        --pass) REMOTE_PASS="$2"; shift 2 ;;
        --build-dir) BUILD_DIR_OVERRIDE="$2"; shift 2 ;;
        -h|--help)
            cat << 'EOF'
Usage: deploy-futu.sh --i-know-legacy <local|remote> [options]   [DEPRECATED LEGACY ONLY]

该脚本面向旧 bin/lib/conf 布局且非原子覆盖, 禁止用于生产 dist/WtRunnerFutu!
传 --i-know-legacy 后仍要求显式环境变量 SSHPASS 提供密码, 并强制 Release。

选项:
  --i-know-legacy    确认已知废弃风险 (必需)
  --release          强制 Release (legacy 已强制)
  --with-ctp         附带 CTP 第三方 SDK (行情+交易)
  --dest <path>      部署目标目录
  --host <user@ip>   远程主机 (仅 remote)
  --pass <pwd>       不推荐: 明文密码入命令行; 请用环境变量 SSHPASS
  --build-dir <path> 编译产物根目录
EOF
            exit 0 ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

if [[ -z "${SSHPASS:-}" && -z "$REMOTE_PASS" ]]; then
    echo "ERROR: legacy mode requires explicit password via environment variable SSHPASS (no default/builtin password)." >&2
    exit 1
fi
# 统一通过环境变量传给 sshpass -e, 避免密码出现在 ps 命令行
export SSHPASS="$REMOTE_PASS"

echo "================================================================" >&2
echo "WARNING: 正在以 --i-know-legacy 运行废弃脚本: bin/lib/conf 布局 + 非原子覆盖 (cp/scp 直写目标路径)!" >&2
echo "         不得指向线上自包含 dist/WtRunnerFutu; 线上发布请用 build_futu_release.sh。" >&2
echo "================================================================" >&2

if [[ -z "$TARGET" ]]; then
    echo "Usage: $0 <local|remote> [--release] [--with-ctp] [--dest PATH] [--host HOST] [--pass PASS]"
    echo ""
    echo "  local              部署到本地"
    echo "  remote             部署到远程服务器"
    echo ""
    echo "  --release          Release 编译产物 (默认 Debug)"
    echo "  --with-ctp         附带 CTP SDK"
    echo "  --dest <path>      目标目录 (默认: 本地 $LOCAL_DEPLOY / 远程 $REMOTE_DEPLOY)"
    echo "  --host <user@ip>   远程主机 (默认: $REMOTE_HOST)"
    echo "  --pass <pwd>       SSH 密码 (默认: 内置)"
    echo "  --build-dir <path> 编译产物根目录"
    echo ""
    echo "示例:"
    echo "  $0 local --with-ctp"
    echo "  $0 remote --release --with-ctp"
    echo "  $0 local --dest /opt/wt/futu"
    exit 1
fi

# 确定最终目标目录
if [[ "$TARGET" == "local" ]]; then
    DEPLOY_DEST="${DEST_OVERRIDE:-$LOCAL_DEPLOY}"
else
    DEPLOY_DEST="${DEST_OVERRIDE:-$REMOTE_DEPLOY}"
fi

# ============================================================
# 编译产物目录
# ============================================================
if [[ -n "$BUILD_DIR_OVERRIDE" ]]; then
    BUILD_BIN="$BUILD_DIR_OVERRIDE"
elif [[ "$BUILD_TYPE" == "release" ]]; then
    BUILD_BIN="$PROJECT_ROOT/src/build/build_x64/Release/bin"
else
    BUILD_BIN="$PROJECT_ROOT/src/build/build_x64/Debug/bin"
fi

echo "=== 模式: $BUILD_TYPE | CTP: $WITH_CTP | 目标: $TARGET ==="
echo "=== 目标目录: $DEPLOY_DEST ==="
if [[ "$TARGET" == "remote" ]]; then
    echo "=== 远程主机: $REMOTE_HOST ==="
fi

if [[ ! -d "$BUILD_BIN" ]]; then
    echo "ERROR: 编译产物目录不存在: $BUILD_BIN"
    echo "请先编译: cd $PROJECT_ROOT/src/build && cmake .. && make ..."
    exit 1
fi

# ============================================================
# 1. 收集编译产物
# ============================================================
echo "=== 1/4 验证编译产物 ==="

declare -A BINARIES
BINARIES["bin/WtUftRunner"]="$BUILD_BIN/WtUftRunner/WtUftRunner"
BINARIES["lib/futu/libWtFutuCore.so"]="$BUILD_BIN/WtUftRunner/futu/libWtFutuCore.so"
BINARIES["lib/libWtUftCore.so"]="$BUILD_BIN/libWtUftCore.so"
BINARIES["lib/libWtUftStraFact.so"]="$BUILD_BIN/WtUftRunner/libWtUftStraFact.so"
BINARIES["lib/libWtDataStorage.so"]="$BUILD_BIN/libWtDataStorage.so"
BINARIES["lib/libWtDataStorageAD.so"]="$BUILD_BIN/libWtDataStorageAD.so"
BINARIES["lib/parsers/libParserCTP.so"]="$BUILD_BIN/libParserCTP.so"
BINARIES["lib/traders/libTraderCTP.so"]="$BUILD_BIN/libTraderCTP.so"
# 2026-12-21 治理补齐：生产期货实际使用 Esunny 行情/交易插件，必须与 libWtUftCore.so 同批部署
BINARIES["lib/parsers/libParserEsunny.so"]="$BUILD_BIN/libParserEsunny.so"
BINARIES["lib/traders/libTraderEsunny.so"]="$BUILD_BIN/libTraderEsunny.so"

MISSING=0
for dst in "${!BINARIES[@]}"; do
    src="${BINARIES[$dst]}"
    if [[ ! -f "$src" ]]; then
        echo "  MISSING: $src"
        MISSING=1
    else
        printf "  OK  %-50s (%s)\n" "$(basename "$src")" "$(du -h "$src" | cut -f1)"
    fi
done

# ============================================================
# 2. CTP SDK (可选)
# ============================================================
if $WITH_CTP; then
    echo "=== 2/4 CTP SDK ==="
    CTP_DIR="$PROJECT_ROOT/dist/bin"
    # CTP SDK 有两种命名: 带 lib 前缀和不带
    # ParserCTP.so dlopen 加载 thostmduserapi_se.so (不带 lib 前缀)
    # TraderCTP.so dlopen 加载 thosttraderapi_se.so (不带 lib 前缀)
    declare -A CTP_SDK=(
        ["lib/thosttraderapi_se.so"]="$CTP_DIR/thosttraderapi_se.so"
        ["lib/thostmduserapi_se.so"]="$CTP_DIR/thostmduserapi_se.so"
        ["lib/libthosttraderapi.so"]="$CTP_DIR/libthosttraderapi.so"
        ["lib/libthostmduserapi.so"]="$CTP_DIR/libthostmduserapi.so"
    )
    for dst in "${!CTP_SDK[@]}"; do
        src="${CTP_SDK[$dst]}"
        if [[ -f "$src" ]]; then
            BINARIES["$dst"]="$src"
            printf "  OK  %-50s (%s)\n" "$(basename "$src")" "$(du -h "$src" | cut -f1)"
        else
            echo "  WARN: 缺失 $src"
        fi
    done
fi

if [[ $MISSING -eq 1 ]]; then
    echo "ERROR: 编译产物缺失"
    exit 1
fi

# ============================================================
# 3. 配置文件
# ============================================================
echo "=== 3/4 配置文件 ==="
CONF_SRC="$LOCAL_DEPLOY/conf"

if [[ ! -d "$CONF_SRC" ]]; then
    echo "WARN: 本地配置目录不存在: $CONF_SRC"
    echo "请先执行一次本地部署: $0 local --with-ctp"
else
    echo "  源: $CONF_SRC"
    find "$CONF_SRC" -type f ! -name 'config.yaml' ! -path '*_bak*' -printf "  %P\n" | sort
fi

# ============================================================
# 4. 运维脚本
# ============================================================
echo "=== 4/4 运维脚本 ==="
SCRIPTS_SRC="$LOCAL_DEPLOY/scripts"

if [[ ! -d "$SCRIPTS_SRC" ]]; then
    echo "WARN: 本地脚本目录不存在: $SCRIPTS_SRC"
else
    echo "  源: $SCRIPTS_SRC"
    ls "$SCRIPTS_SRC"/*.sh 2>/dev/null | while read f; do
        echo "  $(basename "$f")"
    done
fi

# ============================================================
# 部署函数
# ============================================================
deploy_to_local() {
    local DEST="$1"
    echo
    echo "=== 本地部署: $DEST ==="

    mkdir -p "$DEST"/{bin,lib/{futu,parsers,traders},conf/common,scripts,runtime/{pid,outputs,outputs_archive,state},logs,data}

    # 编译产物 + CTP SDK
    for dst in "${!BINARIES[@]}"; do
        cp -v "${BINARIES[$dst]}" "$DEST/$dst"
    done

    # CTP SDK 软链: parsers/ 和 traders/ 需要访问 thost*.so
    if $WITH_CTP; then
        ln -sf ../thostmduserapi_se.so "$DEST/lib/parsers/thostmduserapi_se.so"
        ln -sf ../thostmduserapi.so "$DEST/lib/parsers/libthostmduserapi.so"
        ln -sf ../thosttraderapi_se.so "$DEST/lib/traders/thosttraderapi_se.so"
        ln -sf ../thosttraderapi.so "$DEST/lib/traders/libthosttraderapi.so"
    fi

    # 配置文件 (排除渲染后的 config.yaml 和备份)
    if [[ -d "$CONF_SRC" ]]; then
        echo
        echo "--- 配置文件 ---"
        rsync -a --exclude='config.yaml' --exclude='_bak*' "$CONF_SRC/" "$DEST/conf/"
    fi

    # 运维脚本 (排除凭据)
    if [[ -d "$SCRIPTS_SRC" ]]; then
        echo
        echo "--- 运维脚本 ---"
        rsync -a --exclude='credentials.env' "$SCRIPTS_SRC/" "$DEST/scripts/"
    fi

    echo
    echo "=== 完成 ==="
    echo "启动: cd $DEST && ./scripts/start.sh"
}

# 正确引用修复: 用数组传参 + `sshpass -e` (从环境变量 SSHPASS 读取), 消除原
# `SSHPASS="sshpass -p '$REMOTE_PASS'"` 单引号嵌套与字符串分词错误, 且密码不进 ps 命令行。
SSH_AUTH=()
RSYNC_SSH="ssh -o StrictHostKeyChecking=no"
if [[ -n "${SSHPASS:-}" ]]; then
    command -v sshpass >/dev/null 2>&1 || { echo "ERROR: SSHPASS set but sshpass not installed" >&2; exit 2; }
    SSH_AUTH=(sshpass -e)
    RSYNC_SSH="sshpass -e ssh -o StrictHostKeyChecking=no"
fi
run_ssh() {
    "${SSH_AUTH[@]}" ssh -o StrictHostKeyChecking=no "$REMOTE_HOST" "$@"
}

deploy_to_remote() {
    local DEST="$1"
    echo
    echo "=== 远程部署: $REMOTE_HOST:$DEST ==="

    run_ssh "mkdir -p '$DEST/bin' '$DEST/lib/futu' '$DEST/lib/parsers' '$DEST/lib/traders' '$DEST/conf/common' '$DEST/scripts' '$DEST/runtime/pid' '$DEST/runtime/outputs' '$DEST/runtime/outputs_archive' '$DEST/runtime/state' '$DEST/logs' '$DEST/data'"

    # 编译产物 + CTP SDK
    for dst in "${!BINARIES[@]}"; do
        "${SSH_AUTH[@]}" scp -o StrictHostKeyChecking=no -q "${BINARIES[$dst]}" "$REMOTE_HOST:$DEST/$dst"
        echo "  -> $dst"
    done

    # CTP SDK 软链: parsers/ 和 traders/ 需要访问 thost*.so
    if $WITH_CTP; then
        run_ssh "cd '$DEST/lib/parsers' && ln -sf ../thostmduserapi_se.so . && ln -sf ../thostmduserapi.so ."
        run_ssh "cd '$DEST/lib/traders' && ln -sf ../thosttraderapi_se.so . && ln -sf ../thosttraderapi.so ."
    fi

    # 配置文件 (排除 config.yaml 和备份)
    if [[ -d "$CONF_SRC" ]]; then
        echo
        echo "--- 配置文件 ---"
        "${SSH_AUTH[@]}" rsync -az --progress \
            -e "$RSYNC_SSH" \
            --exclude='config.yaml' --exclude='_bak*' \
            "$CONF_SRC/" "$REMOTE_HOST:$DEST/conf/" 2>&1 | tail -3
    fi

    # 运维脚本 (排除凭据)
    if [[ -d "$SCRIPTS_SRC" ]]; then
        echo
        echo "--- 运维脚本 ---"
        "${SSH_AUTH[@]}" rsync -az --progress \
            -e "$RSYNC_SSH" \
            --exclude='credentials.env' \
            "$SCRIPTS_SRC/" "$REMOTE_HOST:$DEST/scripts/" 2>&1 | tail -3
    fi

    echo
    echo "=== 完成 ==="
    echo "远程下一步请人工检查并手动执行 (凭据文件 / start.sh / crontab)。"
}

# ============================================================
# 执行
# ============================================================
if [[ "$TARGET" == "local" ]]; then
    deploy_to_local "$DEPLOY_DEST"
elif [[ "$TARGET" == "remote" ]]; then
    deploy_to_remote "$DEPLOY_DEST"
fi
