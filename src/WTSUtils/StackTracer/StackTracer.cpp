
#include "StackTracer.h"
#include "cstdlib"

#ifdef _WIN32
#	ifdef _MSC_VER
#include "StackWalker.h"
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "dbghelp.lib")
void print_stack_trace(TracerLogCallback cb)
{
	cb("Uncaught exception");
	StackWalker sw(cb);
	sw.ShowCallstack();
}
#	else //_GCC
void print_stack_trace(TracerLogCallback cb) {
	cb("Cannot print stack trace due to being build on windows with GCC");
}
#	endif
#else
#include <cerrno>
#include <execinfo.h>
#include <cxxabi.h>
void print_stack_trace(TracerLogCallback cb) {
	unsigned int max_frames = 127;
	// storage array for stack trace address data
	void *addrlist[max_frames + 1];

	// retrieve current stack addresses
	unsigned int addrlen = backtrace(addrlist, sizeof(addrlist) / sizeof(void *));

	if (addrlen == 0) {
		cb("no trace fetched");
		return;
	}

	// resolve addresses into strings containing "filename(function+address)",
	// Actually it will be ## program address function + offset
	// this array must be free()-ed
	char **symbollist = backtrace_symbols(addrlist, addrlen);
	if (!symbollist) {
		cb("backtrace_symbols failed (out of memory)");
		return;
	}

	// iterate over the returned symbol lines. skip the first, it is the
	// address of this function.
	for (unsigned int i = 4; i < addrlen; i++) {
		char *begin_name = nullptr;
		char *begin_offset = nullptr;
		char *end_offset = nullptr;

		// ./module(function+0x15c) [0x8048a6d]
		for (char *p = symbollist[i]; *p; ++p) {
			if (*p == '(')
				begin_name = p;
			else if (*p == '+')
				begin_offset = p;
			else if (*p == ')' && (begin_offset || begin_name))
				end_offset = p;
		}

		if (begin_name && end_offset && (begin_name > end_offset)) {
			*begin_name++ = '\0';
			*end_offset++ = '\0';
			if (begin_offset)
				*begin_offset++ = '\0';

			// mangled name is now in [begin_name, begin_offset) and caller
			// offset in [begin_offset, end_offset). now apply
			// __cxa_demangle():

			int status = 0;
			// F1 修复: __cxa_demangle 对非空 buf 会执行 realloc/free, 原传栈上数组 funcname[8192] 一旦需要扩容即 realloc 栈指针致堆破坏;
			// 正确用法传 nullptr 由库内 malloc 分配并释放, 且失败时绝不把 NULL 传给 cb
			char *ret = abi::__cxa_demangle(begin_name, nullptr, nullptr, &status);
			char buf[512] = { 0 };
			snprintf(buf, sizeof(buf), "%30s ( %40s  + %6s) %s", symbollist[i], (status == 0 && ret) ? ret : begin_name, begin_offset ? begin_offset : "", end_offset);
			if (ret)
				free(ret);
			cb(buf);
		} else {
			// couldn't parse the line? print the whole line.
			cb(symbollist[i]);
		}
	}
	free(symbollist);
}
#endif // _WINDOWS
