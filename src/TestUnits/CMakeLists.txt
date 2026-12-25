
#1. 确定CMake的最低版本需求 (3.12+ 支持 file(GLOB ... CONFIGURE_DEPENDS))
CMAKE_MINIMUM_REQUIRED(VERSION 3.12)

#2. 确定工程名
PROJECT(TestUnits LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)

# 三个测试可执行文件输出到同一目录但文件名互不相同 (TestUnits / TestUnitsCore / TestUnitsUft), 互不覆盖
SET(EXECUTABLE_OUTPUT_PATH ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin/TestUnits)
SET(TEST_UT_BIN_DIR ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin/TestUnits)

# gtest 抽成独立静态库: 避免每个可执行重复编译, 也避免 WT_FUTU_WARN 给第三方 gtest 刷警告
file(GLOB GTEST_SRCS CONFIGURE_DEPENDS ./gtest/*.cc)
ADD_LIBRARY(TestGTest STATIC ${GTEST_SRCS})
TARGET_INCLUDE_DIRECTORIES(TestGTest PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/gtest ${CMAKE_CURRENT_SOURCE_DIR})
SET_TARGET_PROPERTIES(TestGTest PROPERTIES POSITION_INDEPENDENT_CODE ON)
IF (MSVC)
ELSE(GNUCC)
    TARGET_LINK_LIBRARIES(TestGTest PUBLIC pthread)
ENDIF()

# 主 TestUnits 源码 (*.cpp 本就不含 *.cc; gtest 已从可执行源中剥离走 TestGTest)
file(GLOB SRCS CONFIGURE_DEPENDS *.cpp)
file(GLOB UFT_TEST_SRCS CONFIGURE_DEPENDS test_cancel_reject_contract_uft.cpp)
# F5: 显式登记 F5 测试源到 UFT 专用目标 (随 UFT_TEST_SRCS 一并从主 TestUnits SRCS 移除, 保持 ODR 隔离)
LIST(APPEND UFT_TEST_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/test_f5_variant_stramgr_uft.cpp)
file(GLOB CORE_TEST_SRCS CONFIGURE_DEPENDS test_cancel_reject_contract.cpp test_quote_gateway_decoupling.cpp)

# 若其它测试源也直接依赖 WtCore 静态库符号, 在此登记一并移入 TestUnitsCore (避免 WtCore 与 WtUftCore ODR 抢占)
SET(EXTRA_CORE_TEST_SRCS "")
LIST(APPEND CORE_TEST_SRCS ${EXTRA_CORE_TEST_SRCS})

LIST(REMOVE_ITEM SRCS ${UFT_TEST_SRCS} ${CORE_TEST_SRCS} ${CMAKE_CURRENT_SOURCE_DIR}/test_event_notifier.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fake_wt_msgque.cpp)

# ODR 治理:
#   WtCore 与 WtUftCore 各自定义同名不同布局的 wtp::TraderAdapter, 且 makeLocalOrderID 一边强符号一边 inline;
#   WtCore 又是 STATIC 库, 链进 TestUnits 会把 wtp::TraderAdapter 强 T 符号放进可执行文件并抢占 libWtUftCore.so 的符号!
#   因此主 TestUnits 彻底移除 WtCore 与两个 WtCore 测试源 (移入 TestUnitsCore, 不链 WtUftCore/WtFutuCore)。
#   辅助源归属:
#     - EsunnyQuoteState.cpp 仅被 test_quote_gateway_decoupling.cpp 使用 → 挂到 TestUnitsCore
#     - CtpMdRfqSession.cpp 被 test_rfq_v63_gateway.cpp 使用 (留在 TestUnits) → 挂在 TestUnits 上
#   链接顺序: 策略/引擎核心库在 WTSTools/WTSUtils 之前 (其未定义符号由后者提供)。
# WtUftCore 为 SHARED (.so): 测试源直接引用 WtHelper::getOutputDir 等 UFT 符号, 在 --as-needed 下需显式列在链接行
# (链接 .so 不会把 wtp::TraderAdapter 强 T 定义塞进可执行文件, 与 STATIC 的 WtCore 本质不同, 不构成 ODR 抢占)。
SET(LIBS
    WtFutuCore
    WtUftCore
    WTSTools
	WTSUtils
    WtShareHelper)

# WtFutuCore 头文件的裸名包含路径 (如 SpreadOptimizer.h 的 "ISignalSource.h")
LIST(APPEND INCS
    "."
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

ADD_EXECUTABLE(TestUnits ${SRCS} ../TraderCTP/CtpMdRfqSession.cpp)
TARGET_INCLUDE_DIRECTORIES(TestUnits PRIVATE ../TraderCTP ../TraderEsunny)
# 把当前 CMake 源树的权威配置目录绝对路径注入 test_futu_config_contract.cpp (防 __FILE__ 相对路径指错树)
TARGET_COMPILE_DEFINITIONS(TestUnits PRIVATE WT_FUTU_AUTHORITY_CONFIG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../WtFutuCore/config/")
TARGET_LINK_LIBRARIES(TestUnits TestGTest ${CMAKE_DL_LIBS} ${LIBS})
SET_TARGET_PROPERTIES(TestUnits PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TEST_UT_BIN_DIR}")

# ---------------------------------------------------------------------------
# TestUnitsCore：WtCore (wtp::TraderAdapter 核心适配器) 契约测试专用目标
#   链接 WtCore WTSTools WTSUtils WtShareHelper, 绝不链 WtUftCore / WtFutuCore (杜绝反方向 ODR 抢占)。
# ---------------------------------------------------------------------------
SET(CORE_LIBS WtCore WTSTools WTSUtils WtShareHelper)
IF (MSVC)
ELSE(GNUCC)
    LIST(APPEND CORE_LIBS pthread boost_filesystem)
	IF(WIN32)
		LIST(APPEND CORE_LIBS iconv)
	ENDIF()
ENDIF()

ADD_EXECUTABLE(TestUnitsCore main.cpp ${CORE_TEST_SRCS} ../TraderEsunny/EsunnyQuoteState.cpp)
TARGET_INCLUDE_DIRECTORIES(TestUnitsCore PRIVATE ../TraderCTP ../TraderEsunny)
TARGET_LINK_LIBRARIES(TestUnitsCore TestGTest ${CMAKE_DL_LIBS} ${CORE_LIBS})
SET_TARGET_PROPERTIES(TestUnitsCore PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TEST_UT_BIN_DIR}")

# ---------------------------------------------------------------------------
# TestUnitsUft：UFT 适配器（WtUftCore）的撤单被拒契约用例
#   不链接 WtCore (与 TestUnitsCore 同理避免同名 wtp::TraderAdapter ODR 冲突)
# ---------------------------------------------------------------------------
SET(UFT_LIBS WtUftCore WTSTools WTSUtils WtShareHelper)
IF (MSVC)
ELSE(GNUCC)
    LIST(APPEND UFT_LIBS pthread boost_filesystem)
	IF(WIN32)
		LIST(APPEND UFT_LIBS iconv)
	ENDIF()
ENDIF()

ADD_EXECUTABLE(TestUnitsUft main.cpp ${UFT_TEST_SRCS})
TARGET_LINK_LIBRARIES(TestUnitsUft TestGTest ${CMAKE_DL_LIBS} ${UFT_LIBS})
SET_TARGET_PROPERTIES(TestUnitsUft PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TEST_UT_BIN_DIR}")

# V10-P2-20: 与 WtFutuCore 同开关的 TSAN/warnings 通道 (只作用于三个可执行自身源码, 不作用于 TestGTest)
FOREACH(tgt TestUnits TestUnitsCore TestUnitsUft)
    IF(WT_FUTU_TSAN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        TARGET_COMPILE_OPTIONS(${tgt} PRIVATE -fsanitize=thread -g -O1 -fno-omit-frame-pointer)
        SET_TARGET_PROPERTIES(${tgt} PROPERTIES LINK_FLAGS "-fsanitize=thread")
    ENDIF()
    IF(WT_FUTU_WARN AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        TARGET_COMPILE_OPTIONS(${tgt} PRIVATE -Wall -Wextra -Wno-unused-parameter)
    ENDIF()
    IF (MSVC)
    ELSE (GNUCC)
    	SET_TARGET_PROPERTIES(${tgt} PROPERTIES LINK_FLAGS_RELEASE -s)
    ENDIF ()
ENDFOREACH()

# F5: TestUnits / TestUnitsUft 禁止链入静态 WtCore 的 wtp::TraderAdapter 强 T 定义 (防符号介入抢占 libWtUftCore.so)
IF (MSVC)
ELSE (GNUCC)
	FOREACH(odr_tgt TestUnits TestUnitsUft)
		set_property(TARGET ${odr_tgt} APPEND_STRING PROPERTY LINK_FLAGS " -rdynamic")
		add_custom_command(TARGET ${odr_tgt} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -DTEST_EXE=$<TARGET_FILE:${odr_tgt}> -DNM_PROG=${CMAKE_NM}
				-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckTestUnitsNoWtCoreSymbols.cmake"
			VERBATIM)
	ENDFOREACH()
ENDIF ()

# F2: EventNotifier 假 MQ 端到端投递测试 (不进 gtest 主目标, 独立 CTest 可执行防 ODR 混链)
IF (MSVC)
ELSE (GNUCC)
	ADD_LIBRARY(test_fake_mq SHARED ${CMAKE_CURRENT_SOURCE_DIR}/fake_wt_msgque.cpp)
	SET_TARGET_PROPERTIES(test_fake_mq PROPERTIES
		OUTPUT_NAME "WtMsgQue"
		PREFIX "lib"
		LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fake_mq")

	ADD_EXECUTABLE(test_event_notifier ${CMAKE_CURRENT_SOURCE_DIR}/test_event_notifier.cpp)
	TARGET_LINK_LIBRARIES(test_event_notifier WtUftCore WTSTools WTSUtils boost_filesystem pthread dl)
	TARGET_COMPILE_DEFINITIONS(test_event_notifier PRIVATE FAKE_MQ_DIR="${CMAKE_BINARY_DIR}/fake_mq")
	ADD_DEPENDENCIES(test_event_notifier test_fake_mq WtUftCore)
	ADD_TEST(NAME test_event_notifier COMMAND test_event_notifier)
ENDIF ()
