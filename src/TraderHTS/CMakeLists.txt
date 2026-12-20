
#1. 确定CMake的最低版本需求
CMAKE_MINIMUM_REQUIRED(VERSION 3.0.0)

#2. 确定工程名
PROJECT(TraderHTS LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)


IF (WIN32)
	IF("${CMAKE_GENERATOR}" MATCHES "(Win64|IA64)")
		SET(INCS $ENV{MyX64Deps12}/include)
		SET(LNKS $ENV{MyX64Deps12}/lib)
	ELSE()
		SET(INCS $ENV{MyDepends12}/include)
		SET(LNKS $ENV{MyDepends12}/lib)
	ENDIF()
ELSE (UNIX)
	SET (MyDeps "/home/mydeps")
	SET(INCS ${MyDeps}/include)
	SET(LNKS ${MyDeps}/lib)
ENDIF ()

# 2026-12-20：原文件是 TraderDD/CMakeLists.txt 的复制品 —— 声明 PROJECT(TraderDD) 并编译
# TraderDD.cpp/.h（本目录下并不存在），且 ADD_LIBRARY(TraderDD ...) 与真正的 TraderDD
# 目标重名，两者无法同时加入构建。已改为本目录自身的工程与源文件。
SET(SRC  
	${PROJECT_SOURCE_DIR}/TraderHTS.cpp
	${PROJECT_SOURCE_DIR}/TraderHTS.h
)

SET(LIBRARY_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/../build/bin)

SET(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE) 
SET(CMAKE_INSTALL_RPATH "\${ORIGIN}")

INCLUDE_DIRECTORIES(${INCS})
ADD_LIBRARY(TraderHTS SHARED ${SRC})

IF (WIN32)
ELSE (UNIX)
	# Windows 下 SDK 由源文件内的 #pragma comment(lib, ...) 负责；
	# UNIX 下需要显式链接 libsecitpdk.so（提供 SECITPDK_* 符号）。
	TARGET_LINK_LIBRARIES(TraderHTS ${PROJECT_SOURCE_DIR}/../API/HTS5.2.43.0/linux/libsecitpdk.so )

	# 2026-12-20：SDK 头 API/HTS5.2.43.0/include/secitpdk/secitpdk_struct.h:51 使用了 memset
	# 但没有包含 <cstring>，GCC/Clang 下会报 “‘memset’ was not declared in this scope”。
	# 不改动第三方 SDK 头，改用编译选项前置包含。
	IF(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
		TARGET_COMPILE_OPTIONS(TraderHTS PRIVATE -include cstring)
	ENDIF()

	SET_TARGET_PROPERTIES(TraderHTS PROPERTIES
		CXX_VISIBILITY_PRESET hidden
		C_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN 1)
ENDIF ()
