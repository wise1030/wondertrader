
#1. 确定CMake的最低版本需求
CMAKE_MINIMUM_REQUIRED(VERSION 3.0.0)

#2. 确定工程名
PROJECT(TraderEsunny LANGUAGES CXX)
SET(CMAKE_CXX_STANDARD 17)
ENABLE_TESTING()

SET(SRC  
	${PROJECT_SOURCE_DIR}/TraderEsunny.cpp
	${PROJECT_SOURCE_DIR}/TraderEsunny.h
        ${PROJECT_SOURCE_DIR}/UdpClient.cpp
	${PROJECT_SOURCE_DIR}/UdpClient.h
        ${PROJECT_SOURCE_DIR}/EsunnyQuoteState.cpp
        ${PROJECT_SOURCE_DIR}/EsunnyQuoteState.h
        ${PROJECT_SOURCE_DIR}/EsunnyOrderTracker.h
)

SET(LIBRARY_OUTPUT_PATH ${CMAKE_BINARY_DIR}/build_${PLATFORM}/${CMAKE_BUILD_TYPE}/bin)

INCLUDE_DIRECTORIES(${INCS})
LINK_DIRECTORIES(${LNKS})
ADD_LIBRARY(TraderEsunny SHARED ${SRC})

IF(MSVC)
ELSE(GNUCC)
	SET(LIBS
		pthread
		boost_filesystem
		dl
	)
	TARGET_LINK_LIBRARIES(TraderEsunny ${LIBS})
ENDIF()

IF (MSVC)
ELSE (GNUCC)
	SET_TARGET_PROPERTIES(TraderEsunny PROPERTIES
		CXX_VISIBILITY_PRESET hidden
		C_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN 1
        LINK_FLAGS_RELEASE -s)
ENDIF ()

# SDK-independent quote state/event-classification regression.
ADD_EXECUTABLE(test_esunny_quote_state
	${PROJECT_SOURCE_DIR}/tests/test_quote_state.cpp
	${PROJECT_SOURCE_DIR}/EsunnyQuoteState.cpp
)
ADD_TEST(NAME test_esunny_quote_state COMMAND test_esunny_quote_state)

# SDK-independent per-order notification/dedup state machine regression.
ADD_EXECUTABLE(test_esunny_order_tracker
	${PROJECT_SOURCE_DIR}/tests/test_order_tracker.cpp
)
TARGET_LINK_LIBRARIES(test_esunny_order_tracker pthread)
ADD_TEST(NAME test_esunny_order_tracker COMMAND test_esunny_order_tracker)

