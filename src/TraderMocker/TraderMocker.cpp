#include "TraderMocker.h"

#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/WTSError.hpp"

#include "../Share/TimeUtils.hpp"
#include "../Share/decimal.h"
#include "../Share/StrUtil.hpp"

#include <boost/bind.hpp>
#include <boost/filesystem.hpp>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
namespace rj = rapidjson;

//By Wesley @ 2022.01.05
#include "../Share/fmtlib.h"
template<typename... Args>
inline void write_log(ITraderSpi* sink, WTSLogLevel ll, const char* format, const Args&... args)
{
	if (sink == NULL)
		return;

	std::string buffer = fmtutil::format(format, args...);

	sink->handleTraderLog(ll, buffer.c_str());
}

extern "C"
{
	EXPORT_FLAG ITraderApi* createTrader()
	{
		TraderMocker *instance = new TraderMocker();
		return instance;
	}

	EXPORT_FLAG void deleteTrader(ITraderApi* &trader)
	{
		if (NULL != trader)
		{
			delete trader;
			trader = NULL;
		}
	}
}

std::vector<uint32_t> splitVolume(uint32_t vol, uint32_t minQty = 1, uint32_t maxQty = 100)
{
	uint32_t length = maxQty - minQty + 1;
	std::vector<uint32_t> ret;
	if (vol <= minQty)
	{
		ret.emplace_back(vol);
	}
	else
	{
		uint32_t left = vol;
		srand((uint32_t)time(NULL));
		while (left > 0)
		{
			uint32_t curVol = minQty + (uint32_t)rand() % length;

			if (curVol >= left)
				curVol = left;

			if (curVol == 0)
				continue;

			ret.emplace_back(curVol);
			left -= curVol;
		}
	}

	return ret;
}
TraderMocker::TraderMocker()
	: _terminated(false)
	, _listener(NULL)
	, _generation(0)
	, _ticks(NULL)
	, _orders(NULL)
	, _awaits(NULL)
	, _trades(NULL)
	, _b_socket(NULL)
	, _max_tick_time(0)
	, _last_match_time(0)
{
	_auto_order_id = (uint32_t)((TimeUtils::getLocalTimeNow() - TimeUtils::makeTime(20200101, 0)) / 1000 * 100);
	_auto_trade_id = (uint32_t)((TimeUtils::getLocalTimeNow() - TimeUtils::makeTime(20200101, 0)) / 1000 * 300);
	_auto_entrust_id = (uint32_t)((TimeUtils::getLocalTimeNow() - TimeUtils::makeTime(20200101, 0)) / 1000 * 100);
}


TraderMocker::~TraderMocker()
{
	disconnect();
	{
		StdUniqueLock slock(_socketMtx);
		if (_b_socket != NULL)
		{
			boost::system::error_code ec;
			_b_socket->close(ec);
			delete _b_socket;
			_b_socket = NULL;
		}
	}
	if (_orders)
		_orders->release();

	if (_trades)
		_trades->release();

	if (_ticks)
		_ticks->release();
}

uint32_t TraderMocker::makeTradeID()
{
	return ++_auto_trade_id;
}

uint32_t TraderMocker::makeOrderID()
{
	return ++_auto_order_id;
}

bool TraderMocker::makeEntrustID(char* buffer, int length)
{
	if (buffer == NULL || length == 0)
		return false;

	try
	{
		fmtutil::format_to_n(buffer, (size_t)length, "me.{}.{}.{}", TimeUtils::getCurDate(), _mocker_id, _auto_entrust_id++);
		return true;
	}
	catch (...)
	{

	}

	return false;
}

int TraderMocker::orderInsert(WTSEntrust* entrust)
{
	if (entrust == NULL)
	{
		return 0;
	}
	if (_terminated.load(std::memory_order_acquire))
		return -1;

	// 复核修正 (P1-10b): 用带自定义 deleter 的 shared_ptr 管理 retain/release —— 若 post 抛异常、lambda 提前 return、
	// 或停机后 io_service 析构未执行 handler, 都会恰好 release 一次, 不泄漏也不重复释放。
	entrust->retain();
	std::shared_ptr<WTSEntrust> entKeep(entrust, [](WTSEntrust* p) { if (p) p->release(); });
	const uint64_t gen = _generation.load(std::memory_order_acquire);

	_io_service.post([this, entKeep, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		WTSEntrust* entrust = entKeep.get();
		StdUniqueLock lock(_mutex_api);

		WTSContractInfo* ct = entrust->getContractInfo();
		if (ct == NULL && _bd_mgr != NULL)
			ct = _bd_mgr->getContract(entrust->getCode(), entrust->getExchg());

		bool bPass = false;
		std::string msg;
		do
		{
			if (ct == NULL)
			{
				bPass = false;
				msg = "品种不存在";
				break;
			}
			WTSCommodityInfo* commInfo = ct->getCommInfo();
			if (commInfo == NULL)
			{
				bPass = false;
				msg = "品种信息不存在";
				break;
			}

			if (entrust->getPriceType() == WPT_ANYPRICE && commInfo->getPriceMode() == PM_Limit)
			{
				bPass = false;
				msg = "价格类型不合法";
				break;
			}

			if ((commInfo->getCategoty() == CC_Stock) && (entrust->getOffsetType() == WOT_OPEN) && !decimal::eq(decimal::mod(entrust->getVolume(), 100), 0))
			{
				bPass = false;
				msg = "股票买入数量必须为100的整数倍";
				break;
			}

			if(!commInfo->canShort() && entrust->getDirection() == WDT_SHORT)
			{
				bPass = false;
				msg = "股票不能做空";
				break;
			}

			if(!decimal::eq(entrust->getPrice(), 0))
			{
				double pricetick = commInfo->getPriceTick();
				double v = entrust->getPrice() / pricetick;
				(void)v;
				if (!decimal::eq(decimal::mod(entrust->getPrice(), pricetick), 0))
				{
					bPass = false;
					msg = "委托价格不合法";
					break;
				}
			}

			if (entrust->getOffsetType() == WOT_OPEN)
			{
				bPass = true;
				break;
			}

			if (commInfo->getCoverMode() == CM_None)
			{
				bPass = true;
				break;
			}

			if (commInfo->getCoverMode() == CM_CoverToday && (entrust->getOffsetType() == WOT_CLOSE || entrust->getOffsetType() == WOT_CLOSEYESTERDAY))
			{
				bPass = false;
				msg = "没有足够的可平仓位";
				break;
			}

			auto it = _positions.find(ct->getFullCode());
			if(it == _positions.end())
			{
				bPass = false;
				msg = "没有足够的可平仓位";
				break;
			}

			PosItem& pItem = (PosItem&)it->second;
			bool isLong = entrust->getDirection() == WDT_LONG;

			double validQty = isLong ? (pItem._long._volume - pItem._long._frozen) : (pItem._short._volume - pItem._short._frozen);
			if(decimal::lt(validQty, entrust->getVolume()))
			{
				bPass = false;
				msg = "没有足够的可平仓位";
				break;
			}

			if(isLong)
			{
				pItem._long._frozen += entrust->getVolume();
			}
			else
			{
				pItem._short._frozen += entrust->getVolume();
			}

			bPass = true;
			msg = "下单成功";

		} while (false);

		if(bPass)
		{
			WTSOrderInfo* ordInfo = WTSOrderInfo::create();
			if (ordInfo == NULL)
				return;
			ordInfo->setContractInfo(ct);
			ordInfo->setCode(entrust->getCode());
			ordInfo->setExchange(entrust->getExchg());
			ordInfo->setDirection(entrust->getDirection());
			ordInfo->setOffsetType(entrust->getOffsetType());
			ordInfo->setUserTag(entrust->getUserTag());
			ordInfo->setPrice(entrust->getPrice());
			thread_local static char str[64];
			fmtutil::format_to_n(str, sizeof(str), "mo.{}.{}", _mocker_id, makeOrderID());
			ordInfo->setOrderID(str);
			ordInfo->setStateMsg(msg.c_str());
			ordInfo->setOrderState(WOS_NotTraded_Queuing);
			ordInfo->setOrderTime(TimeUtils::getLocalTimeNow());
			ordInfo->setVolume(entrust->getVolume());
			ordInfo->setVolLeft(entrust->getVolume());
			ordInfo->setPriceType(entrust->getPriceType());
			ordInfo->setOrderFlag(entrust->getOrderFlag());

			// 复核修正: _listener 改原子并取局部快照, 消除「if 判非空后被 registerSpi(NULL) 置空再解引用」TOCTOU 空指针崩
			if (ITraderSpi* spi = _listener.load())
			{
				spi->onRspEntrust(entrust, NULL);
				spi->onPushOrder(ordInfo);
			}

			_codes.insert(ct->getFullCode());

			if (ITraderSpi* spi = _listener.load())
				write_log(spi, LL_INFO, "共有{}个品种有待撮合订单", _codes.size());

			if (_orders == NULL)
				_orders = WTSArray::create();
			_orders->append(ordInfo, false);

			if (_awaits == NULL)
				_awaits = OrderCache::create();

			_awaits->add(ordInfo->getOrderID(), ordInfo, true);

			save_positions();
		}
		else
		{
			WTSError* err = WTSError::create(WEC_ORDERINSERT, msg.c_str());
			if (ITraderSpi* spi = _listener.load())
				spi->onRspEntrust(entrust, err);
			if (err) err->release();
		}
	});

	return 0;
}

int32_t TraderMocker::match_once()
{
	if (_terminated || _orders == NULL || _orders->size() == 0 || _ticks == NULL)
		return 0;
	
	int32_t count = 0;
	for (const std::string& fullcode : _codes)
	{
		if (_terminated)
			return count;

		std::string code, exchg;
		auto pos = fullcode.find(".");
		exchg = fullcode.substr(0, pos);
		code = fullcode.substr(pos + 1);

		if (_bd_mgr == NULL)
			break;
		WTSContractInfo* ct = _bd_mgr->getContract(code.c_str(), exchg.c_str());
		if (ct == NULL)
			continue;

		WTSCommodityInfo* commInfo = ct->getCommInfo();

		WTSTickData* curTick = (WTSTickData*)_ticks->grab(fullcode);
		if (curTick && strcmp(curTick->code(), ct->getCode())==0)
		{
			StdUniqueLock lock(_mtx_awaits);
			uint64_t tickTime = (uint64_t)curTick->actiondate() * 1000000000 + curTick->actiontime();
			if (decimal::gt(curTick->price(), 0) /*&& tickTime >= _last_match_time*/)
			{
				//开始处理订单
				//处理记录
				std::vector<std::string> to_erase;

				for (auto it = _awaits->begin(); it != _awaits->end(); it++)
				{
					WTSOrderInfo* ordInfo = (WTSOrderInfo*)it->second;
					if (ordInfo->getVolLeft() == 0 || strcmp(ordInfo->getCode(), curTick->code()) != 0)
						continue;

					bool isBuy = (ordInfo->getDirection() == WDT_LONG && ordInfo->getOffsetType() == WOT_OPEN) || (ordInfo->getDirection() != WDT_LONG && ordInfo->getOffsetType() != WOT_OPEN);

					double uPrice, uVolume;
					if (isBuy)
					{
						uPrice = curTick->askprice(0);
						uVolume = curTick->askqty(0);
					}
					else
					{
						uPrice = curTick->bidprice(0);
						uVolume = curTick->bidqty(0);
					}

					if (decimal::eq(uVolume, 0))
						continue;					

					if (_use_newpx)
					{
						uPrice = curTick->price();
					}

					if (decimal::eq(uPrice, 0))
						continue;

					double target = ordInfo->getPrice();
					//买入的时候,委托价格小于最新价则不成交,卖出的时候,委托价大于最新价则不成交
					if (ordInfo->getPriceType() == WPT_LIMITPRICE && ((isBuy && decimal::lt(target, uPrice)) || (!isBuy && decimal::gt(target, uPrice))))
						continue;

					count++;

					double maxVolume = min(uVolume, ordInfo->getVolLeft());
					std::vector<uint32_t> ayVol = splitVolume((uint32_t)maxVolume, (uint32_t)_min_qty, (uint32_t)_max_qty);
					for (uint32_t curVol : ayVol)
					{

						WTSTradeInfo* trade = WTSTradeInfo::create(curTick->code(), curTick->exchg());
						trade->setDirection(ordInfo->getDirection());
						trade->setOffsetType(ordInfo->getOffsetType());
						trade->setContractInfo(ct);

						trade->setPrice(uPrice);
						trade->setVolume(curVol);

						trade->setRefOrder(ordInfo->getOrderID());

						char str[64];
						fmtutil::format_to_n(str, sizeof(str), "mt.{}.{}", _mocker_id, makeTradeID());
						trade->setTradeID(str);

						trade->setTradeTime(TimeUtils::getLocalTimeNow());
						trade->setUserTag(ordInfo->getUserTag());

						//更新订单数据
						ordInfo->setVolLeft(ordInfo->getVolLeft() - curVol);
						ordInfo->setVolTraded(ordInfo->getVolTraded() - curVol);
						if (decimal::eq(ordInfo->getVolLeft(), 0))
						{
							ordInfo->setOrderState(WOS_AllTraded);
							ordInfo->setStateMsg("AllTrd");
							to_erase.emplace_back(ordInfo->getOrderID());
						}
						else
						{
							ordInfo->setOrderState(WOS_PartTraded_Queuing);
							ordInfo->setStateMsg("PartTrd");
						}

						PosItem& pItem = _positions[ct->getFullCode()];
						//第一次的话要给代码和交易所赋值
						if(strlen(pItem._code) == 0)
						{
							wt_strncpy_s(pItem._code, sizeof(pItem._code), ct->getCode());
							wt_strncpy_s(pItem._exchg, sizeof(pItem._exchg), ct->getExchg());
						}

						if(commInfo->getCoverMode() == CM_None)
						{

						}
						else
						{
							if (ordInfo->getDirection() == WDT_LONG)
							{
								if (ordInfo->getOffsetType() == WOT_OPEN)
								{
									pItem._long._volume += curVol;
								}
								else
								{
									pItem._long._volume -= curVol;
									pItem._long._frozen -= curVol;
								}
							}
							else
							{
								if (ordInfo->getOffsetType() == WOT_OPEN)
								{
									pItem._short._volume += curVol;
								}
								else
								{
									pItem._short._volume -= curVol;
									pItem._short._frozen -= curVol;
								}
							}
						}
						

						if (ITraderSpi* spi = _listener.load())
						{
							StdUniqueLock lock(_mutex_api);
							spi->onPushOrder(ordInfo);
							spi->onPushTrade(trade);
						}

						if (_trades == NULL)
							_trades = WTSArray::create();

						_trades->append(trade, false);
					}
				}

				if (count > 0)
				{
					//write_log(_listener,LL_INFO, "[TraderMocker]触发 %s.%s 开多 %u 条,价格:%u", tick->exchg(), tick->code(), iCount, uPrice);
					for (const std::string& oid : to_erase)
					{
						_awaits->remove(oid);
					}
				}
			}
		}

		if(curTick)
			curTick->release();
	}

	_last_match_time = _max_tick_time;

	_ticks->clear();

	if(count > 0)
		save_positions();

	return count;
}

//////////////////////////////////////////////////////////////////////////

bool TraderMocker::init(WTSVariant *params)
{
	_millisecs = params->getUInt32("span");
	_use_newpx = params->getBoolean("newpx");
	_mocker_id = params->getUInt32("mockerid");
	_max_qty = params->getDouble("maxqty");
	_min_qty = params->getDouble("minqty");

	_udp_port = params->getInt32("udp_port");

	boost::asio::ip::address addr = boost::asio::ip::address::from_string("0.0.0.0");
	_broad_ep = boost::asio::ip::udp::endpoint(addr, _udp_port);

	if (decimal::eq(_max_qty, 0))
		_max_qty = 100;

	if (decimal::eq(_min_qty, 0))
		_min_qty = 1;

	//加载持仓数据
	std::stringstream ss;
	ss << "./mocker_" << _mocker_id << "/";
	std::string path = ss.str();
	boost::filesystem::create_directories(path.c_str());

	_pos_file = path;
	_pos_file += "positions.json";

	return true;
}

void TraderMocker::load_positions()
{
	if (!boost::filesystem::exists(_pos_file.c_str()))
		return;

	std::string json;
	StdFile::read_file_content(_pos_file.c_str(), json);

	rj::Document root;
	root.Parse(json.c_str());
	if (root.HasParseError())
		return;

	if(root.HasMember("positions"))
	{//读取仓位
		double total_profit = 0;
		double total_dynprofit = 0;
		const rj::Value& jPos = root["positions"];
		if (!jPos.IsNull() && jPos.IsArray())
		{
			for (const rj::Value& pItem : jPos.GetArray())
			{
				const char* exchg = pItem["exchg"].GetString();
				const char* code = pItem["code"].GetString();
				if (_bd_mgr == NULL) continue;
				WTSContractInfo* ct = _bd_mgr->getContract(code, exchg);
				if (ct == NULL)
					continue;

				PosItem& pInfo = _positions[ct->getFullCode()];
				strcpy(pInfo._code, ct->getCode());
				strcpy(pInfo._exchg, ct->getExchg());
				
				pInfo._long._volume = pItem["long"]["volume"].GetDouble();

				pInfo._short._volume = pItem["short"]["volume"].GetDouble();
			}
		}
	}

	if (_listener)
		write_log(_listener, LL_INFO, "[TraderMocker]共加载{}条持仓数据", _positions.size());
}

void TraderMocker::save_positions()
{
	rj::Document root(rj::kObjectType);

	{//持仓数据保存
		rj::Value jPos(rj::kArrayType);

		rj::Document::AllocatorType &allocator = root.GetAllocator();

		for (auto& v : _positions)
		{
			const char* fullcode = v.first.c_str();
			const PosItem& pInfo = v.second;

			rj::Value pItem(rj::kObjectType);
			pItem.AddMember("exchg", rj::Value(pInfo._exchg, allocator), allocator);
			pItem.AddMember("code", rj::Value(pInfo._code, allocator), allocator);

			{
				rj::Value dItem(rj::kObjectType);
				dItem.AddMember("volume", pInfo._long._volume, allocator);

				pItem.AddMember("long", dItem, allocator);
			}

			{
				rj::Value dItem(rj::kObjectType);
				dItem.AddMember("volume", pInfo._short._volume, allocator);

				pItem.AddMember("short", dItem, allocator);
			}


			jPos.PushBack(pItem, allocator);
		}

		root.AddMember("positions", jPos, allocator);
	}

	{
        rj::StringBuffer sb;
        rj::PrettyWriter<rj::StringBuffer> writer(sb);
        root.Accept(writer);
        StdFile::write_file_content(_pos_file.c_str(), sb.GetString());

	}
}

void TraderMocker::release()
{
	// F5: release 与 disconnect 统一走幂等停机清理 (重复调用安全)
	disconnect();
}

void TraderMocker::registerSpi(ITraderSpi *listener)
{
	_listener = listener;
	// F5: 注销 SPI 时 listener 传 NULL 必须判空 (原实现无条件 listener->getBaseDataMgr() 解引用空指针 SIGSEGV; 其余 Trader* 网关均有 if 判空)
	if (listener)
		_bd_mgr = listener->getBaseDataMgr();
}

void TraderMocker::reconn_udp()
{
	StdUniqueLock slock(_socketMtx);
	if (_terminated.load(std::memory_order_acquire))
		return;
	try
	{
		if (_b_socket != NULL)
		{
			boost::system::error_code ec;
			_b_socket->close(ec);
			delete _b_socket;
			_b_socket = NULL;
		}

		_b_socket = new boost::asio::ip::udp::socket(_io_service);

		_b_socket->open(_broad_ep.protocol());
		_b_socket->set_option(boost::asio::ip::udp::socket::reuse_address(true));
		_b_socket->set_option(boost::asio::ip::udp::socket::broadcast(true));
		_b_socket->bind(_broad_ep);

		_b_socket->async_receive_from(boost::asio::buffer(_b_buffer), _broad_ep,
			boost::bind(&TraderMocker::handle_read, this,
			boost::asio::placeholders::error,
			boost::asio::placeholders::bytes_transferred, true));
	}
	catch (const std::exception& e)
	{
		if (_b_socket != NULL)
		{
			boost::system::error_code ec;
			_b_socket->close(ec);
			delete _b_socket;
			_b_socket = NULL;
		}
		if (ITraderSpi* spi = _listener.load())
			write_log(spi, LL_ERROR, "[TraderMocker] reconn_udp failed: {}", e.what());
	}
}

void TraderMocker::connect()
{
	StdUniqueLock lifeLock(_lifeMtx);
	// 若存在旧连接线程先完整停机 join, 再递增代际号使旧 lambda 作废, 最后复位 _terminated 与 _io_service
	_terminated.store(true, std::memory_order_release);
	_io_service.stop();
	for (StdThreadPtr* pth : { &_thrd_worker, &_thrd_match })
	{
		if (*pth && (*pth)->joinable())
		{
			if ((*pth)->get_id() != std::this_thread::get_id())
			{
				(*pth)->join();
				pth->reset();
			}
		}
		else if (*pth)
		{
			pth->reset();
		}
	}

	// 复核修正 (P1-10b/c): 每次新连接递增代际号, 队列里残留的旧代际下单/撤单/查询任务在重连后执行时会被直接丢弃, 不会在新连接上复活补单
	const uint64_t gen = _generation.fetch_add(1, std::memory_order_acq_rel) + 1;
	_terminated.store(false, std::memory_order_release);
	_io_service.reset();
	reconn_udp();

	_thrd_worker.reset(new StdThread(boost::bind(&boost::asio::io_service::run, &_io_service)));

	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		StdUniqueLock lock(_mutex_api);

		load_positions();

		if (ITraderSpi* spi = _listener.load())
			spi->handleEvent(WTE_Connect, 0);
	});
}

void TraderMocker::disconnect()
{
	StdUniqueLock lifeLock(_lifeMtx);
	// 复核修正 (P1-10a/c):
	// 1) self-thread 调用 (策略在 mock 回调内触发 release/disconnect) 时绝不 reset 仍 joinable 的 std::thread shared_ptr (会 std::terminate!),
	//    保留该 shared_ptr 由后续外部控制线程再次 disconnect 时 join+reset; 非 self 的线程正常 join+reset;
	// 2) _b_socket 的 close/delete 与 worker reconn_udp 全部在同一把 _socketMtx 下互斥, 且 delete 只在确认 worker 已 join 后执行, 杜绝跨线程 delete UAF。
	_terminated.store(true, std::memory_order_release);
	_generation.fetch_add(1, std::memory_order_acq_rel);
	_io_service.stop();

	{
		StdUniqueLock slock(_socketMtx);
		if (_b_socket)
		{
			boost::system::error_code ec;
			_b_socket->close(ec);
		}
	}

	bool sawSelf = false;
	for (StdThreadPtr* pth : { &_thrd_match, &_thrd_worker })
	{
		if (!*pth)
			continue;
		if ((*pth)->joinable() && (*pth)->get_id() == std::this_thread::get_id())
		{
			sawSelf = true;
			continue; // 保留 shared_ptr 不 reset, 防 self joinable thread 析构 terminate
		}
		if ((*pth)->joinable())
			(*pth)->join();
		pth->reset();
	}

	if (!sawSelf)
	{
		StdUniqueLock slock(_socketMtx);
		if (_b_socket != NULL)
		{
			boost::system::error_code ec;
			_b_socket->close(ec);
			delete _b_socket;
			_b_socket = NULL;
		}
	}
}

bool TraderMocker::isConnected()
{
	return _thrd_match != NULL;
}

int TraderMocker::login(const char* user, const char* pass, const char* productInfo)
{
	// 复核修正 (P1-10a): 防止重复 login 在未停旧撮合线程时直接 reset 覆盖 joinable std::thread 导致 std::terminate
	if (_thrd_match && _thrd_match->joinable())
	{
		if (_thrd_match->get_id() == std::this_thread::get_id())
			return 0;
		if (!_terminated.load(std::memory_order_acquire))
			return 0; // 撮合线程已在运行, 幂等跳过重复创建
		_thrd_match->join();
		_thrd_match.reset();
	}
	_thrd_match.reset(new StdThread([this]() {
		while (!_terminated.load(std::memory_order_acquire))
		{
			match_once();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}));

	const uint64_t gen = _generation.load(std::memory_order_acquire);
	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		StdUniqueLock lock(_mutex_api);

		if (ITraderSpi* spi = _listener.load())
			spi->onLoginResult(true, "", TimeUtils::getCurDate());
	});

	return 0;
}

int TraderMocker::logout()
{
	return 0;
}

int TraderMocker::orderAction(WTSEntrustAction* action)
{
	if (action == NULL)
		return 0;
	action->retain();
	std::shared_ptr<WTSEntrustAction> actKeep(action, [](WTSEntrustAction* p) { if (p) p->release(); });
	const uint64_t gen = _generation.load(std::memory_order_acquire);

	_io_service.post([this, actKeep, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		WTSEntrustAction* action = actKeep.get();
		StdUniqueLock lck(_mtx_awaits);	//一定要把awaits锁起来,不然可能会导致一边撮合一边撤单
		if (_awaits == NULL)
			return;
		WTSOrderInfo* ordInfo = (WTSOrderInfo*)_awaits->grab(action->getOrderID());

		if(ordInfo == NULL)
		{
			if (ITraderSpi* spi = _listener.load())
				write_log(spi, LL_ERROR, "订单{}不存在或者已完成", action->getOrderID());
			WTSError* err = WTSError::create(WEC_ORDERCANCEL, "订单不存在或者处于不可撤销状态");
			if (ITraderSpi* spi = _listener.load())
				spi->onTraderError(err);
			if (err) err->release();
			return; // actKeep 析构自动 release action (原此早退漏 action->release 每次泄漏 1 引用)
		}

		WTSContractInfo* ct = ordInfo->getContractInfo();
		WTSCommodityInfo* commInfo = ct ? ct->getCommInfo() : NULL;

		bool bPass = false;
		do
		{
			if (ordInfo->getOffsetType() == WOT_OPEN)
			{
				bPass = true;
				break;
			}

			if (commInfo == NULL || commInfo->getCoverMode() == CM_None)
			{
				bPass = true;
				break;
			}

			if (ct != NULL)
			{
				PosItem& pItem = _positions[ct->getFullCode()];
				bool isLong = ordInfo->getDirection() == WDT_LONG;
				if(isLong)
					pItem._long._frozen -= ordInfo->getVolLeft();
				else
					pItem._short._frozen -= ordInfo->getVolLeft();
			}
			bPass = true;

		} while (false);

		ordInfo->setStateMsg("撤单成功");
		ordInfo->setOrderState(WOS_Canceled);

		if (ITraderSpi* spi = _listener.load())
		{
			StdUniqueLock lock(_mutex_api);
			spi->onPushOrder(ordInfo);
		}

		ordInfo->release();

		_awaits->remove(action->getOrderID());

		save_positions();
	});

	return 0;
}

int TraderMocker::queryAccount()
{
	const uint64_t gen = _generation.load(std::memory_order_acquire);
	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		WTSArray* ay = WTSArray::create();
		WTSAccountInfo* accountInfo = WTSAccountInfo::create();
		accountInfo->setCurrency("CNY");
		accountInfo->setBalance(0);
		accountInfo->setPreBalance(0);
		accountInfo->setCloseProfit(0);
		accountInfo->setMargin(0);
		accountInfo->setAvailable(0);
		accountInfo->setCommission(0);
		accountInfo->setFrozenMargin(0);
		accountInfo->setFrozenCommission(0);
		accountInfo->setDeposit(0);
		accountInfo->setDynProfit(0);

		ay->append(accountInfo, false);

		if (ITraderSpi* spi = _listener.load())
		{
			StdUniqueLock lock(_mutex_api);
			spi->onRspAccount(ay);
		}

		ay->release();

	});
	return 0;
}

int TraderMocker::queryPositions()
{
	const uint64_t gen = _generation.load(std::memory_order_acquire);
	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		WTSArray* ayPos = WTSArray::create();

		for(auto& v : _positions)
		{
			const PosItem& pItem = v.second;
			if (_bd_mgr == NULL)
				continue;

			WTSContractInfo* ct = _bd_mgr->getContract(pItem._code, pItem._exchg);
			if(ct == NULL)
				continue;

			WTSCommodityInfo* commInfo = ct->getCommInfo();
			if (commInfo == NULL)
				continue;

			if(pItem._long._volume > 0)
			{
				WTSPositionItem* pInfo = WTSPositionItem::create(pItem._code, commInfo->getCurrency(), pItem._exchg);
				pInfo->setContractInfo(ct);
				pInfo->setDirection(WDT_LONG);
				pInfo->setNewPosition(pItem._long._volume);
				pInfo->setAvailNewPos(pItem._long._volume - pItem._long._frozen);

				ayPos->append(pInfo, false);
			}

			if (pItem._short._volume > 0)
			{
				WTSPositionItem* pInfo = WTSPositionItem::create(pItem._code, commInfo->getCurrency(), pItem._exchg);
				pInfo->setContractInfo(ct);
				pInfo->setDirection(WDT_SHORT);
				pInfo->setNewPosition(pItem._short._volume);
				pInfo->setAvailNewPos(pItem._short._volume - pItem._short._frozen);

				ayPos->append(pInfo, false);
			}
		}

		if (ITraderSpi* spi = _listener.load())
		{
			StdUniqueLock lock(_mutex_api);
			spi->onRspPosition(ayPos);
		}
		ayPos->release();
	});

	return 0;
}

int TraderMocker::queryOrders()
{
	const uint64_t gen = _generation.load(std::memory_order_acquire);
	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		StdUniqueLock lock(_mutex_api);

		if (ITraderSpi* spi = _listener.load())
			spi->onRspOrders(_orders);
	});

	return 0;
}

int TraderMocker::queryTrades()
{
	const uint64_t gen = _generation.load(std::memory_order_acquire);
	_io_service.post([this, gen](){
		if (gen != _generation.load(std::memory_order_acquire) || _terminated.load(std::memory_order_acquire))
			return;
		StdUniqueLock lock(_mutex_api);

		if (ITraderSpi* spi = _listener.load())
			spi->onRspTrades(_trades);
	});

	return 0;
}

void TraderMocker::handle_read(const boost::system::error_code& e, std::size_t bytes_transferred, bool isBroad /* = true */)
{
	if (e)
	{
		if (ITraderSpi* spi = _listener.load())
			write_log(spi, LL_ERROR, "[TraderMocker]UDP行情接收出错:{}({})", e.message().c_str(), e.value());

		if (!_terminated.load(std::memory_order_acquire))
		{
			// 复核修正 (P1-10c): 2s 睡眠拆成 20 次 100ms 且每次检查 _terminated, 睡醒后重连前再次确认未停机,
			// 防「disconnect 已 close socket 后, 旧 handler 睡完 2s 醒来调 reconn_udp delete socket」跨线程 UAF
			for (int i = 0; i < 20 && !_terminated.load(std::memory_order_acquire); ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			if (_terminated.load(std::memory_order_acquire))
				return;
			reconn_udp();
			return;
		}
	}

	if (_terminated.load(std::memory_order_acquire) || bytes_transferred <= 0)
		return;

	extract_buffer(bytes_transferred, isBroad);

	StdUniqueLock slock(_socketMtx);
	if (isBroad && _b_socket && !_terminated.load(std::memory_order_acquire))
	{
		_b_socket->async_receive_from(boost::asio::buffer(_b_buffer), _broad_ep,
			boost::bind(&TraderMocker::handle_read, this,
			boost::asio::placeholders::error,
			boost::asio::placeholders::bytes_transferred, true));
	}
}

#define UDP_MSG_PUSHTICK	0x200
#pragma pack(push,1)

typedef struct UDPPacketHead
{
	uint32_t		_type;
} UDPPacketHead;
//UDP请求包
typedef struct _UDPReqPacket : UDPPacketHead
{
	char			_data[1020];
} UDPReqPacket;

//UDPTick数据包
template <typename T>
struct UDPDataPacket : UDPPacketHead
{
	T			_data;
};
#pragma pack(pop)
typedef UDPDataPacket<WTSTickStruct>	UDPTickPacket;
void TraderMocker::extract_buffer(uint32_t length, bool isBroad /* = true */)
{
	UDPPacketHead* header = (UDPTickPacket*)_b_buffer.data();

	if (header->_type == UDP_MSG_PUSHTICK)
	{
		UDPTickPacket* packet = (UDPTickPacket*)header;
		thread_local static char fullcode[64] = { 0 };
		fmtutil::format_to_n(fullcode, sizeof(fullcode), "{}.{}", packet->_data.exchg, packet->_data.code);
		auto it = _codes.find(fullcode);
		if (it == _codes.end())
			return;

		WTSTickData* curTick = WTSTickData::create(packet->_data);
		
		if (_ticks == NULL)
			_ticks = TickCache::create();

		_ticks->add(fullcode, curTick, false);

		_max_tick_time = max(_max_tick_time, (uint64_t)curTick->actiondate() * 1000000000 + curTick->actiontime());
	}
}