// F5 新增: WTSVariant::asBoolean 口径 + UftStrategyMgr 防重/防空/工厂生命周期 + ParserAdapter 所有权/幂等 + Engine ctx 停机清理 契约测试
#include "gtest/gtest.h"

#include "../Includes/WTSVariant.hpp"
#include "../WTSUtils/WTSCfgLoader.h"
#include "../WtUftCore/UftStrategyMgr.h"
#include "../WtUftCore/ParserAdapter.h"
#include "../WtUftCore/TraderAdapter.h"
#include "../WtUftCore/WtUftEngine.h"
#include "../WtUftCore/UftStraContext.h"
#include "../Includes/UftStrategyDefs.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

USING_NS_WTP;

#include <cstdio>
#include <fstream>
#include <unistd.h>

static wtp::WTSVariant* loadYamlTextPublic(const std::string& content)
{
	return WTSCfgLoader::load_from_content(content, true); // 公开接口 (isYaml=true)
}

namespace
{
	class F5MiniStra : public UftStrategy
	{
	public:
		explicit F5MiniStra(const char* id) : UftStrategy(id) {}
		const char* getName() override { return "F5MiniStra"; }
		const char* getFactName() override { return "FakeFact"; }
		void on_init(IUftStraCtx*) override {}
	};

	class F5FakeFact : public IUftStrategyFact
	{
	public:
		explicit F5FakeFact(int tag, const char* factName = "FakeFact") : _tag(tag), _name(factName) {}
		~F5FakeFact() override { dtorCount[_tag]++; }

		const char* getName() override { return _name.c_str(); }
		void enumStrategy(FuncEnumUftStrategyCallback) override {}
		UftStrategy* createStrategy(const char* name, const char* id) override
		{
			createCalls++;
			if (name && std::string(name) == "NullUnit")
				return nullptr;
			liveCount++;
			return new F5MiniStra(id ? id : "");
		}
		bool deleteStrategy(UftStrategy* s) override
		{
			deleteCalls++;
			if (s) liveCount--;
			delete s;
			return true;
		}

		int _tag;
		std::string _name;
		int createCalls = 0;
		int deleteCalls = 0;
		int liveCount = 0;
		static int dtorCount[64];
	};
	int F5FakeFact::dtorCount[64] = { 0 };

	// 匹配 FuncDeleteUftStraFact: void(*)(IUftStrategyFact* &)
	static void fakeFactRemover(IUftStrategyFact*& f)
	{
		delete f;
		f = nullptr;
	}

	struct F5MockParserApi : public IParserApi
	{
		bool initRet = true;
		int initCalls = 0;
		int releaseCalls = 0;
		int disconnectCalls = 0;
		int connectCalls = 0;
		int spiNullCalls = 0;
		IParserSpi* spi = nullptr;

		bool init(WTSVariant*) override { initCalls++; return initRet; }
		void release() override { releaseCalls++; }
		bool connect() override { connectCalls++; return true; }
		bool disconnect() override { disconnectCalls++; return true; }
		void registerSpi(IParserSpi* s) override { if (s == nullptr) spiNullCalls++; spi = s; }
	};
}

// 全局 friend 测试接缝 (对应 UftStrategyMgr.h 中 friend class ::UftStrategyMgrTestAccess)
class UftStrategyMgrTestAccess
{
public:
	static void addFakeFactory(UftStrategyMgr& mgr, const std::string& key, IUftStrategyFact* fact)
	{
		std::shared_ptr<UftStrategyMgr::StraFactInfo> sp(new UftStrategyMgr::StraFactInfo());
		sp->_module_path = "fake_module";
		sp->_module_inst = NULL;
		sp->_creator = NULL;
		sp->_remover = &fakeFactRemover;
		sp->_fact = fact;
		mgr._factories[key] = sp;
	}

	static size_t factoryMapSize(UftStrategyMgr& mgr) { return mgr._factories.size(); }
};


TEST(F5WTSVariantBoolean, TruthTableMatchesYamlStringStorageAndUnionSafety)
{
	std::string yaml =
		"t_true: true\n"
		"t_True: True\n"
		"t_yes: yes\n"
		"t_on: on\n"
		"t_1: 1\n"
		"t_2: 2\n"
		"t_neg3: -3\n"
		"t_float: 1.5\n"
		"f_false: false\n"
		"f_no: no\n"
		"f_off: off\n"
		"f_0: 0\n"
		"f_float0: 0.0\n"
		"f_str0: \"0\"\n"
		"f_empty: \"\"\n"
		"f_abc: abc\n"
		"obj_sub:\n  k: 1\n"
		"arr_sub:\n  - 1\n";
	WTSVariant* root = loadYamlTextPublic(yaml.c_str());
	ASSERT_NE(nullptr, root);

	for (const char* k : { "t_true", "t_True", "t_yes", "t_on", "t_1", "t_2", "t_neg3", "t_float" })
	{
		WTSVariant* p = root->get(k);
		ASSERT_NE(nullptr, p) << k;
		EXPECT_TRUE(p->asBoolean()) << "expected truthy for key " << k;
		EXPECT_TRUE(root->getBoolean(k)) << k;
	}

	for (const char* k : { "f_false", "f_no", "f_off", "f_0", "f_float0", "f_str0", "f_empty", "f_abc", "obj_sub", "arr_sub", "missing_key" })
	{
		WTSVariant* p = root->get(k);
		if (std::string(k) != "missing_key")
		{
			ASSERT_NE(nullptr, p) << k;
			EXPECT_FALSE(p->asBoolean()) << "expected falsy (and no union crash) for key " << k;
		}
		EXPECT_FALSE(root->getBoolean(k)) << k;
	}

	// 独立 createObject/createArray 直接调 asBoolean 不崩 (原把 map/array 指针强当 std::string 读)
	WTSVariant* obj = WTSVariant::createObject();
	WTSVariant* arr = WTSVariant::createArray();
	EXPECT_FALSE(obj->asBoolean());
	EXPECT_FALSE(arr->asBoolean());
	obj->release();
	arr->release();
	root->release();
}


TEST(F5UftStrategyMgr, DuplicateIdRefusedNullFactoryNotStoredAndNoDoubleFactoryDelete)
{
	// 用例 1: 同 id 拒覆盖、工厂返 nullptr 不入表、clearStrategies 幂等且先于工厂销毁
	{
		UftStrategyMgr mgr;
		F5FakeFact* fact = new F5FakeFact(1, "FakeFact");
		UftStrategyMgrTestAccess::addFakeFactory(mgr, "FakeFact", fact);

		UftStrategyPtr s1 = mgr.createStrategy("FakeFact.GoodUnit", "sid_a");
		ASSERT_TRUE((bool)s1);
		ASSERT_NE(nullptr, s1->self());
		EXPECT_EQ(1, fact->createCalls);

		// 同 id 再次创建: 返回空 shared_ptr, 不覆盖原实例, 且根本不调用工厂 create
		UftStrategyPtr s2 = mgr.createStrategy("FakeFact.GoodUnit", "sid_a");
		EXPECT_FALSE((bool)s2);
		EXPECT_EQ(s1.get(), mgr.getStrategy("sid_a").get());
		EXPECT_EQ(1, fact->createCalls);

		// 工厂返回 nullptr: 返回空 shared_ptr 且 getStrategy 也为空 (不写入 _strategies)
		UftStrategyPtr sNull = mgr.createStrategy("FakeFact.NullUnit", "sid_null");
		EXPECT_FALSE((bool)sNull);
		EXPECT_FALSE((bool)mgr.getStrategy("sid_null"));

		// 工厂名不存在或 name 格式非法
		EXPECT_FALSE((bool)mgr.createStrategy("MissingFact.Good", "sid_m1"));
		EXPECT_FALSE((bool)mgr.createStrategy("NoDotName", "sid_m2"));

		// removeStrategy 回收指定实例一次
		EXPECT_TRUE(mgr.removeStrategy("sid_a"));
		s1.reset(); // 释放测试局部 shared_ptr 引用 (removeStrategy 只移除 map 内引用; 计数归零才触发 wrapper deleteStrategy)
		EXPECT_EQ(1, fact->deleteCalls);
		EXPECT_EQ(0, fact->liveCount);
		EXPECT_FALSE(mgr.removeStrategy("sid_a"));

		// 再建两个实例后 clearStrategies: 工厂仍存活时把所有实例 deleteStrategy 一次, 重复 clear 不重复删
		mgr.createStrategy("FakeFact.GoodUnit", "sid_b");
		mgr.createStrategy("FakeFact.GoodUnit", "sid_c");
		mgr.clearStrategies();
		EXPECT_EQ(0, fact->liveCount);
		EXPECT_EQ(3, fact->deleteCalls);
		mgr.clearStrategies();
		EXPECT_EQ(3, fact->deleteCalls);
		// mgr 析构时 ~_StraFactInfo 应调用 fakeFactRemover 一次删除 fact (fact->dtorCount[1] 变为 1)
	}

	EXPECT_EQ(1, F5FakeFact::dtorCount[1]) << "工厂对象必须被恰好销毁一次 (无重复 delete)";

	// 用例 2: 大量工厂写入触发 map 桶扩容重排后析构 —— 验证 StraFactInfo 存 shared_ptr 不再浅拷贝双删
	{
		UftStrategyMgr mgr2;
		const int N = 16;
		for (int i = 0; i < N; ++i)
		{
			std::string key = "F" + std::to_string(i);
			F5FakeFact* f = new F5FakeFact(10 + i, key.c_str());
			UftStrategyMgrTestAccess::addFakeFactory(mgr2, key, f);
		}
		EXPECT_EQ(16u, UftStrategyMgrTestAccess::factoryMapSize(mgr2));
	} // 析构触发所有 _factories 销毁

	for (int i = 0; i < 16; ++i)
		EXPECT_EQ(1, F5FakeFact::dtorCount[10 + i]) << "factory slot " << i << " dtor count must be exactly 1";
}


TEST(F5ParserAdapter, InitExtNonOwningIdempotentReleaseAndFailureReturn)
{
	// A) initExt 外部注入栈上 mock: 绝不被 delete; release 幂等只 disconnect/release 一次; _owns_api=false 不卸模块
	{
		ParserAdapter pa;
		F5MockParserApi api;
		EXPECT_TRUE(pa.initExt("ext_p1", &api, nullptr, nullptr));
		EXPECT_EQ(1, api.initCalls);
		EXPECT_TRUE(pa.run());
		EXPECT_EQ(1, api.connectCalls);

		pa.release();
		pa.release(); // 第二次幂等
		// api 仍在栈上正常存活, 其字段可直接读取 -> 证明未被 delete 也未二次 release
		EXPECT_EQ(1, api.releaseCalls);
		EXPECT_EQ(1, api.disconnectCalls);
		EXPECT_GE(api.spiNullCalls, 1);
	}
	(void)0;

	// B) initExt 注入的 API 自身 init 返回 false -> ParserAdapter::initExt 必须返回 false (原返回 true!)
	{
		ParserAdapter pa;
		F5MockParserApi api;
		api.initRet = false;
		EXPECT_FALSE(pa.initExt("ext_p2", &api, nullptr, nullptr));
		pa.release();
		pa.release();
	}

	// C) 常规 init 模块路径不存在 -> 返回 false 且内部自清理, 外部再 release 幂等不崩
	{
		WTSVariant* cfg = loadYamlTextPublic("module: NON_EXISTENT_PARSER_MOD_F5_XYZ\n");
		ASSERT_NE(nullptr, cfg);
		ParserAdapter pa;
		EXPECT_FALSE(pa.init("bad_mod_p", cfg, nullptr, nullptr));
		pa.release();
		pa.release();
		cfg->release();
	}

	// D) 栈对象直接离开作用域 (未显式调 release) 也经 ~ParserAdapter 自动 release 一次且不崩
	{
		F5MockParserApi api2;
		{
			ParserAdapter pa2;
			EXPECT_TRUE(pa2.initExt("ext_scope", &api2, nullptr, nullptr));
		} // ~ParserAdapter 触发 release
		EXPECT_EQ(1, api2.releaseCalls);
		EXPECT_EQ(1, api2.disconnectCalls);
	}
}


TEST(F5WtUftEngineContexts, DuplicateContextIdNotOverwrittenAndClearContextsDetachesCleanly)
{
	// 真 TraderAdapter (默认构造即可用 addSink/removeSink, 无需底层 API) 验证 clearContexts 后 sink 已摘除、ctx 只被 map 持有一份
	TraderAdapter ta;
	WtUftEngine eng;
	eng.init(nullptr, nullptr, nullptr, nullptr);

	F5MiniStra stra("ctx_s");
	UftStraContext* raw = new UftStraContext(&eng, "f5_unique_ctx");
	UftContextPtr up(raw);
	raw->set_strategy(&stra);
	raw->setTrader(&ta);
	ta.addSink(raw);

	eng.addContext(up);
	eng.addContext(up); // 同 ctx id 重复 add 不覆盖不增加
	EXPECT_EQ(2, up.use_count()); // up + eng._ctx_map 各 1 份引用 (无额外泄漏副本)

	eng.clearContexts();
	EXPECT_EQ(1, up.use_count()) << "clearContexts 后 _ctx_map 必须已释放全部 ctx 引用";
	// up 析构时 ~UftStraContext 走 _trader==nullptr (已被 detachForShutdown 清理), 不会去悬垂调用 ta.removeSink
	up.reset();
	eng.stop();
}
