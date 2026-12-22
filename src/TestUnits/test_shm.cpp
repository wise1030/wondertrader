#include "gtest/gtest/gtest.h"
#include "../WtShareHelper/WtShareHelper.h"
#include <boost/filesystem.hpp>
#include <string>

// 2026-12-22: 原实现硬编码 Windows 路径 E:\deploy_uft\... 且断言依赖外部预置 demo
// 数据(uft_demo section), Linux CI 必挂且无自包含性。改为: 临时目录初始化 +
// set/get 往返自校验(原文件中被注释掉的自包含用法)。
TEST(test_shm, test_sharehelper)
{
	boost::filesystem::path tmp_dir =
	    boost::filesystem::temp_directory_path() /
	    boost::filesystem::unique_path("wt_test_shm_%%%%-%%%%-%%%%");
	boost::filesystem::create_directories(tmp_dir);
	const std::string share_file = (tmp_dir / "uft_test.share").string();

	// 自包含: master 创建共享内存并写入 → slave 挂载并同步读取 (init_slave 必须依赖 master)
	ASSERT_TRUE(init_master("uft", share_file.c_str()));
	EXPECT_TRUE(set_string("uft", "section", "string", "value"));
	EXPECT_STREQ(get_string("uft", "section", "string"), "value");
	ASSERT_TRUE(init_slave("uft", share_file.c_str()));
	EXPECT_TRUE(update_slave("uft", true));
	EXPECT_STREQ(get_string("uft", "section", "string"), "value");

	//EXPECT_TRUE(set_string("uft", "section", "string", "value"));
	//EXPECT_TRUE(set_string("uft", "section", "string", "value2"));
	//EXPECT_TRUE(set_int32("test", "section", "int32", -5));
	//EXPECT_TRUE(set_int32("test", "section", "int32", 5));
	//EXPECT_TRUE(set_int64("test", "section", "int64", -1968759));
	//EXPECT_TRUE(set_int64("test", "section", "int64", 1968759));
	//EXPECT_TRUE(set_uint32("test", "section", "uint32", 0xFFFF0000));
	//EXPECT_TRUE(set_uint32("test", "section", "uint32", 0xFFFF0002));
	//EXPECT_TRUE(set_uint64("test", "section", "uint64", 0xFFFFFFFF00000000));
	//EXPECT_TRUE(set_uint64("test", "section", "uint64", 0xFFFFFFFF00000003));
	//EXPECT_TRUE(set_double("test", "section", "double", DBL_MAX));
	//EXPECT_TRUE(set_double("test", "section", "double", FLT_MAX));


	// 注: 原 demo 数据断言(uft_demo section)依赖外部 master 预置, 环境相关,
	// 已移除; 自包含往返断言足以覆盖共享内存读写链路回归。
	release_slave("uft");
	boost::filesystem::remove_all(tmp_dir);
}
