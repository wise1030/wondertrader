/*!
 * \file EventCaster.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "EventNotifier.h"
#include "WtHelper.h"

#include "../Share/TimeUtils.hpp"
#include "../Share/DLLHelper.hpp"

#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSCollection.hpp"
#include "../Includes/WTSVariant.hpp"

#include "../WTSTools/WTSLogger.h"

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/writer.h>
namespace rj = rapidjson;

USING_NS_WTP;

void on_mq_log(uint32_t id, const char* message, bool bServer)
{
	(void)id; (void)message; (void)bServer;
}

EventNotifier::EventNotifier()
	: _mq_sid(0)
	, _creator(NULL)
	, _remover(NULL)
	, _publisher(NULL)
	, _register(NULL)
	, _stopped(false)
{
	
}


EventNotifier::~EventNotifier()
{
	_stopped.store(true, std::memory_order_release);
	if (_worker)
	{
		if (_worker->joinable())
			_worker->join();
		_worker.reset();
	}

	// 复核修正 (P2-5): worker 已 join 退出后, 由析构线程单线程用 poll_one 逐任务排空残余队列:
	// 1) 每个任务恰好执行一次 (不与 worker 并发, 不会重复也不会遗漏);
	// 2) 单任务异常不中断后续残余任务 flush;
	// 3) trade/order lambda 已去掉内部 !_stopped 判断, 析构 flush 时最后一批成交/委托与日志/事件一样真实发出 (全部发完后再 _remover 销毁 MQ)。
	try
	{
		if (_asyncio.stopped())
			_asyncio.reset();
		for (;;)
		{
			try
			{
				if (_asyncio.poll_one() == 0)
					break;
			}
			catch (...)
			{
				// 单个 handler 异常仅跳过该 handler, 继续 flush 后续任务
			}
		}
	}
	catch (...) {}

	_asyncio.stop();

	if (_remover && _mq_sid != 0)
	{
		_remover(_mq_sid);
		_mq_sid = 0;
	}
}

bool EventNotifier::init(WTSVariant* cfg)
{
	if (!cfg || !cfg->getBoolean("active"))
		return false;

	// 若重复 init 且旧 server 尚在, 先销毁旧 server 防旧 server id 泄漏留在 MQManager
	if (_mq_sid != 0 && _remover)
	{
		_remover(_mq_sid);
		_mq_sid = 0;
	}

	const char* urlCStr = cfg->getCString("url");
	_url = urlCStr ? urlCStr : "";
	if (_url.empty())
	{
		WTSLogger::error("EventNotifier empty mq url in config");
		return false;
	}
	std::string module = DLLHelper::wrap_module("WtMsgQue", "lib");
	std::string dllpath = WtHelper::getCWD() + module;
	if (!StdFile::exists(dllpath.c_str()))
		dllpath = WtHelper::getInstDir() + module;

	DllHandle dllInst = DLLHelper::load_library(dllpath.c_str());
	if (dllInst == NULL)
	{
		WTSLogger::error("MQ module {} loading failed", dllpath.c_str());
		return false;
	}

	_creator = (FuncCreateMQServer)DLLHelper::get_symbol(dllInst, "create_server");
	_remover = (FuncDestroyMQServer)DLLHelper::get_symbol(dllInst, "destroy_server");
	_publisher = (FundPublishMessage)DLLHelper::get_symbol(dllInst, "publish_message");
	_register = (FuncRegCallbacks)DLLHelper::get_symbol(dllInst, "regiter_callbacks");

	// F2: 四个必需符号必须全部有效
	if (!_creator || !_remover || !_publisher || !_register)
	{
		DLLHelper::free_library(dllInst);
		_creator = nullptr; _remover = nullptr; _publisher = nullptr; _register = nullptr;
		WTSLogger::error("MQ module {} missing required symbols", dllpath.c_str());
		return false;
	}

	_register(on_mq_log);
	// 复核修正: create_server 真实为两参 (url, confirm); 传 confirm=false 避免无订阅者时发布线程抱消息睡 60s 做 confirm 等待
	_mq_sid = _creator(_url.c_str(), false);
	if (_mq_sid == 0)
	{
		WTSLogger::error("EventNotifier create MQ server failed for channel {}", _url.c_str());
		_creator = nullptr; _remover = nullptr; _publisher = nullptr; _register = nullptr;
		DLLHelper::free_library(dllInst); // 复核修正: 原此失败分支漏 free_library 泄一次 dlopen 引用
		return false;
	}

	WTSLogger::info("EventNotifier initialized with channel {}", _url.c_str());

	if (_worker == NULL)
	{
		_stopped.store(false, std::memory_order_release);
		_worker.reset(new StdThread([this]() {
			while (!_stopped.load(std::memory_order_acquire))
			{
				try
				{
					if (_asyncio.stopped())
						_asyncio.reset();
					std::size_t n = _asyncio.poll(); // 非阻塞跑完当前就绪队列全部任务
					if (n == 0)
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				catch (const std::exception& e)
				{
					try { WTSLogger::error("EventNotifier worker exception: {}", e.what()); } catch (...) {} // 复核加固: 日志调用自身再包 try 防异常逃出线程入口触发 terminate
					if (_asyncio.stopped())
						_asyncio.reset();
				}
				catch (...)
				{
					if (_asyncio.stopped())
						_asyncio.reset();
				}
			}
		}));
	}

	return true;
}

void EventNotifier::notify_log(const char* tag, const char* message)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string strTag = tag ? tag : "";
		const std::string strMsg = message ? message : "";
		_asyncio.post([this, strTag, strMsg]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("tag", rj::Value(strTag.c_str(), allocator), allocator);
					root.AddMember("time", TimeUtils::getLocalTimeNow(), allocator);
					root.AddMember("message", rj::Value(strMsg.c_str(), allocator), allocator);

					rj::StringBuffer sb;
					rj::PrettyWriter<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}

				if (_publisher)
					_publisher(_mq_sid, "LOG", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::notify_event(const char* message)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string strMsg = message ? message : "";
		_asyncio.post([this, strMsg]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("time", TimeUtils::getLocalTimeNow(), allocator);
					root.AddMember("message", rj::Value(strMsg.c_str(), allocator), allocator);

					rj::StringBuffer sb;
					rj::PrettyWriter<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}
				if (_publisher)
					_publisher(_mq_sid, "GRP_EVENT", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::notify(const char* trader, const char* message)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string strTrader = trader ? trader : "";
		const std::string strMsg = message ? message : "";
		_asyncio.post([this, strTrader, strMsg]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("trader", rj::Value(strTrader.c_str(), allocator), allocator);
					root.AddMember("time", TimeUtils::getLocalTimeNow(), allocator);
					root.AddMember("message", rj::Value(strMsg.c_str(), allocator), allocator);

					rj::StringBuffer sb;
					rj::PrettyWriter<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}
				if (_publisher)
					_publisher(_mq_sid, "TRD_NOTIFY", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

namespace
{
	// F2: RAII 引用计数守卫 —— lambda 正常执行完、未执行被销毁 (停机残余任务随 _asyncio 析构)、post 抛异常三条路径都恰好 release 一次
	struct WtsObjRefGuard
	{
		WTSObject* p;
		explicit WtsObjRefGuard(WTSObject* obj) : p(obj) { if (p) p->retain(); }
		~WtsObjRefGuard() { if (p) p->release(); }
	};
}

void EventNotifier::notify(const char* trader, uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo)
{
	if (trdInfo == NULL || _mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	std::string strTrader = trader ? trader : "";
	std::string strCode = stdCode ? stdCode : "";
	try
	{
		std::shared_ptr<WtsObjRefGuard> guard = std::make_shared<WtsObjRefGuard>(trdInfo);
		_asyncio.post([this, strTrader, strCode, localid, trdInfo, guard]() {
			try
			{
				std::string data;
				tradeToJson(strTrader.c_str(), localid, strCode.c_str(), trdInfo, data);
				if (_publisher && _mq_sid != 0)
					_publisher(_mq_sid, "TRD_TRADE", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::notify(const char* trader, uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo)
{
	if (ordInfo == NULL || _mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	std::string strTrader = trader ? trader : "";
	std::string strCode = stdCode ? stdCode : "";
	try
	{
		// F2: 原代码只 ordInfo->retain() 从不 release(), 每条推送必漏 1 个对象引用导致池对象永久无法回收; 现由 RAII guard 保证配对释放
		std::shared_ptr<WtsObjRefGuard> guard = std::make_shared<WtsObjRefGuard>(ordInfo);
		_asyncio.post([this, strTrader, strCode, localid, ordInfo, guard]() {
			try
			{
				std::string data;
				orderToJson(strTrader.c_str(), localid, strCode.c_str(), ordInfo, data);
				if (_publisher && _mq_sid != 0)
					_publisher(_mq_sid, "TRD_ORDER", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::tradeToJson(const char* trader, uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo, std::string& output)
{
	if(trdInfo == NULL)
	{
		output = "{}";
		return;
	}

	bool isLong = (trdInfo->getDirection() == WDT_LONG);
	bool isOpen = (trdInfo->getOffsetType() == WOT_OPEN);
	bool isToday = (trdInfo->getOffsetType() == WOT_CLOSETODAY);

	{
		rj::Document root(rj::kObjectType);
		rj::Document::AllocatorType &allocator = root.GetAllocator();

		root.AddMember("trader", rj::Value(trader, allocator), allocator);
		root.AddMember("time", TimeUtils::getLocalTimeNow(), allocator);
		root.AddMember("localid", localid, allocator);
		root.AddMember("code", rj::Value(stdCode, allocator), allocator);
		root.AddMember("islong", isLong, allocator);
		root.AddMember("isopen", isOpen, allocator);
		root.AddMember("istoday", isToday, allocator);

		root.AddMember("volume", trdInfo->getVolume(), allocator);
		root.AddMember("price", trdInfo->getPrice(), allocator);

		rj::StringBuffer sb;
		rj::PrettyWriter<rj::StringBuffer> writer(sb);
		root.Accept(writer);

		output = sb.GetString();
	}
}

void EventNotifier::orderToJson(const char* trader, uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo, std::string& output)
{
	if (ordInfo == NULL)
	{
		output = "{}";
		return;
	}

	bool isLong = (ordInfo->getDirection() == WDT_LONG);
	bool isOpen = (ordInfo->getOffsetType() == WOT_OPEN);
	bool isToday = (ordInfo->getOffsetType() == WOT_CLOSETODAY);
	bool isCanceled = (ordInfo->getOrderState() == WOS_Canceled);

	{
		rj::Document root(rj::kObjectType);
		rj::Document::AllocatorType &allocator = root.GetAllocator();

		root.AddMember("trader", rj::Value(trader, allocator), allocator);
		root.AddMember("time", TimeUtils::getLocalTimeNow(), allocator);
		root.AddMember("localid", localid, allocator);
		root.AddMember("code", rj::Value(stdCode, allocator), allocator);
		root.AddMember("islong", isLong, allocator);
		root.AddMember("isopen", isOpen, allocator);
		root.AddMember("istoday", isToday, allocator);
		root.AddMember("canceled", isCanceled, allocator);

		root.AddMember("total", ordInfo->getVolume(), allocator);
		root.AddMember("left", ordInfo->getVolLeft(), allocator);
		root.AddMember("traded", ordInfo->getVolTraded(), allocator);
		root.AddMember("price", ordInfo->getPrice(), allocator);
		root.AddMember("state", rj::Value(ordInfo->getStateMsg(), allocator), allocator);

		rj::StringBuffer sb;
		rj::PrettyWriter<rj::StringBuffer> writer(sb);
		root.Accept(writer);

		output = sb.GetString();
	}
}

void EventNotifier::notify_chart_index(uint64_t time, const char* straId, const char* idxName, const char* lineName, double val)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string sid = straId ? straId : "";
		const std::string iname = idxName ? idxName : "";
		const std::string lname = lineName ? lineName : "";
		_asyncio.post([this, time, sid, iname, lname, val]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("strategy", rj::Value(sid.c_str(), allocator), allocator);
					root.AddMember("index_name", rj::Value(iname.c_str(), allocator), allocator);
					root.AddMember("line_name", rj::Value(lname.c_str(), allocator), allocator);
					root.AddMember("time", time, allocator);
					root.AddMember("value", val, allocator);

					rj::StringBuffer sb;
					rj::PrettyWriter<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}
				if (_publisher)
					_publisher(_mq_sid, "CHART_INDEX", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::notify_chart_marker(uint64_t time, const char* straId, double price, const char* icon, const char* tag)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string sid = straId ? straId : "";
		const std::string sIcon = icon ? icon : "";
		const std::string sTag = tag ? tag : "";
		_asyncio.post([this, time, sid, sIcon, sTag, price]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("strategy", rj::Value(sid.c_str(), allocator), allocator);
					root.AddMember("icon", rj::Value(sIcon.c_str(), allocator), allocator);
					root.AddMember("tag", rj::Value(sTag.c_str(), allocator), allocator);
					root.AddMember("time", time, allocator);
					root.AddMember("price", price, allocator);

					rj::StringBuffer sb;
					rj::Writer<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}
				if (_publisher)
					_publisher(_mq_sid, "CHART_MARKER", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}

void EventNotifier::notify_trade(const char* straId, const char* stdCode, bool isLong, bool isOpen, uint64_t curTime, double price, const char* userTag)
{
	if (_mq_sid == 0 || _stopped.load(std::memory_order_acquire))
		return;

	try
	{
		const std::string sid = straId ? straId : "";
		const std::string code = stdCode ? stdCode : "";
		const std::string tag = userTag ? userTag : "";
		_asyncio.post([this, sid, code, tag, isLong, isOpen, curTime, price]() {
			try
			{
				std::string data;
				{
					rj::Document root(rj::kObjectType);
					rj::Document::AllocatorType &allocator = root.GetAllocator();

					root.AddMember("strategy", rj::Value(sid.c_str(), allocator), allocator);
					root.AddMember("code", rj::Value(code.c_str(), allocator), allocator);
					root.AddMember("tag", rj::Value(tag.c_str(), allocator), allocator);
					root.AddMember("long", isLong, allocator);
					root.AddMember("open", isOpen, allocator);
					root.AddMember("time", curTime, allocator);
					root.AddMember("price", price, allocator);

					rj::StringBuffer sb;
					rj::Writer<rj::StringBuffer> writer(sb);
					root.Accept(writer);

					data = sb.GetString();
				}
				if (_publisher)
					_publisher(_mq_sid, "STRA_TRADE", data.c_str(), (uint32_t)data.size());
			}
			catch (...) {}
		});
	}
	catch (...) {}
}