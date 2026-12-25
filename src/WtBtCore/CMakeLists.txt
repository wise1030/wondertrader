
#1. 确定CMake的最低版本需求
cmake_minimum_required(VERSION 3.0.0)

#2. 确定工程名
project(WtBtCore LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)

IF(MSVC)
ELSE(GNUCC)
SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fPIC")
ENDIF()

SET(LIBRARY_OUTPUT_PATH  ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/libs)

#7. 添加源码
file(GLOB SRCS *.cpp)
file(GLOB HDRS *.h)

INCLUDE_DIRECTORIES(${INCS})
LINK_DIRECTORIES(${LNKS})

ADD_LIBRARY(WtBtCore STATIC ${SRCS} ${HDRS})

# F4: UFT 回测撮合真实性专项测试 (离线合成 tick, 显式 CHECK 不受 Release -DNDEBUG 影响)
IF (MSVC)
ELSE (GNUCC)
	ENABLE_TESTING()
	ADD_EXECUTABLE(test_uft_mocker ${PROJECT_SOURCE_DIR}/tests/test_uft_mocker.cpp)
	TARGET_LINK_LIBRARIES(test_uft_mocker WtBtCore WTSTools WTSUtils boost_filesystem pthread dl)
	TARGET_COMPILE_DEFINITIONS(test_uft_mocker PRIVATE WT_TEST_COMMON_DIR_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/../../dist/WtBtFutu/common")
	ADD_TEST(NAME test_uft_mocker COMMAND test_uft_mocker)
ENDIF ()
