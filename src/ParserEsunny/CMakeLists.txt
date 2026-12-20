#1. 确定CMake的最低版本需求
CMAKE_MINIMUM_REQUIRED(VERSION 3.0.0)

#2. 确定工程名
PROJECT(ParserEsunny LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)
ENABLE_TESTING()

SET(SRC  
	${PROJECT_SOURCE_DIR}/ParserEsunny.cpp
	${PROJECT_SOURCE_DIR}/ParserEsunny.h
)

SET(LIBRARY_OUTPUT_PATH ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin)


INCLUDE_DIRECTORIES(${INCS})
LINK_DIRECTORIES(${LNKS})
ADD_LIBRARY(ParserEsunny SHARED ${SRC})



# 查找Boost库
#find_package(Boost 1.74.0 REQUIRED COMPONENTS filesystem system)
#find_package(Boost 1.74.0 REQUIRED COMPONENTS thread system)

#if(Boost_FOUND)
#    include_directories(${Boost_INCLUDE_DIRS})
#    link_directories(${Boost_LIBRARY_DIRS})
#endif()

IF (MSVC)
ELSE (GNUCC)
	SET(LIBS
		boost_thread
		boost_filesystem
		dl
	)
	TARGET_LINK_LIBRARIES(ParserEsunny ${LIBS})
	#TARGET_LINK_LIBRARIES(ParserEsunny ${Boost_LIBRARIES})
ENDIF()

IF (MSVC)
ELSE (GNUCC)
	SET_TARGET_PROPERTIES(ParserEsunny PROPERTIES
		CXX_VISIBILITY_PRESET hidden
		C_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN 1
        LINK_FLAGS_RELEASE -s)
ENDIF ()

# SDK-load-free regression (DstarQuoteApi is dlopen'ed at init, not link time).
ADD_EXECUTABLE(test_parser_esunny
	${PROJECT_SOURCE_DIR}/tests/test_parser_esunny.cpp
	${PROJECT_SOURCE_DIR}/ParserEsunny.cpp
)
TARGET_LINK_LIBRARIES(test_parser_esunny boost_filesystem dl pthread)
ADD_TEST(NAME test_parser_esunny COMMAND test_parser_esunny)

