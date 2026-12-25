# F5: POST_BUILD 门禁 —— 断言 TestUnits / TestUnitsUft 可执行文件的动态符号表 (.dynsym) 中不含 wtp::TraderAdapter 强 T 定义
# 背景: WtCore (静态库) 与 WtUftCore (共享库) 各自定义同名但成员布局不同的 wtp::TraderAdapter;
# 若可执行文件因静态链入 WtCore 而出现强 T 符号, 配合 -rdynamic 导出会经 ELF 符号介入抢占 libWtUftCore.so 内部同名调用 -> 跨布局执行代码。

if(NOT DEFINED TEST_EXE OR NOT EXISTS "${TEST_EXE}")
    message(FATAL_ERROR "CheckTestUnitsNoWtCoreSymbols: TEST_EXE missing or not found: ${TEST_EXE}")
endif()
if(NOT DEFINED NM_PROG OR "${NM_PROG}" STREQUAL "")
    set(NM_PROG nm)
endif()

execute_process(
    COMMAND ${NM_PROG} -D --defined-only "${TEST_EXE}"
    RESULT_VARIABLE NM_RC
    OUTPUT_VARIABLE NM_OUT
    ERROR_VARIABLE NM_ERR
)

if(NOT NM_RC EQUAL 0)
    message(FATAL_ERROR "CheckTestUnitsNoWtCoreSymbols: nm failed rc=${NM_RC} on ${TEST_EXE}: ${NM_ERR}")
endif()

# 防空转假绿: 若二进制 .dynsym 被完全剥光 (例如误加 -s 把动态符号表也剥掉/非 -rdynamic 无导出), nm 输出为空会导致后续 grep 假 PASS
string(LENGTH "${NM_OUT}" NM_OUT_LEN)
if(NM_OUT_LEN LESS 1000)
    message(FATAL_ERROR "CheckTestUnitsNoWtCoreSymbols: ${TEST_EXE} dynamic symbol table suspiciously small/empty (len=${NM_OUT_LEN}); cannot verify ODR gate")
endif()

# 匹配强 T 符号 mangled 前缀: _Z N 3wtp 13TraderAdapter ("wtp"=3, "TraderAdapter"=13)
string(REGEX MATCHALL "[^\n]*[ \t]T[ \t]+_ZN3wtp13TraderAdapter[^\n]*" BAD_SYMS "${NM_OUT}")
if(NOT "${BAD_SYMS}" STREQUAL "")
    message(FATAL_ERROR "ODR GATE FAILED: ${TEST_EXE} exports strong T definitions of wtp::TraderAdapter (static WtCore linked into UFT test target!):\n${BAD_SYMS}")
endif()

message(STATUS "ODR gate OK: ${TEST_EXE} exports 0 strong T wtp::TraderAdapter symbols")
