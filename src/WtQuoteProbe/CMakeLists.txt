# WtQuoteProbe — 独立可选构建（不加入顶层默认构建，避免无 SDK 环境配置失败）
# 用法: cmake -S src/WtQuoteProbe -B ~/build/quote_probe -DCMAKE_BUILD_TYPE=Release
cmake_minimum_required(VERSION 3.10)
project(WtQuoteProbe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

# 1) SDK 无关的 --check-only 硬门禁与报告单测
add_executable(test_probe_check_only tests/test_probe_check_only.cpp)
add_test(NAME test_probe_check_only COMMAND test_probe_check_only)

# 2) CTP QuoteProbe（含 --check-only 只读预检）
set(CTP_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../API/CTP6.3.15)
if(EXISTS ${CTP_SDK_DIR}/ThostFtdcTraderApi.h)
    add_executable(QuoteProbe QuoteProbe.cpp)
    target_include_directories(QuoteProbe PRIVATE ${CTP_SDK_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_options(QuoteProbe PRIVATE
        "-L${CTP_SDK_DIR}/linux"
        "-Wl,-rpath,${CTP_SDK_DIR}/linux")
    target_link_libraries(QuoteProbe PRIVATE "-Wl,-l:thosttraderapi_se.so" pthread)
    set_target_properties(QuoteProbe PROPERTIES
        BUILD_RPATH "${CTP_SDK_DIR}/linux"
        INSTALL_RPATH "${CTP_SDK_DIR}/linux")
endif()

# 3) EsunnyQuoteProbe（只读预检，dlopen 加载 libdstartradeapi.so）
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../API/API_V1.0.1.19/DstarTradeApi.h)
    add_executable(EsunnyQuoteProbe EsunnyQuoteProbe.cpp)
    target_include_directories(EsunnyQuoteProbe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../Share)
    target_link_libraries(EsunnyQuoteProbe PRIVATE dl pthread boost_filesystem)
endif()
