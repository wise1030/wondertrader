
#1. 确定CMake的最低版本需求
CMAKE_MINIMUM_REQUIRED(VERSION 3.0.0)

#2. 确定工程名
PROJECT(TestUnits LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)

SET(EXECUTABLE_OUTPUT_PATH ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin/TestUnits)

#7. 添加源码
file(GLOB SRCS *.cpp ./gtest/*.cc)

# UFT 撤单被拒契约用例必须独立成目标（见下方 TestUnitsUft 注释），从主目标剔除
file(GLOB UFT_TEST_SRCS test_cancel_reject_contract_uft.cpp)
LIST(REMOVE_ITEM SRCS ${UFT_TEST_SRCS})
file(GLOB GTEST_SRCS ./gtest/*.cc)

# test_inventory_delta_separation 等用例直接调用 WtFutuCore 策略模块
# (FutuRiskMonitor/SpreadOptimizer 非 header-only);
# WtFutuCore 必须排在 WTSTools 之前 (其未定义符号由后者提供)
# test_cancel_reject_contract 直接驱动 WtCore 的 TraderAdapter（撤单被拒契约）
# WtCore 必须排在 WTSTools 之前（其未定义符号由后者提供）
# 注意：WtUftCore 与 WtCore 各自定义同名不同布局的 wtp::TraderAdapter，
# 且 makeLocalOrderID 一个是强符号一个是 inline，不能同时链接进本目标。
SET(LIBS
    WtFutuCore
    WtCore
    WTSTools
	WTSUtils
    WtShareHelper)

# WtFutuCore 头文件的裸名包含路径 (如 SpreadOptimizer.h 的 "ISignalSource.h")
LIST(APPEND INCS
    "../WtFutuCore"
    "../WtFutuCore/arb"
    "../WtFutuCore/signals")
IF (MSVC)
ELSE(GNUCC)
    LIST(APPEND LIBS pthread boost_filesystem)
	IF(WIN32)
		LIST(APPEND LIBS iconv)
	ENDIF()
ENDIF()

LIST(APPEND INCS "./gtest")

INCLUDE_DIRECTORIES(${INCS})
LINK_DIRECTORIES(${LNKS})

ADD_EXECUTABLE(TestUnits ${SRCS})
# P1.1: SDK 无关的 Esunny 报价状态机，供 test_quote_gateway_decoupling 做真实插件集成测试
TARGET_SOURCES(TestUnits PRIVATE ../TraderEsunny/EsunnyQuoteState.cpp)
# v6.3: CTP MD 询价会话（生产经 DLLHelper 动态加载；单测注入 Fake CThostFtdcMdApi 离线驱动）
TARGET_SOURCES(TestUnits PRIVATE ../TraderCTP/CtpMdRfqSession.cpp)
TARGET_INCLUDE_DIRECTORIES(TestUnits PRIVATE ../TraderCTP ../TraderEsunny)
IF(GNUCC)
    TARGET_LINK_LIBRARIES(TestUnits ${CMAKE_DL_LIBS})
ENDIF()
TARGET_LINK_LIBRARIES(TestUnits ${LIBS})

# ---------------------------------------------------------------------------
# TestUnitsUft：UFT 适配器（WtUftCore）的撤单被拒契约用例
#
# 必须独立成目标：wtp::TraderAdapter 在 WtCore / WtUftCore 中同名但成员布局不同
# （usertag 前缀分别是 otp.{id} / wtp.{id}），且 makeLocalOrderID 在
# WtCore/TraderAdapter.cpp 是强符号、在 WtUftCore/TraderAdapter.cpp 是 inline。
# 两者同时链接进同一个可执行文件会产生 ODR 冲突与符号抢占，因此本目标不链接 WtCore。
# ---------------------------------------------------------------------------
SET(UFT_LIBS WtUftCore WTSTools WTSUtils WtShareHelper)
IF (MSVC)
ELSE(GNUCC)
    LIST(APPEND UFT_LIBS pthread boost_filesystem)
	IF(WIN32)
		LIST(APPEND UFT_LIBS iconv)
	ENDIF()
ENDIF()

ADD_EXECUTABLE(TestUnitsUft main.cpp ${UFT_TEST_SRCS} ${GTEST_SRCS})
TARGET_LINK_LIBRARIES(TestUnitsUft ${UFT_LIBS})
IF(WT_FUTU_TSAN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(TestUnitsUft PRIVATE -fsanitize=thread -g -O1 -fno-omit-frame-pointer)
    SET_TARGET_PROPERTIES(TestUnitsUft PROPERTIES LINK_FLAGS "-fsanitize=thread")
ENDIF()
IF(WT_FUTU_WARN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(TestUnitsUft PRIVATE -Wall -Wextra -Wno-unused-parameter)
ENDIF()
IF (MSVC)
ELSE (GNUCC)
	SET_TARGET_PROPERTIES(TestUnitsUft PROPERTIES
        LINK_FLAGS_RELEASE -s)
ENDIF ()

# V10-P2-20: 与 WtFutuCore 同开关的 TSAN/warnings 通道
IF(WT_FUTU_TSAN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(TestUnits PRIVATE -fsanitize=thread -g -O1 -fno-omit-frame-pointer)
    SET_TARGET_PROPERTIES(TestUnits PROPERTIES LINK_FLAGS "-fsanitize=thread")
    MESSAGE(STATUS "TestUnits: ThreadSanitizer instrumentation ON")
ENDIF()
IF(WT_FUTU_WARN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    TARGET_COMPILE_OPTIONS(TestUnits PRIVATE -Wall -Wextra -Wno-unused-parameter)
ENDIF()

IF (MSVC)
ELSE (GNUCC)
	SET_TARGET_PROPERTIES(TestUnits PROPERTIES
        LINK_FLAGS_RELEASE -s)
ENDIF ()
