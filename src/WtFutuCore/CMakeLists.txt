# =============================================================================
# WtFutuCore - 期货高频做市引擎
# =============================================================================
# 说明:
#   WtFutuCore 实现期货高频做市策略 (GLFT+Alpha 框架)
#   作为动态库被 WtUftRunner 动态加载运行
#
# 设计决策 - 动态库 vs 静态库:
#   - 选择动态库 (SHARED) 的原因:
#     1. 与其他策略工厂 (WtUftStraFact, WtHftStraFact) 保持架构一致
#     2. 支持运行时动态加载，无需重新编译主程序
#     3. 便于策略热更新和独立部署
#     4. 多进程可共享内存中的动态库代码段
#
#   - 针对低延迟的优化:
#     1. 不使用 -flto (跨动态库 ABI 一致性优先, LTO 已明确禁用, 与下方 Compiler flags 说明一致)
#     2. 关键路径函数使用 hot 属性标记
#     3. 避免动态库边界的热路径虚函数调用
#     4. 库加载是一次性开销 (~ms 级)，不影响运行时延迟
#
# 使用方式:
#   在 config.yaml 中配置:
#     strategies:
#       uft:
#         - name: FutuMM
#           params: { ... }
# =============================================================================
cmake_minimum_required(VERSION 3.12)

project(WtFutuCore LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)
SET(CMAKE_CXX_STANDARD_REQUIRED ON)

# ============================================================================
# V10-P2-20: 去大锁收官验收通道 (AGENTS "切 none 剩余流程"/README §8.9 硬步骤)
#   -DT=ON 等价独立目录全量重配: cmake -B build_tsan -DWT_FUTU_TSAN=ON ..
#   注意: 全链路插桩要求本目标与 TestUnits 同开关构建 (运行时拦截器取自可执行文件)
# ============================================================================
option(WT_FUTU_TSAN "Instrument WtFutuCore/TestUnits with ThreadSanitizer" OFF)
# WT_FUTU_WARN 已上移至根 CMakeLists.txt 统一定义 (默认 ON, 缓存可 -DWT_FUTU_WARN=OFF 覆盖)

# ============================================================================
# Compiler flags - 与 WtUftCore 保持一致，避免 ABI 问题
# 注意: 移除 -flto -march=native 等可能导致跨库 ABI 不兼容的选项
# ============================================================================
IF(MSVC)
    # MSVC optimization flags
    SET(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O2 /Ob2")
ELSE()
    # GCC/Clang - 与 WtUftCore 保持一致的编译选项
    SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fPIC")
    
    # Release mode optimizations
    # 注意: 不使用 -ffast-math — 它隐含 -ffinite-math-only, NaN/Inf 检查会被优化掉,
    # 风控/PnL 代码一旦出现 NaN, 所有 < 比较恒 false, 风控静默失效.
    # 用以下子集保留大部分数值优化, 同时不破坏 NaN 语义:
    SET(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -O3")
    SET(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -fno-math-errno -fno-trapping-math -ffp-contract=fast")
    SET(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -funroll-loops")
    SET(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -fno-omit-frame-pointer")
ENDIF()

# ============================================================================
# Output directory - 输出到 WtUftRunner 目录结构中
# ============================================================================
SET(LIBRARY_OUTPUT_PATH ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin/WtUftRunner/futu)

# Add all source files (CONFIGURE_DEPENDS: 增删 .cpp/.h 自动触发 cmake 重配, 防删文件后旧缓存漏编)
# v2.2: 业务子目录分组 GLOB (显式枚举业务目录, 不用 GLOB_RECURSE 防吸入杂目录; include 目录保持原有模块根即可)
file(GLOB SRCS CONFIGURE_DEPENDS
    core/*.cpp config/*.cpp quoting/*.cpp signals/*.cpp toxicity/*.cpp
    arb/*.cpp arb/strategies/*.cpp order/*.cpp risk/*.cpp closeout/*.cpp monitor/*.cpp infra/*.cpp)
file(GLOB HDRS CONFIGURE_DEPENDS
    core/*.h config/*.h quoting/*.h signals/*.h toxicity/*.h
    arb/*.h arb/strategies/*.h order/*.h risk/*.h closeout/*.h monitor/*.h infra/*.h infra/*.hpp)

# ============================================================================
# Include directories
# ============================================================================
INCLUDE_DIRECTORIES(
    ${INCS}
    ${CMAKE_CURRENT_SOURCE_DIR}/..         # Parent src directory
    ${CMAKE_CURRENT_SOURCE_DIR}/../Share   # Share utilities
    ${CMAKE_CURRENT_SOURCE_DIR}/../Includes
    ${CMAKE_CURRENT_SOURCE_DIR}/../WtUftCore
    ${CMAKE_CURRENT_SOURCE_DIR}/../WTSTools
    ${CMAKE_CURRENT_SOURCE_DIR}            # WtFutuCore root (arb files find MM headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/arb        # arb subdir (MM files find arb headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/signals    # signals subdir (A1: signal cluster)
)

LINK_DIRECTORIES(${LNKS})

# ============================================================================
# Create SHARED library (与其他策略工厂保持一致)
# ============================================================================
ADD_LIBRARY(WtFutuCore SHARED ${SRCS} ${HDRS})

# V10-P2-20: TSAN / warnings 通道 (仅 GCC/Clang)
IF(WT_FUTU_TSAN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(WtFutuCore PRIVATE -fsanitize=thread -g -O1 -fno-omit-frame-pointer)
    SET_TARGET_PROPERTIES(WtFutuCore PROPERTIES LINK_FLAGS "-fsanitize=thread")
    MESSAGE(STATUS "WtFutuCore: ThreadSanitizer instrumentation ON")
ENDIF()
IF(WT_FUTU_WARN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(WtFutuCore PRIVATE -Wall -Wextra -Wno-unused-parameter)
ENDIF()

# Link dependencies
# PRIVATE: 引擎/工具库只服务于插件内部实现, 不向加载方传播 (插件边界收敛)
TARGET_LINK_LIBRARIES(WtFutuCore PRIVATE
    WtUftCore        # UFT framework core
    WTSTools         # WTS utilities
    Share            # Shared utilities (TimeUtils, SpinMutex, etc.)
)

# ============================================================================
# Platform-specific settings (与 WtUftCore 保持一致)
# ============================================================================
IF (WIN32)
    # Windows specific settings
ELSE()
    # Linux/Unix settings
    TARGET_LINK_LIBRARIES(WtFutuCore PRIVATE
        boost_filesystem
        dl
        pthread
        atomic          # Required for std::atomic on lock-free data structures
    )
ENDIF()

# F5: 移除 INSTALL 块 —— 本模块作为 Runner 私有策略插件仅从构建输出目录/dist 整包发布,
# 不做 make install 到系统 /usr/local/include/WtFutuCore 与 lib (避免旧私有头/旧 ABI 二进制散落后被混用; 已核实部署脚本不依赖它)
