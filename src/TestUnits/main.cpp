#include "gtest/gtest/gtest.h"
#include <cstdio>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

int main(int argc, char **argv)
{
	testing::InitGoogleTest(&argc, argv);
	int ret = RUN_ALL_TESTS();
	// 仅交互式 TTY 才等待回车; 非 TTY (< /dev/null / CI / 管道) 立即退出不挂死
#ifdef _WIN32
	if (_isatty(_fileno(stdin)))
#else
	if (isatty(fileno(stdin)))
#endif
	{
		printf("press enter key to exit\n");
		getchar();
	}
	return ret;
}
