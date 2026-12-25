// EventNotifier 端到端投递回归测试 (复核强化版):
// 1) 验证 worker 修复后真实投递 LOG/GRP_EVENT/TRD_NOTIFY/TRD_TRADE/TRD_ORDER;
// 2) 验证 create_server 按真实两参 ABI 调用且 confirm=false (fake_mq_last_confirm()==0);
// 3) 验证 NULL 入参不抛异常不崩溃; 4) 验证析构 join + poll_one flush 后尾批消息「一条不丢、一条不重」精确计数; 5) destroy_server 恰好调用一次。
#include "../WtUftCore/EventNotifier.h"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Share/DLLHelper.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <unistd.h>

USING_NS_WTP;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "CHECK FAIL line " << __LINE__ << ": " #c << std::endl; ++g_fail; } } while (0)

int main()
{
	if (chdir(FAKE_MQ_DIR) != 0)
	{
		std::cerr << "chdir failed to " << FAKE_MQ_DIR << std::endl;
		return 2;
	}

	std::string libPath = std::string(FAKE_MQ_DIR) + "/libWtMsgQue.so";
	DllHandle hFake = DLLHelper::load_library(libPath.c_str());
	if (!hFake)
	{
		std::cerr << "failed to load fake libWtMsgQue.so at " << libPath << std::endl;
		return 2;
	}
	typedef int(*FnTopic)(const char*);
	typedef int(*FnTotal)();
	typedef int(*FnNoArg)();
	FnTopic fnTopic = (FnTopic)DLLHelper::get_symbol(hFake, "fake_mq_topic_count");
	FnTotal fnTotal = (FnTotal)DLLHelper::get_symbol(hFake, "fake_mq_total");
	FnNoArg fnConfirm = (FnNoArg)DLLHelper::get_symbol(hFake, "fake_mq_last_confirm");
	FnNoArg fnDestroyed = (FnNoArg)DLLHelper::get_symbol(hFake, "fake_mq_destroyed");
	CHECK(fnTopic != nullptr && fnTotal != nullptr && fnConfirm != nullptr && fnDestroyed != nullptr);
	if (!fnTopic || !fnTotal || !fnConfirm || !fnDestroyed)
		return 2;

	const int destroyedBefore = fnDestroyed();
	{
		EventNotifier ev;
		WTSVariant* cfg = WTSVariant::createObject();
		cfg->append("active", "true");
		cfg->append("url", "tcp://127.0.0.1:59999");
		bool ok = ev.init(cfg);
		cfg->release();
		CHECK(ok);
		CHECK(fnConfirm() == 0); // 真实两参 create_server 收到 confirm=false (旧单参 typedef 下寄存器残留随机值或崩溃)

		// 正常 + NULL 入参混合测试
		ev.notify_log("tag1", "hello log");   // LOG 1
		ev.notify_log(nullptr, nullptr);      // LOG 2
		ev.notify_event("hello event");       // GRP 1
		ev.notify_event(nullptr);             // GRP 2
		ev.notify("trdA", "hello notify");    // TRD_NOTIFY 1
		ev.notify(nullptr, nullptr);          // TRD_NOTIFY 2

		WTSTradeInfo* trd = WTSTradeInfo::create("ec2607", "INE");
		trd->setPrice(1234.5);
		trd->setVolume(3);
		trd->setDirection(WDT_LONG);
		trd->setOffsetType(WOT_OPEN);
		WTSOrderInfo* ord = WTSOrderInfo::create();
		ord->setPrice(1234.5);
		ord->setVolume(3);
		ord->setVolLeft(1);
		ord->setDirection(WDT_LONG);
		ord->setOffsetType(WOT_OPEN);

		for (int i = 0; i < 20; ++i)
		{
			trd->setTradeID(std::to_string(i).c_str());
			ev.notify("trdA", (uint32_t)i + 1, "INE.ec2607", trd);
		}
		for (int i = 0; i < 20; ++i)
			ev.notify("trdA", (uint32_t)i + 1, "INE.ec2607", ord);

		trd->release();
		ord->release();

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (fnTopic("LOG") >= 2 && fnTopic("GRP_EVENT") >= 2 && fnTopic("TRD_NOTIFY") >= 2 &&
				fnTopic("TRD_TRADE") >= 20 && fnTopic("TRD_ORDER") >= 20)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}

		CHECK(fnTopic("LOG") == 2);
		CHECK(fnTopic("GRP_EVENT") == 2);
		CHECK(fnTopic("TRD_NOTIFY") == 2);
		CHECK(fnTopic("TRD_TRADE") == 20);
		CHECK(fnTopic("TRD_ORDER") == 20);

		// 不等待立即投递尾批并退出作用域触发析构:
		// worker 与析构 poll_one 串行接力保证每个 handler 恰好执行一次, 因此析构返回后总数必须精确等于投递数 (一条不丢、一条不重)!
		WTSTradeInfo* tailTrd = WTSTradeInfo::create("ec2607", "INE");
		tailTrd->setPrice(1235.0);
		tailTrd->setVolume(2);
		tailTrd->setDirection(WDT_LONG);
		tailTrd->setOffsetType(WOT_OPEN);
		WTSOrderInfo* tailOrd = WTSOrderInfo::create();
		tailOrd->setPrice(1235.0);
		tailOrd->setVolume(2);
		tailOrd->setVolLeft(2);
		tailOrd->setDirection(WDT_LONG);
		tailOrd->setOffsetType(WOT_OPEN);
		for (int i = 0; i < 5; ++i)
		{
			tailTrd->setTradeID(std::to_string(100 + i).c_str());
			ev.notify("trdA", (uint32_t)(101 + i), "INE.ec2607", tailTrd);
			ev.notify("trdA", (uint32_t)(101 + i), "INE.ec2607", tailOrd);
		}
		ev.notify_log("tail", "tail log 1");
		ev.notify_log("tail", "tail log 2");
		tailTrd->release();
		tailOrd->release();
	} // ~EventNotifier 执行 join + poll_one flush + destroy_server

	CHECK(fnTopic("LOG") == 4);
	CHECK(fnTopic("GRP_EVENT") == 2);
	CHECK(fnTopic("TRD_NOTIFY") == 2);
	CHECK(fnTopic("TRD_TRADE") == 25);
	CHECK(fnTopic("TRD_ORDER") == 25);
	CHECK(fnDestroyed() == destroyedBefore + 1);

	DLLHelper::free_library(hFake);

	if (g_fail != 0)
	{
		std::cerr << "test_event_notifier FAILED checks: " << g_fail << std::endl;
		return 1;
	}
	std::cout << "test_event_notifier PASSED: ABI confirm=false verified, worker+dtor flush delivered exact counts (LOG=4, GRP=2, NOTIFY=2, TRD=25/25), destroy=1" << std::endl;
	return 0;
}
