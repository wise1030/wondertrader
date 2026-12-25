#pragma once

#ifndef FMT_HEADER_ONLY
#define FMT_HEADER_ONLY
#endif
#include <spdlog/fmt/bundled/format.h>
#include <cstddef>
#include <string>

namespace fmtutil
{
	// 原有无界版本保留签名兼容（调用方须自行保证容量）；新代码与定长缓冲请用 format_to_n。
	template<typename... Args>
	inline char* format_to(char* buffer, const char* format, const Args& ...args)
	{
		char* s = fmt::format_to(buffer, format, args...);
		s[0] = '\0';
		return s;
	}

	// F1 内存安全新增: 限长格式化 (最多写 bufsize-1 个字符并写 NUL), 返回末尾 NUL 位置 (与 format_to 返回约定一致)。
	template<typename... Args>
	inline char* format_to_n(char* buffer, size_t bufsize, const char* format, const Args& ...args)
	{
		if (!buffer || bufsize == 0)
			return buffer;
		auto res = fmt::format_to_n(buffer, bufsize - 1, format, args...);
		res.out[0] = '\0';
		return res.out;
	}

	// F1 内存安全修复: 改返回 std::string, 根除原 512B thread_local 数组无界 format_to 越界写与嵌套调用共享缓冲覆盖。
	// 保留 BUFSIZE 模板形参仅为源码签名兼容 (全仓无显式指定模板参数调用)。
	template<int BUFSIZE = 512, typename... Args>
	inline std::string format(const char* format, const Args& ...args)
	{
		return fmt::format(format, args...);
	}
}
