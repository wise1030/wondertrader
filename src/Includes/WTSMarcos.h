/*!
 * \file WTSMarcos.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief WonderTrader基础宏定义文件
 */
#pragma once
#include <limits.h>
#include <string.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif

#define MAX_INSTRUMENT_LENGTH	32
#define MAX_EXCHANGE_LENGTH		16

#define STATIC_CONVERT(x,T)		static_cast<T>(x)

#ifndef DBL_MAX
#define DBL_MAX 1.7976931348623158e+308
#endif

#ifndef FLT_MAX
#define FLT_MAX 3.402823466e+38F        /* max value */
#endif

#ifdef _MSC_VER
#define INVALID_DOUBLE		DBL_MAX
#define INVALID_INT32		INT_MAX
#define INVALID_UINT32		UINT_MAX
#define INVALID_INT64		_I64_MAX
#define INVALID_UINT64		_UI64_MAX
#else
#define INVALID_DOUBLE		1.7976931348623158e+308 /* max value */
#define INVALID_INT32		2147483647
#define INVALID_UINT32		0xffffffffUL
#define INVALID_INT64		9223372036854775807LL
#define INVALID_UINT64		0xffffffffffffffffULL
#endif

#ifndef NULL
#ifdef __cplusplus
#define NULL 0
#else
#define NULL ((void *)0)
#endif
#endif

#define NS_WTP_BEGIN	namespace wtp{
#define NS_WTP_END	}//namespace wtp
#define	USING_NS_WTP	using namespace wtp

#ifndef EXPORT_FLAG
#ifdef _MSC_VER
#	define EXPORT_FLAG __declspec(dllexport)
#else
#	define EXPORT_FLAG __attribute__((__visibility__("default")))
#endif
#endif

#ifndef PORTER_FLAG
#ifdef _MSC_VER
#	define PORTER_FLAG _cdecl
#else
#	define PORTER_FLAG 
#endif
#endif

typedef unsigned int		WtUInt32;
typedef unsigned long long	WtUInt64;
typedef const char*			WtString;

#ifdef _MSC_VER
#define wt_stricmp _stricmp
#else
#define wt_stricmp strcasecmp
#endif

/*
 *	By Wesley @ 2022.03.17
 *	重写一个strcpy
 *	核心的要点就是不用strcpy
 *	字符串比较长的时候，会优于strcpy
 */
/*
 *	By Wesley @ 2023.10.09
 *	重新和strcpy进行了性能测试，发现性能上并没有提升，甚至还有一些下降
 *	可能和早期测试环境有很大关系，用到的地方很多，暂时先保留
 */
// 注意: 本函数第 3 参 len 语义为「源串实际拷贝字节数」(非 0 时不再算 strlen)，不是「目标缓冲容量」!
// 调用方切勿把 sizeof(dst) 当作 len 传入 (会从短源串越界读并把 NUL 写到 des[len])；按容量限长请用 wt_strncpy_s。
inline size_t wt_strcpy(char* des, const char* src, size_t len = 0)
{
	if (!des)
		return 0;
	if (!src)
	{
		des[0] = '\0';
		return 0;
	}
	len = (len == 0) ? strlen(src) : len;
	memcpy(des, src, len);
	des[len] = '\0';
	return len;
}

// F1 内存安全新增: 按目标容量限长的安全字符串拷贝 (总长度恒 <= des_size-1, NUL 恒落在 des[0..des_size-1] 内)。
inline size_t wt_strncpy_s(char* des, size_t des_size, const char* src)
{
	if (!des || des_size == 0)
		return 0;
	if (!src)
	{
		des[0] = '\0';
		return 0;
	}
	size_t n = strlen(src);
	if (n >= des_size)
		n = des_size - 1;
	if (n > 0)
		memcpy(des, src, n);
	des[n] = '\0';
	return n;
}

// F1 内存安全新增: 按目标容量与指定源切片长度限长拷贝 (不要求 src 以 NUL 结尾, n 截断到 des_size-1)。
inline size_t wt_strncpy_len_s(char* des, size_t des_size, const char* src, size_t src_len)
{
	if (!des || des_size == 0)
		return 0;
	if (!src)
	{
		des[0] = '\0';
		return 0;
	}
	size_t n = (src_len < des_size) ? src_len : (des_size - 1);
	if (n > 0)
		memcpy(des, src, n);
	des[n] = '\0';
	return n;
}