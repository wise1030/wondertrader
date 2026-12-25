#include "TraderEsunny.h"
#include "EsunnyRfqRules.h"

#include "../Includes/WTSError.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/IBaseDataMgr.h"

#include "../Share/decimal.h"
#include "../Share/ModuleHelper.hpp"

#include <boost/filesystem.hpp>

//By Wesley @ 2022.01.05
#include "../Share/fmtlib.h"

#include <chrono>
#include <thread>
#include <charconv>
template<typename... Args>

inline void write_log(ITraderSpi* sink, WTSLogLevel ll, const char* format, const Args&... args)
{
	if (sink == NULL)
		return;

	std::string buffer = fmtutil::format(format, args...);

	sink->handleTraderLog(ll, buffer.c_str());
}

//无异常解析uint64 OrderId: 拒绝空串/'-'/前导空白/尾部杂字符(如"123abc")及溢出, 成功要求整串消费
static bool parseOrderIdStrict(const char* s, uint64_t& out)
{
	if (s == NULL || s[0] == '\0' || s[0] == '-' || s[0] == '+')
		return false;
	const char* end = s + strlen(s);
	uint64_t v = 0;
	auto res = std::from_chars(s, end, v, 10);
	if (res.ec != std::errc() || res.ptr != end)
		return false;
	out = v;
	return true;
}

uint32_t strToTime(const char* strTime)
{
	std::string str;
	const char* pos = strTime;
	while (strlen(pos) > 0)
	{
		if (pos[0] != ':')
		{
			str.append(pos, 1);
		}
		pos++;
	}

	return strtoul(str.c_str(), NULL, 10);
}


uint64_t extractOrdTime(const char* dateTime, uint32_t& curDate)
{
	std::string sDtTm = dateTime;
	if (sDtTm.find('-') == -1)
	{
		const StringVector& ay = StrUtil::split(dateTime, ".");

		std::string sDate = "20";
		sDate += ay[0].substr(0, 6);
		curDate = strtoul(sDate.c_str(), NULL, 10);

		std::string sTime = ay[0].substr(6) + ay[1].substr(0, 3);

		return TimeUtils::makeTime(curDate, strtoul(sTime.c_str(), NULL, 10));
	}
	else
	{
		StringVector ay = StrUtil::split(dateTime, " ");
		StrUtil::replace(ay[0], "-", "");
		curDate = strtoul(ay[0].c_str(), NULL, 10);
		return TimeUtils::makeTime(curDate, strToTime(ay[1].c_str()));
	}
}

extern "C"
{
	EXPORT_FLAG ITraderApi* createTrader()
	{
		TraderEsunny* instance = new TraderEsunny();
		return instance;
	}

	EXPORT_FLAG void deleteTrader(ITraderApi*& trader)
	{
		if (nullptr != trader)
		{
			delete trader;
			trader = nullptr;
		}
	}
}

TraderEsunny::TraderEsunny()
{
	m_bReady = false;
	m_isUdpAuth = false;
	m_bUdpMode = false;
	client_reqid = 0;
	m_orderID = 0;
	m_orderRef = 0;
	client_sequenceid = 0;
	m_mapPosition = NULL;
	m_ayOrders = NULL;
	m_ayTrades = NULL;
	m_ayPositions = NULL;
	m_ayFund = NULL;
	m_ayQryPositions = NULL;

	m_pUserAPI = NULL;
	m_funcCreator = NULL;
	m_funcDestroyer = NULL;
	m_Sink = NULL;
	m_bdMgr = NULL;
	m_wrapperState = WS_NOTLOGIN;
	m_hInstQMX = NULL;

	m_accountIndex = 0;
	m_udpAuthCode = 0;
	m_uDate = 0;
	m_lDate = 0;

	m_contractIndex.clear();
	client_Ptr = std::make_unique<TUdpClient>();

	//m_strFlowDir = "EsunnyTDFlow";
}

TraderEsunny::~TraderEsunny()
{
	//先关收集门并释放成员快照数组, 再销毁m_pUserAPI: WTSPoolObject对象池为创建线程thread_local,
	//须在SDK回调线程退出前把池内对象归还其线程池, 否则SDK线程退出后池析构再release会越界(UAF)。
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		m_collectingInitSnapshot = false;
		if (m_ayPositions) { m_ayPositions->release(); m_ayPositions = NULL; }
		if (m_ayTrades) { m_ayTrades->release(); m_ayTrades = NULL; }
		if (m_ayOrders) { m_ayOrders->release(); m_ayOrders = NULL; }
		if (m_ayFund) { m_ayFund->release(); m_ayFund = NULL; }
	}
	if (m_pUserAPI) {
		if (m_funcDestroyer) m_funcDestroyer(m_pUserAPI);
		m_pUserAPI = nullptr;
	}
	if (m_bUdpMode) client_Ptr->Close();
	if (m_ayQryPositions) { m_ayQryPositions->release(); m_ayQryPositions = NULL; }
}

bool TraderEsunny::init(WTSVariant* params)
{
	m_nPort = params->getInt32("port");
	m_FrontIP = params->getCString("frontip");
	m_FrontPort = params->getInt32("frontport");
	m_strAccountNo = params->getCString("user");
	m_strPassWord = params->getCString("pass");
	m_strAppId = params->getCString("appid");
	m_strLicenseNo = params->getCString("licenseno");
	m_strBroker = params->get("broker")->asCString();
	m_strFlowDir = params->get("flowdir")->asCString();
	m_strLogPath = params->getCString("logpath");
	m_bUdpMode = std::strcmp(params->getCString("orderchannel"), "UDP") == 0;
	// 席位索引(文档: 0=轮询席位, 非0=指定席位)。
	// 2026-12-08 修复: 原实现把 0 强制回退为 1, 挡住了轮询席位配置 —— 仿真环境实测
	// 指定席位 1 报 ErrCode 20033(席位异常) 1164 次; 显式配 0 启用轮询。
	if (params->get("seatindex"))
		m_seatIndex = params->getUInt32("seatindex");

	//可选API线程绑核与运行模式(缺省-1/-1/-1: 不绑核、不开SDK交易数据fwrite日志线程、非满载)
	//先判params->get非空再getInt32, 避免缺键默认返回0误绑CPU0/误开日志线程
	m_cpuId = -1;
	m_logCpuId = -1;
	m_runMode = DSTAR_API_RUN_MODE_TYPE_NON_FULL_LOAD;
	if (params->get("cpuid"))
		m_cpuId = params->getInt32("cpuid");
	if (m_cpuId < -1)
		m_cpuId = -1;
	if (params->get("log_cpuid"))
		m_logCpuId = params->getInt32("log_cpuid");
	if (m_logCpuId < -1)
		m_logCpuId = -1;
	if (params->get("run_mode"))
		m_runMode = params->getInt32("run_mode");
	if (m_runMode != DSTAR_API_RUN_MODE_TYPE_NON_FULL_LOAD && m_runMode != DSTAR_API_RUN_MODE_TYPE_FULL_LOAD)
	{
		write_log(m_Sink, LL_WARN, "[TraderEsunny] Invalid run_mode {}, fallback to non-full-load(-1)", m_runMode);
		m_runMode = DSTAR_API_RUN_MODE_TYPE_NON_FULL_LOAD;
	}

	m_strModule = params->getCString("esunnymodule");

	if (m_strModule.empty())
	{
		/*
#ifdef _WIN32
		m_strModule =  "libdstartradeapi.dll";
#else
		m_strModule = "libdstartradeapi.so";
#endif*/
		m_strModule = "libdstartradeapi";
	}
	m_strModule = getBinDir() + DLLHelper::wrap_module(m_strModule.c_str(), "");
	m_hInstQMX = DLLHelper::load_library(m_strModule.c_str());
	m_funcCreator = (QMXCreator)DLLHelper::get_symbol(m_hInstQMX, "CreateDstarTradeApi");
	m_funcDestroyer = (QMXDestroyer)DLLHelper::get_symbol(m_hInstQMX, "FreeDstarTradeApi");
	m_strFlowDir = StrUtil::standardisePath(m_strFlowDir);
	return true;


}

void TraderEsunny::connect()
{
	if (m_funcCreator == NULL)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Create DstarAPI symbol missing, module not loaded");
		return;
	}
	m_pUserAPI = m_funcCreator();
	if (!m_pUserAPI) {
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Create DstarAPI failed.");
	}
	else {
		write_log(m_Sink, LL_INFO, "[TraderEsunny] Create DstarAPI success,the version:{}", m_pUserAPI->GetApiVersion());
	}
	DoLogin();
}

void TraderEsunny::disconnect()
{
	//与析构同理: 先关收集门并归还残留快照数组到其创建线程池(SDK回调线程仍存活), 再销毁m_pUserAPI。
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		m_collectingInitSnapshot = false;
		if (m_ayFund) { m_ayFund->release(); m_ayFund = NULL; }
		if (m_ayPositions) { m_ayPositions->release(); m_ayPositions = NULL; }
		if (m_ayOrders) { m_ayOrders->release(); m_ayOrders = NULL; }
		if (m_ayTrades) { m_ayTrades->release(); m_ayTrades = NULL; }
	}
	if (m_pUserAPI)
	{
		if (m_funcDestroyer) m_funcDestroyer(m_pUserAPI);
		m_pUserAPI = nullptr;
	}
	if (m_bUdpMode && client_Ptr) client_Ptr->Close();
	m_isUdpAuth = false;
	m_bReady = false;
	m_wrapperState = WS_NOTLOGIN;
	m_initialFundReady = false;
	m_lastQryFundMs = 0;
}

bool TraderEsunny::isConnected()
{
	return m_bReady && (m_wrapperState == WS_ALLREADY);
}

std::string fmtUInt64(uint64_t v)
{
	char buf[64] = { 0 };
#ifdef _WIN32
	int pos = sprintf(buf, "%I64u", v);
#else
	int pos = sprintf(buf, "%llu", (unsigned long long)v);
#endif
	return buf;
}

bool TraderEsunny::makeEntrustID(char* buffer, int length)
{
	if (buffer == NULL || length <= 0)
		return false;

	//有界写, 格式与"{:06d}#{:010d}#{:06d}"一致(uint32最小宽度0填充); 超长截断视为失败并清零
	memset(buffer, 0, static_cast<size_t>(length));
	uint32_t orderref = m_orderRef.fetch_add(1) + 1;
	int n = snprintf(buffer, static_cast<size_t>(length), "%06u#%010u#%06u",
		(unsigned)m_accountIndex, (unsigned)m_udpAuthCode, (unsigned)orderref);
	if (n < 0 || n >= length)
	{
		memset(buffer, 0, static_cast<size_t>(length));
		return false;
	}
	return true;
}


void TraderEsunny::generateEntrustID(char* buffer, uint32_t accountIndex, uint32_t udpAuthCode, uint32_t orderRef)
{
	fmtutil::format_to(buffer, "{:06d}#{:010d}#{:06d}", accountIndex, udpAuthCode, orderRef);
}

//DstarApiExchangeType(单字符) -> CTP风格交易所代码
static const char* mapExchangeId(char ex)
{
	switch (ex)
	{
	case DSTAR_API_EXCHANGE_ZCE:	return "CZCE";
	case DSTAR_API_EXCHANGE_SHFE:	return "SHFE";
	case DSTAR_API_EXCHANGE_INE:	return "INE";
	case DSTAR_API_EXCHANGE_CFFEX:	return "CFFEX";
	case DSTAR_API_EXCHANGE_DCE:	return "DCE";
	case DSTAR_API_EXCHANGE_GFEX:	return "GFEX";
	case DSTAR_API_EXCHANGE_SGE:	return "SGE";
	default:						return "";
	}
}

std::string TraderEsunny::getExchangeOf(const char* contractNo)
{
	auto it = m_mapContractExchg.find(toEsunnyCode(contractNo));	//快照键为全大写
	if (it != m_mapContractExchg.end() && !it->second.empty())
		return it->second;
	// 2026-12-21: 严禁回退"CZCE"——未命中时返回空串, 避免把 INE/SHFE 合约误拼为
	// CZCE 大写代码后在 getContract 处静默丢弃回报。
	return "";
}

std::string TraderEsunny::toEsunnyCode(const char* frameworkCode)
{
	std::string ret = frameworkCode ? frameworkCode : "";
	std::transform(ret.begin(), ret.end(), ret.begin(), ::toupper);
	return ret;
}

std::string TraderEsunny::toFrameworkCode(const char* esunnyCode, const std::string& exchg)
{
	std::string ret = esunnyCode ? esunnyCode : "";
	if (exchg != "CZCE")	//框架惯例: CZCE大写(AP610), 其余小写(ao2701)
		std::transform(ret.begin(), ret.end(), ret.begin(), ::tolower);
	return ret;
}

int TraderEsunny::getContractIdx(std::string contractNo)
{
	auto it = m_contractIndex.find(toEsunnyCode(contractNo.c_str()));	//快照键为全大写
	if (it == m_contractIndex.end())
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] ContractIndex not found for {}, order will NOT be sent", contractNo);
		return -1;
	}
	return it->second;
}

void TraderEsunny::rememberPendingEntrust(const PendingEntrust& info)
{
	if (info.orderRef <= 0)
		return;
	std::lock_guard<std::mutex> lock(m_pendingMtx);
	if (m_pendingByRef.find(info.orderRef) == m_pendingByRef.end())
	{
		if (m_pendingFifo.size() >= EsunnyOrderTracker::CAPACITY)
		{
			int64_t oldest = m_pendingFifo.front();
			m_pendingFifo.pop_front();
			auto it = m_pendingByRef.find(oldest);
			if (it != m_pendingByRef.end())
			{
				if (it->second.orderId > 0)
					m_orderIdToRef.erase(it->second.orderId);
				m_pendingByRef.erase(it);
			}
		}
		m_pendingFifo.push_back(info.orderRef);
	}
	m_pendingByRef[info.orderRef] = info;
	if (info.orderId > 0)
		m_orderIdToRef[info.orderId] = info.orderRef;
}

void TraderEsunny::bindPendingOrderId(int64_t orderId, int64_t orderRef)
{
	if (orderId <= 0 || orderRef <= 0)
		return;
	std::lock_guard<std::mutex> lock(m_pendingMtx);
	auto it = m_pendingByRef.find(orderRef);
	if (it != m_pendingByRef.end())
	{
		it->second.orderId = orderId;
		m_orderIdToRef[orderId] = orderRef;
	}
}

bool TraderEsunny::lookupPendingEntrust(int64_t orderRef, int64_t orderId, PendingEntrust& out)
{
	std::lock_guard<std::mutex> lock(m_pendingMtx);
	auto it = m_pendingByRef.end();
	if (orderId > 0)
	{
		auto oit = m_orderIdToRef.find(orderId);
		if (oit != m_orderIdToRef.end())
			it = m_pendingByRef.find(oit->second);
	}
	if (it == m_pendingByRef.end() && orderRef > 0)
		it = m_pendingByRef.find(orderRef);
	if (it == m_pendingByRef.end())
		return false;
	out = it->second;
	return true;
}

WTSEntrust* TraderEsunny::makeEntrustFromPending(const PendingEntrust& info)
{
	WTSContractInfo* ct = m_bdMgr ? m_bdMgr->getContract(info.code.c_str(), info.exchg.c_str()) : NULL;
	if (ct == NULL)
		return NULL;

	WTSEntrust* pRet = WTSEntrust::create(info.code.c_str(), info.volume, info.price, ct->getExchg());
	pRet->setContractInfo(ct);
	pRet->setDirection(info.direction);
	pRet->setOffsetType(info.offsetType);
	pRet->setPriceType(WPT_LIMITPRICE);
	pRet->setOrderFlag(WOF_NOR);
	wt_strcpy(pRet->getEntrustID(), info.entrustID.c_str());
	if (!info.userTag.empty())
		pRet->setUserTag(info.userTag.c_str());
	return pRet;
}

void TraderEsunny::reportCancelReject(WTSEntrustAction* action, uint32_t errCode, const char* channel, bool isQuoteLeg)
{
	if (action == NULL || m_Sink == NULL)
		return;

	// quote 腿走 EsunnyQuoteState 专用路径, 不进入普通报单撤单被拒契约
	if (isQuoteLeg)
	{
		write_log(m_Sink, LL_DEBUG, "[TraderEsunny] Cancel rejected on quote leg, left to quote path: channel={}, OrderId={}",
			channel, action->getOrderID());
		return;
	}

	const char* usertag = action->getUserTag();
	if (usertag == NULL || strlen(usertag) == 0)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Cancel rejected but usertag unresolved, not reported: channel={}, ErrCode={}, OrderId={}, Reference={}",
			channel, errCode, action->getOrderID(), action->getEntrustID());
		return;
	}

	write_log(m_Sink, LL_ERROR, "[TraderEsunny] Cancel rejected: channel={}, ErrCode={}, OrderId={}, usertag={}",
		channel, errCode, action->getOrderID(), usertag);

	char msg[128];
	snprintf(msg, sizeof(msg), "OrderDelete rejected, ErrCode:%u, OrderId:%s",
		(unsigned)errCode, action->getOrderID());
	WTSError* err = makeErrorInfo(WEC_ORDERCANCEL, msg);
	m_Sink->onTraderError(err, action);
	err->release();
}

WTSEntrust* TraderEsunny::makeEntrust(const DstarApiOrderField* entrustField)
{
	const std::string exchg = getExchangeOf(entrustField->ContractNo1);
	if (exchg.empty())
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] makeEntrust unknown exchange for contract {}, dropped", entrustField->ContractNo1);
		return NULL;
	}
	const std::string fwCode = toFrameworkCode(entrustField->ContractNo1, exchg);
	WTSContractInfo* ct = m_bdMgr->getContract(fwCode.c_str(), exchg.c_str());
	if (ct == NULL)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] makeEntrust unknown contract {}.{}, dropped", exchg, fwCode);
		return NULL;
	}

	WTSEntrust* pRet = WTSEntrust::create(
		fwCode.c_str(),
		entrustField->OrderQty,
		entrustField->OrderPrice,
		ct->getExchg());

	pRet->setContractInfo(ct);

	pRet->setDirection(wrapDirectionType(entrustField->Direct, entrustField->Offset));
	pRet->setPriceType(wrapPriceType(entrustField->OrderType));
	pRet->setOffsetType(wrapOffsetType(entrustField->Offset));
	pRet->setOrderFlag(WOF_NOR);

	generateEntrustID(pRet->getEntrustID(), m_accountIndex, m_udpAuthCode, entrustField->Reference);
	const char* usertag = m_eidCache.get(pRet->getEntrustID());
	if (strlen(usertag) > 0)
		pRet->setUserTag(usertag);


	return pRet;
}

bool TraderEsunny::notifyQuoteLegReject(const esunny_quote::QuotePairSnapshot& snapshot,
	char direct, const char* message)
{
	if (!m_quoteState.consumeInsertReject(snapshot.definition.reference, direct))
		return false;
	if (!m_Sink || !m_bdMgr)
		return true;

	WTSContractInfo* contract = m_bdMgr->getContract(
		snapshot.definition.code.c_str(), snapshot.definition.exchange.c_str());
	if (contract == NULL)
		return true;

	const esunny_quote::QuoteLeg& leg =
		direct == esunny_quote::DIRECT_BUY ? snapshot.definition.buy : snapshot.definition.sell;
	WTSEntrust* entrust = WTSEntrust::create(contract->getCode(), leg.quantity,
		leg.price, contract->getExchg());
	entrust->setContractInfo(contract);
	entrust->setDirection(static_cast<WTSDirectionType>(leg.direction));
	entrust->setOffsetType(static_cast<WTSOffsetType>(leg.offset));
	entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag(WOF_QUOTE);
	entrust->setUserTag(leg.userTag.c_str());
	WTSError* err = makeErrorInfo(WEC_ORDERINSERT, message);
	if (err != NULL && m_Sink != NULL)
		m_Sink->onRspEntrust(entrust, err);
	if (err != NULL)
		err->release();
	entrust->release();
	return true;
}

void TraderEsunny::handleQuoteOffer(const DstarApiOfferField* pOffer, esunny_quote::OfferEventSource source)
{
	if (pOffer == NULL)
		return;

	const int64_t reference = static_cast<int64_t>(pOffer->Reference);
	const uint64_t orderId = static_cast<uint64_t>(pOffer->OrderId);
	esunny_quote::OfferStatus status = esunny_quote::OfferStatus::Live;
	switch (pOffer->OrderState) {
	case DSTAR_API_STATUS_FILL: status = esunny_quote::OfferStatus::Filled; break;
	case DSTAR_API_STATUS_FAIL: status = esunny_quote::OfferStatus::Failed; break;
	case DSTAR_API_STATUS_DELETE:
	case DSTAR_API_STATUS_LEFTDELETE:
	case DSTAR_API_STATUS_SYSDELETE:
		status = esunny_quote::OfferStatus::Canceled; break;
	default: break;
	}

	const auto event = m_quoteState.onOffer(reference, orderId, pOffer->ErrCode,
		status, pOffer->BuyMatchQty, pOffer->SellMatchQty, source);
	if (event.kind == esunny_quote::QuoteEventKind::Unknown)
	{
		write_log(m_Sink, LL_DEBUG, "[TraderEsunny] Offer ignored (unknown quote): ref={} orderId={} state={} err={}",
			pOffer->Reference, pOffer->OrderId, pOffer->OrderState, pOffer->ErrCode);
		return;
	}

	esunny_quote::QuotePairSnapshot snapshot;
	if (!m_quoteState.snapshot(event.reference, snapshot))
		return;

	// P4.1: RFQ 询价号回声核验——柜台回报 EnquiryNo 与发送时不一致则报硬错误并标注，
	// 不伪造终态、保持真实订单跟踪（仅在去重后的真实更新上检查）。
	if (!snapshot.definition.rfqId.empty() && (event.pushUpdate || event.pushTerminal)) {
		const std::string echoNo(pOffer->EnquiryNo, strnlen(pOffer->EnquiryNo, sizeof(pOffer->EnquiryNo)));
		if (!echoNo.empty() && echoNo != snapshot.definition.rfqId) {
			write_log(m_Sink, LL_ERROR,
				"[TraderEsunny] RFQ EnquiryNo echo mismatch: expected={} got={} ref={} code={}",
				snapshot.definition.rfqId, echoNo, pOffer->Reference, pOffer->ContractNo);
		}
	}

	write_log(m_Sink, LL_DEBUG, "[TraderEsunny] Offer ref={} orderId={} state={} err={} buyMatch={} sellMatch={} src={}",
		pOffer->Reference, pOffer->OrderId, pOffer->OrderState, pOffer->ErrCode,
		pOffer->BuyMatchQty, pOffer->SellMatchQty, static_cast<int>(source));
	dispatchQuoteEvent(event, snapshot, pOffer->OrderState, pOffer->ErrCode, pOffer);
}

void TraderEsunny::dispatchQuoteEvent(const esunny_quote::QuoteEvent& event,
	const esunny_quote::QuotePairSnapshot& snapshot, char orderState, uint32_t errCode,
	const DstarApiOfferField* pOffer)
{
	if (event.reportCancelReject)
		reportQuoteCancelReject(snapshot, event.orderId, errCode, "Offer/Order");

	if (event.kind == esunny_quote::QuoteEventKind::InsertRejected)
	{
		const std::string message = fmtutil::format(
			"Esunny quote insert rejected: state={} ErrCode={}", orderState, errCode);
		notifyQuoteLegReject(snapshot, esunny_quote::DIRECT_BUY, message.c_str());
		notifyQuoteLegReject(snapshot, esunny_quote::DIRECT_SELL, message.c_str());
	}

	if (event.pushTerminal || event.pushUpdate)
		pushQuoteLegOrders(event, snapshot, orderState, errCode, pOffer);
}

void TraderEsunny::reportQuoteCancelReject(const esunny_quote::QuotePairSnapshot& snapshot,
	uint64_t orderId, uint32_t errCode, const char* channel)
{
	if (m_Sink == NULL)
		return;

	const esunny_quote::QuotePair& def = snapshot.definition;
	WTSEntrustAction* action = WTSEntrustAction::create(def.code.c_str(), def.exchange.c_str());
	if (action == NULL)
		return;
	if (orderId != 0)
	{
		const std::string oid = fmtUInt64(orderId);
		action->setOrderID(oid.c_str());
	}
	action->setEntrustID(def.entrustId.c_str());
	// Representative leg tag: TraderAdapter resolves the QuotePairRecord from it.
	action->setUserTag(def.buy.userTag.c_str());
	if (m_bdMgr != NULL)
		action->setContractInfo(m_bdMgr->getContract(def.code.c_str(), def.exchange.c_str()));

	write_log(m_Sink, LL_WARN, "[TraderEsunny] Quote cancel rejected: channel={} ref={} orderId={} ErrCode={} alreadyTerminal={} tag={}",
		channel, def.reference, orderId, errCode, snapshot.terminal, def.buy.userTag);
	const std::string msg = fmtutil::format("Quote cancel rejected, ErrCode:{}, OrderId:{}", errCode, orderId);
	WTSError* err = makeErrorInfo(WEC_ORDERCANCEL, msg.c_str());
	m_Sink->onTraderError(err, action);
	if (err != NULL)
		err->release();
	action->release();
}

void TraderEsunny::pushQuoteLegOrders(const esunny_quote::QuoteEvent& event,
	const esunny_quote::QuotePairSnapshot& snapshot, char orderState, uint32_t errCode,
	const DstarApiOfferField* pOffer)
{
	if (m_Sink == NULL || m_bdMgr == NULL)
		return;

	const esunny_quote::QuotePair& def = snapshot.definition;
	WTSContractInfo* contract = m_bdMgr->getContract(def.code.c_str(), def.exchange.c_str());
	if (contract == NULL)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] pushQuoteLegOrders unknown contract {}.{}, dropped",
			def.exchange, def.code);
		return;
	}

	const uint64_t orderId = event.orderId != 0 ? event.orderId : snapshot.orderId;
	const bool sharedQty = (def.exchange == "CZCE" || def.exchange == "SHFE");
	std::string stateMsg(1, orderState != 0 ? orderState : ' ');
	if (errCode != 0)
		stateMsg += fmtutil::format("({})", errCode);

	const esunny_quote::QuoteLeg legs[2] = { def.buy, def.sell };
	for (int i = 0; i < 2; ++i)
	{
		const bool isBuy = (i == 0);
		const esunny_quote::QuoteLeg& leg = legs[i];
		const esunny_quote::OfferStatus legStatus = isBuy ? snapshot.buyStatus : snapshot.sellStatus;
		const bool legTerminal = snapshot.terminal
			|| (isBuy ? snapshot.buyNormalTerminal : snapshot.sellNormalTerminal);
		const double price = (pOffer != NULL && (isBuy ? pOffer->BuyPrice : pOffer->SellPrice) > 0.0)
			? (isBuy ? pOffer->BuyPrice : pOffer->SellPrice) : leg.price;
		const double rawVol = pOffer != NULL
			? (sharedQty ? static_cast<double>(pOffer->OrderQty)
				: static_cast<double>(isBuy ? pOffer->BuyOrderQty : pOffer->SellOrderQty))
			: 0.0;
		const double volume = rawVol > 0.0 ? rawVol : leg.quantity;
		const double volTraded = isBuy ? snapshot.buyMatchQty : snapshot.sellMatchQty;
		const double volLeft = legTerminal ? 0.0 : std::max(0.0, volume - volTraded);

		WTSOrderInfo* orderInfo = WTSOrderInfo::create();
		orderInfo->setContractInfo(contract);
		orderInfo->setCode(contract->getCode());
		orderInfo->setExchange(contract->getExchg());
		orderInfo->setOrderFlag(WOF_QUOTE);
		orderInfo->setUserTag(leg.userTag.c_str());
		orderInfo->setDirection(static_cast<WTSDirectionType>(leg.direction));
		orderInfo->setOffsetType(static_cast<WTSOffsetType>(leg.offset));
		orderInfo->setPriceType(WPT_LIMITPRICE);
		orderInfo->setPrice(price);
		orderInfo->setVolume(volume);
		orderInfo->setVolTraded(volTraded);
		orderInfo->setVolLeft(volLeft);
		orderInfo->setEntrustID(def.entrustId.c_str());
		if (orderId != 0)
		{
			// Unique per-leg OrderID so TraderAdapter::_orderids never treats the
			// sell leg sharing Offer.OrderId as a duplicate of the buy leg.
			const std::string legOid = fmtUInt64(orderId) + (isBuy ? "#B" : "#S");
			orderInfo->setOrderID(legOid.c_str());
		}

		// 逐腿状态必须由该腿自身 legStatus 决定：单腿子单 OnRtnOrder 终态时，
		// 不得把另一仍在场（Live）的兄弟腿误标为 WOS_Canceled。
		WTSOrderState wos = WOS_NotTraded_Queuing;
		if (legStatus == esunny_quote::OfferStatus::Filled)
			wos = WOS_AllTraded;
		else if (legStatus == esunny_quote::OfferStatus::Failed
			|| legStatus == esunny_quote::OfferStatus::Canceled)
			wos = WOS_Canceled;
		else if (volTraded > 0.0)
			wos = WOS_PartTraded_Queuing;
		orderInfo->setOrderState(wos);

		uint32_t curDate = m_uDate != 0 ? m_uDate : m_lDate;
		if (pOffer != NULL && strlen(pOffer->ExchInsertTime) > 0)
			orderInfo->setOrderTime(extractOrdTime(pOffer->ExchInsertTime, curDate));
		orderInfo->setOrderDate(curDate);
		orderInfo->setStateMsg(stateMsg.c_str());
		if (legStatus == esunny_quote::OfferStatus::Failed
			|| (event.abnormalTerminal && legTerminal))
			orderInfo->setError(true);

		m_Sink->onPushOrder(orderInfo);
		orderInfo->release();
	}
}

WTSOrderInfo* TraderEsunny::makeOrderInfo(const DstarApiOrderField* orderField)
{
	const std::string orderExchg = getExchangeOf(orderField->ContractNo1);
	if (orderExchg.empty())
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] makeOrderInfo unknown exchange for contract {}, OrderId={} dropped",
			orderField->ContractNo1, orderField->OrderId);
		return NULL;
	}
	WTSContractInfo* contract = m_bdMgr->getContract(toFrameworkCode(orderField->ContractNo1, orderExchg).c_str(), orderExchg.c_str());
	if (contract == NULL)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] makeOrderInfo unknown contract {}.{}, OrderId={} dropped",
			orderExchg, orderField->ContractNo1, orderField->OrderId);
		return NULL;
	}
	WTSOrderInfo* pRet = WTSOrderInfo::create();
	pRet->setPrice(orderField->OrderPrice);
	pRet->setVolume(orderField->OrderQty);
	pRet->setDirection(wrapDirectionType(orderField->Direct, orderField->Offset));
	pRet->setPriceType(wrapPriceType(orderField->OrderType));
	pRet->setOffsetType(wrapOffsetType(orderField->Offset));
	pRet->setVolTraded(orderField->MatchQty);
	pRet->setVolLeft(orderField->OrderQty - orderField->MatchQty);
	pRet->setCode(contract->getCode());
	pRet->setExchange(contract->getExchg());
	pRet->setOrderFlag(WOF_NOR);

	uint32_t curDate = m_uDate != 0 ? m_uDate : m_lDate;
	if (strlen(orderField->ExchInsertTime))
		pRet->setOrderTime(extractOrdTime(orderField->ExchInsertTime, curDate));
	pRet->setOrderDate(curDate);
	pRet->setOrderState(wrapOrderState(orderField->OrderState));
	//pRet->setEntrustID(StrUtil::printf("%s.Ord.%s", m_strUser.c_str(), orderField->OrderNo).c_str());
	//pRet->setOrderID(orderField->OrderId);

	long long val = orderField->OrderId;
	char strID[64];
	sprintf(strID, "%lld", val);
	pRet->setOrderID(strID);
	// stateMsg 保留状态字符与柜台/交易所 ErrCode(原仅单字符, 无法定位 81004/85002 等拒单原因)
	std::string strStateMsg(1, orderField->OrderState);
	if (orderField->ErrCode != 0)
		strStateMsg += fmtutil::format("({})", orderField->ErrCode);
	pRet->setStateMsg(strStateMsg.c_str());

	//generateEntrustID(pRet->getEntrustID(), atoi(orderField->Reference));
	generateEntrustID(pRet->getEntrustID(), m_accountIndex, m_udpAuthCode, orderField->Reference);

	// Quote children must resolve Direct+OrderId to their own opaque tag. The
	// quote EntrustID cache points only at the bid tag and must not be reused
	// for the sell leg.
	esunny_quote::QuotePair quotePair;
	esunny_quote::QuoteLeg quoteLeg;
	const bool quoteChild = m_quoteState.resolveLeg(
		static_cast<int64_t>(orderField->Reference), orderField->Direct,
		static_cast<uint64_t>(orderField->OrderId), quotePair, quoteLeg);

	const char* usertag = m_eidCache.get(pRet->getEntrustID());
	if (quoteChild)
	{
		usertag = quoteLeg.userTag.c_str();
		pRet->setOrderFlag(WOF_QUOTE);
		if (orderField->OrderId != 0)
		{
			const std::string legOid = fmtUInt64(orderField->OrderId)
				+ (orderField->Direct == DSTAR_API_DIRECT_BUY ? "#B" : "#S");
			pRet->setOrderID(legOid.c_str());
		}
	}
	if (strlen(usertag) == 0)
	{
		pRet->setUserTag(pRet->getEntrustID());
	}
	else
	{
		pRet->setUserTag(usertag);

		if (strlen(pRet->getOrderID()) > 0)
		{
			// 仅在缓存尚未记录该 OrderId 时写入, 避免每次推送重复加锁覆写 mmap
			if (strlen(m_oidCache.get(pRet->getOrderID())) == 0)
			{
				m_oidCache.put(StrUtil::trim(pRet->getOrderID()).c_str(), usertag, 0, [this](const char* message) {
					write_log(m_Sink, LL_ERROR, message);
					});
			}
		}
	}
	return pRet;
}

bool TraderEsunny::isDuplicateTrade(uint32_t tradeDate, const std::string& exchg, uint64_t matchId)
{
	if (matchId == 0)
		return false;	// Cannot dedup without a valid exchange match id.

	const std::string key = std::to_string(tradeDate) + "|" + exchg + "|" + fmtUInt64(matchId);
	std::lock_guard<std::mutex> lock(m_tradeDedupMtx);
	if (m_tradeSeen.find(key) != m_tradeSeen.end())
		return true;
	if (m_tradeFifo.size() >= TRADE_DEDUP_CAPACITY)
	{
		m_tradeSeen.erase(m_tradeFifo.front());
		m_tradeFifo.pop_front();
	}
	m_tradeSeen.insert(key);
	m_tradeFifo.push_back(key);
	return false;
}

WTSTradeInfo* TraderEsunny::makeTradeInfo(const DstarApiMatchField* tradeField)
{
	if (tradeField == NULL)
		return NULL;

	const std::string tradeExchg = getExchangeOf(tradeField->ContractNo);
	const std::string tradeFwCode = toFrameworkCode(tradeField->ContractNo, tradeExchg);
	WTSContractInfo* contract = m_bdMgr->getContract(tradeFwCode.c_str(), tradeExchg.c_str());
	if (contract == NULL)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] makeTradeInfo unknown contract {}.{}, OrderId={} MatchId={} dropped",
			tradeExchg, tradeField->ContractNo, tradeField->OrderId, tradeField->MatchId);
		return NULL;
	}

	WTSTradeInfo* pRet = WTSTradeInfo::create(tradeFwCode.c_str(), contract->getExchg());
	pRet->setVolume(tradeField->MatchQty);
	pRet->setPrice(tradeField->MatchPrice);

	std::string matchIdStr;
	if (tradeField->MatchId != 0)
	{
		matchIdStr = fmtUInt64(tradeField->MatchId);
	}
	else
	{
		// D1-07②: MatchId==0严禁用"0"——下游onPushTrade按(TradingDay,Exchg,TradeID)全天去重,
		// "0"会让当日后续所有MatchId==0成交被当作重复单全部吞掉。
		// 选稳定唯一字段组合保证「同一笔原始成交重推ID不变(幂等)、不同笔成交ID不同」:
		// 优先OrderId+流号SerialId(Esunny流记录唯一序号, 同一记录重推SerialId不变, 同OrderId不同笔部分成交流号不同);
		// 若SerialId==0退化用OrderId+MatchTime+SystemNo+ExchMatchNo+价格数量等不变字段FNV-1a哈希。
		// 前缀'Z'避免与真实数字MatchId字符串冲突; 总长<=43字符远小于m_strTradeID[64](setTradeID内部wt_strcpy无限长检查)。
		if (tradeField->SerialId != 0)
		{
			matchIdStr = "Z" + fmtUInt64(tradeField->OrderId) + "#S" + fmtUInt64(tradeField->SerialId);
		}
		else
		{
			char mtime[sizeof(tradeField->MatchTime) + 1] = { 0 };
			memcpy(mtime, tradeField->MatchTime, sizeof(tradeField->MatchTime));
			char sysno[sizeof(tradeField->SystemNo) + 1] = { 0 };
			memcpy(sysno, tradeField->SystemNo, sizeof(tradeField->SystemNo));
			char exchno[sizeof(tradeField->ExchMatchNo) + 1] = { 0 };
			memcpy(exchno, tradeField->ExchMatchNo, sizeof(tradeField->ExchMatchNo));
			//先拷入对齐局部变量再入模板参数, 避免对packed结构体字段绑定const&触发UBSan alignment告警
			const double mPrice = tradeField->MatchPrice;
			const double mQty = tradeField->MatchQty;
			const int mDir = (int)tradeField->Direct;
			const int mOff = (int)tradeField->Offset;
			const std::string rawKey = fmtUInt64(tradeField->OrderId) + "|"
				+ std::string(mtime, strnlen(mtime, sizeof(tradeField->MatchTime))) + "|"
				+ std::string(sysno, strnlen(sysno, sizeof(tradeField->SystemNo))) + "|"
				+ std::string(exchno, strnlen(exchno, sizeof(tradeField->ExchMatchNo))) + "|"
				+ fmtutil::format("{}|{}|{}|{}", mPrice, mQty, mDir, mOff);
			uint64_t hash = 1469598103934665603ULL;	//FNV-1a 64
			for (unsigned char c : rawKey) { hash ^= c; hash *= 1099511628211ULL; }
			char hbuf[24] = { 0 };
			snprintf(hbuf, sizeof(hbuf), "#%016llx", (unsigned long long)hash);
			matchIdStr = "Z0#" + fmtUInt64(tradeField->OrderId) + hbuf;
		}
	}
	pRet->setTradeID(matchIdStr.c_str());
	pRet->setContractInfo(contract);

	//MatchTime格式: yyyymmddhhmmss(14字符), 显式清零保证终止
	const char* strr = tradeField->MatchTime;
	char buffer[20] = { 0 };
	strncpy(buffer, strr, sizeof(buffer) - 1);
	char* cTime = buffer;

	std::string strTime = (std::string)cTime;
	uint32_t uTime = 0;
	uint32_t uDate = m_uDate != 0 ? m_uDate : m_lDate;
	if (strTime.size() >= 14)
	{
		uTime = strtoul((strTime.substr(8)).c_str(), NULL, 10);
		uDate = strtoul((strTime.substr(0, 8)).c_str(), NULL, 10);
		//如果是夜盘时间，并且成交日期等于交易日，说明成交日期是需要修正
		//因为夜盘是提前的，成交日期必然小于交易日
		//但是这里只能做一个简单修正了
		if (uTime >= 210000 && uDate == m_lDate)
		{
			uDate = TimeUtils::getNextDate(uDate, -1);
		}
	}

	// Dedup repeated realtime matches by (TradingDay, Exchange, MatchId).
	const uint32_t dedupDate = m_uDate != 0 ? m_uDate : (uDate != 0 ? uDate : m_lDate);
	if (isDuplicateTrade(dedupDate, tradeExchg, tradeField->MatchId))
	{
		write_log(m_Sink, LL_WARN, "[TraderEsunny] Duplicate match ignored: date={} exchg={} MatchId={} OrderId={}",
			dedupDate, tradeExchg, matchIdStr, tradeField->OrderId);
		pRet->release();
		return NULL;
	}

	pRet->setTradeDate(uDate);
	pRet->setTradeTime(TimeUtils::makeTime(uDate, uTime * 1000));

	WTSDirectionType dType = wrapDirectionType(tradeField->Direct, tradeField->Offset);

	pRet->setDirection(dType);
	pRet->setOffsetType(wrapOffsetType(tradeField->Offset));

	// Resolve native quote leg FIRST: shared Offer.OrderId may already exist in
	// m_oidCache for the bid leg, which must never misattribute the sell leg's fill.
	esunny_quote::QuotePair quotePair;
	esunny_quote::QuoteLeg quoteLeg;
	const bool isQuoteLeg = m_quoteState.resolveLeg(
		static_cast<int64_t>(tradeField->Reference), tradeField->Direct,
		static_cast<uint64_t>(tradeField->OrderId), quotePair, quoteLeg);
	if (isQuoteLeg && tradeField->OrderId != 0)
	{
		const std::string legOid = fmtUInt64(tradeField->OrderId)
			+ (tradeField->Direct == DSTAR_API_DIRECT_BUY ? "#B" : "#S");
		pRet->setRefOrder(legOid.c_str());
	}
	else
	{
		const std::string oid = fmtUInt64(tradeField->OrderId);
		pRet->setRefOrder(oid.c_str());
	}

	// DstarApiOrderTypeType is an ASCII order-type char ('1'..'8'), NOT a WTSTradeType.
	switch (tradeField->OrderType)
	{
	case DSTAR_API_ORDERTYPE_EXECUTE:
	case DSTAR_API_ORDERTYPE_ABANDON:
		pRet->setTradeType(WTT_OptionExecution);
		break;
	case DSTAR_API_ORDERTYPE_EFP:
		pRet->setTradeType(WTT_EFPDerived);
		break;
	case DSTAR_API_ORDERTYPE_SWAP:
		pRet->setTradeType(WTT_OTC);
		break;
	default:
		pRet->setTradeType(WTT_Common);
		break;
	}
	// Note: WTSTradeInfo (WTSTradeDef.hpp) has no setPremium field; Premium is not stored.

	double amount = contract->getCommInfo()->getVolScale() * tradeField->MatchQty * pRet->getPrice();
	pRet->setAmount(amount);

	const char* usertag = isQuoteLeg
		? quoteLeg.userTag.c_str()
		: m_oidCache.get(StrUtil::trim(pRet->getRefOrder()).c_str());
	if (usertag != NULL && strlen(usertag) > 0)
		pRet->setUserTag(usertag);

	return pRet;
}

WTSPositionItem* TraderEsunny::makePositionItem(const DstarApiPositionField* position_info, WTSDirectionType dType)
{
	std::string exchg = getExchangeOf(position_info->ContractNo);
	std::string code = toFrameworkCode(position_info->ContractNo, exchg);
	WTSContractInfo* contract = m_bdMgr->getContract(code.c_str(), exchg.c_str());
	if (contract && dType == WDT_LONG)
	{
		WTSCommodityInfo* commInfo = contract->getCommInfo();
		std::string key = code;
		WTSPositionItem* pos = WTSPositionItem::create(code.c_str(), commInfo->getCurrency(), commInfo->getExchg());
		pos->setContractInfo(contract);
		pos->setDirection(dType);

		const double volScale = commInfo->getVolScale();
		pos->setNewPosition((double)position_info->TodayBuyQty);
		pos->setPrePosition((double)position_info->PreBuyQty);
		//持仓成本/保证金口径对齐CTP(PositionCost含乘数): 均价×数量×合约乘数
		pos->setMargin((double)(position_info->BuyAvgPrice * position_info->TodayBuyQty * volScale));
		pos->setDynProfit(0);
		pos->setPositionCost((double)(position_info->BuyAvgPrice * (position_info->TodayBuyQty + position_info->PreBuyQty) * volScale));
		pos->setAvgPrice(position_info->BuyAvgPrice);
		//可用=总买持仓(Esunny持仓为成交后净值,无平仓冻结数据,不再错误扣减TodaySellQty)
		pos->setAvailNewPos((double)position_info->TodayBuyQty);
		pos->setAvailPrePos((double)position_info->PreBuyQty);
		return pos;
	}
	else if (contract && dType == WDT_SHORT)
	{
		WTSCommodityInfo* commInfo = contract->getCommInfo();
		std::string key = code;
		WTSPositionItem* pos = WTSPositionItem::create(code.c_str(), commInfo->getCurrency(), commInfo->getExchg());
		pos->setContractInfo(contract);
		pos->setDirection(dType);

		const double volScale = commInfo->getVolScale();
		pos->setNewPosition((double)position_info->TodaySellQty);
		pos->setPrePosition((double)position_info->PreSellQty);
		pos->setMargin((double)(position_info->SellAvgPrice * position_info->TodaySellQty * volScale));
		pos->setDynProfit(0);
		pos->setPositionCost((double)(position_info->SellAvgPrice * (position_info->TodaySellQty + position_info->PreSellQty) * volScale));
		pos->setAvgPrice(position_info->SellAvgPrice);
		//可用=总卖持仓(Esunny持仓为成交后净值,无平仓冻结数据)
		pos->setAvailNewPos((double)position_info->TodaySellQty);
		pos->setAvailPrePos((double)position_info->PreSellQty);
		return pos;
	}
	return nullptr;
}

WTSError* TraderEsunny::makeError(const DstarApiOrderField* rspInfo, WTSErroCode ec /* = WEC_NONE */)
{
	WTSError* pRet = WTSError::create(ec, fmtutil::format("{}({})", "", rspInfo->ErrCode).c_str());
	return pRet;
}

WTSError* TraderEsunny::makeErrorInfo(WTSErroCode errCode, const char* msg)
{
	WTSError* pRet = WTSError::create(errCode, msg);
	return pRet;
}

void TraderEsunny::release()
{
	if (m_pUserAPI)
	{
		m_funcDestroyer(m_pUserAPI);
		m_pUserAPI = nullptr;
	}
	if (m_bUdpMode && client_Ptr) client_Ptr->Close();
}


//文档§10: UDP协议头+主体为1字节对齐; DstarApiHead={u16 ProtocolCode, u16 DataLen}=4字节恰好无填充, 静态断言锁定
static_assert(sizeof(DstarApiHead) == 4, "DstarApiHead must be 4 bytes (1-byte aligned, no padding)");

inline void FillHead(DstarApiHead* head, DstarApiProtocolCodeType protocol, int nLen)
{
	head->ProtocolCode = protocol;
	head->DataLen = nLen;
}

int TraderEsunny::SubmitSystemInfo()
{
	char systeminfo[1024] = { 0 };
	int nLen = 1024;
	unsigned int nVersion = 0;
	int ret = m_pUserAPI->GetSystemInfo(systeminfo, &nLen, &nVersion);
	if (ret != 0)
	{
		return ret;
	}

	DstarApiSubmitInfoField pSubmitInfo = { 0 };
	strncpy(pSubmitInfo.AccountNo, m_LoginReq.AccountNo, sizeof(DstarApiAccountNoType) - 1);
	pSubmitInfo.AuthType = DSTAR_API_AUTHTYPE_DIRECT;
	pSubmitInfo.AuthKeyVersion = nVersion;
	memcpy(pSubmitInfo.SystemInfo, systeminfo, nLen);
	strncpy(pSubmitInfo.LicenseNo, m_LoginReq.LicenseNo, sizeof(DstarApiLicenseNoType) - 1);
	strncpy(pSubmitInfo.ClientAppId, m_LoginReq.AppId, sizeof(DstarApiAppIdType) - 1);

	m_pUserAPI->SetSubmitInfo(&pSubmitInfo);

	return ret;
}

void TraderEsunny::UdpAuth()
{
	char sendbuf[1024] = { 0 };
	DstarApiHead* head = (DstarApiHead*)sendbuf;
	DstarApiReqUdpAuthField* req = (DstarApiReqUdpAuthField*)&sendbuf[sizeof(DstarApiHead)];
	FillHead(head, CMD_API_Req_UdpAuth, sizeof(DstarApiReqUdpAuthField));
	req->AccountIndex = GetAccountIndex();
	req->UdpAuthCode = GetUdpAuthCode();
	req->ReqIdMode = DSTAR_API_REQIDMODE_NOCHECK;
	int bRet = client_Ptr->Send(sendbuf, sizeof(DstarApiReqUdpAuthField) + sizeof(DstarApiHead));
	if (bRet != 0)
	{
		write_log(m_Sink, LL_INFO, "[TraderEsunny] Udp auth error,errcode:{}", bRet);
	}
	else
	{
		write_log(m_Sink, LL_INFO, "[TraderEsunny] Udp auth success,errcode:{}", bRet);
	}
}

void TraderEsunny::registerSpi(ITraderSpi* listener)
{
	m_Sink = listener;
	if (m_Sink)
	{
		m_bdMgr = listener->getBaseDataMgr();
	}
}



int TraderEsunny::wrapDirectionType(WTSDirectionType dirType, WTSOffsetType offsetType)
{
	if (WDT_LONG == dirType)
		if (offsetType == WOT_OPEN)
			return DSTAR_API_DIRECT_BUY;
		else
			return DSTAR_API_DIRECT_SELL;
	else
		if (offsetType == WOT_OPEN)
			return DSTAR_API_DIRECT_SELL;
		else
			return DSTAR_API_DIRECT_BUY;
}

WTSDirectionType TraderEsunny::wrapDirectionType(DstarApiDirectType dirType, DstarApiOffsetType offType)
{
	if (DSTAR_API_DIRECT_BUY == dirType)
		if (offType == DSTAR_API_OFFSET_OPEN)
			return WDT_LONG;
		else
			return WDT_SHORT;
	else
		if (offType == DSTAR_API_OFFSET_OPEN)
			return WDT_SHORT;
		else
			return WDT_LONG;
}


bool TraderEsunny::extractEntrustID(const char* entrustid, uint32_t& accountIndex, uint32_t& udpAuthCode, uint32_t& orderRef)
{
	thread_local static char buffer[64];
	wt_strcpy(buffer, entrustid);
	char* s = buffer;
	auto idx = StrUtil::findFirst(s, '#');
	if (idx == std::string::npos)
		return false;
	s[idx] = '\0';
	accountIndex = strtoul(s, NULL, 10);
	s += idx + 1;

	idx = StrUtil::findFirst(s, '#');
	if (idx == std::string::npos)
		return false;
	s[idx] = '\0';
	udpAuthCode = strtoul(s, NULL, 10);
	s += idx + 1;

	orderRef = strtoul(s, NULL, 10);

	return true;
}

int TraderEsunny::wrapPriceType(WTSPriceType priceType)
{
	if (WPT_ANYPRICE == priceType)
		return DSTAR_API_ORDERTYPE_MARKET;
	else if (WPT_LIMITPRICE == priceType)
		return DSTAR_API_ORDERTYPE_LIMIT;

	return DSTAR_API_ORDERTYPE_NONE;
}

WTSPriceType TraderEsunny::wrapPriceType(DstarApiOrderTypeType priceType)
{
	if (DSTAR_API_ORDERTYPE_MARKET == priceType)
		return WPT_ANYPRICE;
	else if (DSTAR_API_ORDERTYPE_LIMIT == priceType)
		return WPT_LIMITPRICE;
	else
		return WPT_ANYPRICE;
}

int TraderEsunny::wrapOffsetType(WTSOffsetType offType)
{
	if (WOT_OPEN == offType)
		return DSTAR_API_OFFSET_OPEN;
	else if (WOT_CLOSE == offType)
		return DSTAR_API_OFFSET_CLOSE;
	else if (WOT_CLOSETODAY == offType)
		return DSTAR_API_OFFSET_CLOSETODAY;
	return -1;
}

WTSOffsetType TraderEsunny::wrapOffsetType(DstarApiOffsetType offType)
{
	if (DSTAR_API_OFFSET_OPEN == offType)
		return WOT_OPEN;
	else if (DSTAR_API_OFFSET_CLOSE == offType)
		return WOT_CLOSE;
	else if (DSTAR_API_OFFSET_CLOSETODAY == offType)
		return WOT_CLOSETODAY;
	else
		return WOT_FORCECLOSE;
}

WTSOrderState TraderEsunny::wrapOrderState(DstarApiOrderStateType orderState)
{
	switch (orderState)
	{
	case DSTAR_API_STATUS_ACCEPT:
		return WOS_NotTraded_NotQueuing;
	case DSTAR_API_STATUS_QUEUE:
		return WOS_NotTraded_Queuing;
	case DSTAR_API_STATUS_PARTFILL:
		return WOS_PartTraded_Queuing;
	case DSTAR_API_STATUS_FILL:
		return WOS_AllTraded;
	case DSTAR_API_STATUS_FAIL:
	case DSTAR_API_STATUS_DELETE:
	case DSTAR_API_STATUS_LEFTDELETE:
	case DSTAR_API_STATUS_SYSDELETE:
		return WOS_Canceled;
	//注: APPLY(行权)/SUSPENDED(挂起)/TRIGGERED(触发)等未覆盖状态落入default=提交中;
	//期货普通委托不触及, 行权/策略单场景需补充映射
	default:
		return WOS_Submitting;
	}
}

void TraderEsunny::DoLogin()
{
	if (m_pUserAPI == nullptr) return;

	//新一轮登录/重连: 重置首轮资金同步标志(防上一轮true或5s节流戳卡住ready链),
	//开启本轮Init快照收集门并清空上一轮残留快照数组。
	m_initialFundReady = false;
	m_lastQryFundMs = 0;
	m_wrapperState = WS_LOGINING;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_ayFund) { m_ayFund->release(); m_ayFund = NULL; }
		if (m_ayPositions) { m_ayPositions->release(); m_ayPositions = NULL; }
		if (m_ayOrders) { m_ayOrders->release(); m_ayOrders = NULL; }
		if (m_ayTrades) { m_ayTrades->release(); m_ayTrades = NULL; }
		m_collectingInitSnapshot = true;
	}

	/*
#if defined WIN32 || defined _WIN32
	char log_path[] = "C:/EsunnyLogPath/";
#else
	char log_path[] = "/home/esunny/logpath/";
#endif
*/

	if (m_strLogPath.empty())
	{
#if defined WIN32 || defined _WIN32
		m_strLogPath = "C://EsunnyLogPath//";
#else
		m_strLogPath = "/home/esunny/logpath/";
#endif
	}
	strncpy(m_LoginReq.AccountNo, m_strAccountNo.c_str(), sizeof(DstarApiAccountNoType) - 1);
	strncpy(m_LoginReq.Password, m_strPassWord.c_str(), sizeof(DstarApiPasswdType) - 1);
	strncpy(m_LoginReq.AppId, m_strAppId.c_str(), sizeof(DstarApiAppIdType) - 1);
	strncpy(m_LoginReq.LicenseNo, m_strLicenseNo.c_str(), sizeof(DstarApiLicenseNoType) - 1);

	m_pUserAPI->RegisterSpi(this);
	m_pUserAPI->RegisterFrontAddress((char*)m_FrontIP.c_str(), m_FrontPort);
	//m_pUserAPI->SetApiLogPath(log_path);
	m_pUserAPI->SetApiLogPath((char*)m_strLogPath.c_str());
	m_pUserAPI->SetLoginInfo(&m_LoginReq);   //设置用户信息
	//线程核绑定: -1不绑核; log_cpuid=-1不记录SDK交易数据fwrite日志也不开启日志线程
	m_pUserAPI->SetCpuId(m_cpuId, m_logCpuId);
	//运行模式(必须在Init之前设置): -1非满载(select超时10ms有数据立即唤醒, 消除空转CPU), 0满载
	m_pUserAPI->SetRunMode(m_runMode);
	write_log(m_Sink, LL_INFO, "[TraderEsunny] API thread config: cpuid={}, log_cpuid={}, run_mode={} (-1=non-full-load)", m_cpuId, m_logCpuId, m_runMode);
	m_pUserAPI->SetSubscribeStartId(-1);

	if (m_bUdpMode)  write_log(m_Sink, LL_INFO, "[TraderEsunny] Select UDP Mode,FrontIP:{},Port:{}", m_FrontIP, m_nPort);
	else {
		write_log(m_Sink, LL_INFO, "[TraderEsunny] Select TCP Mode,FrontIP:{},Port:{}", m_FrontIP, m_FrontPort);
	}

	int ret = SubmitSystemInfo();
	if (ret != 0)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Submit SystemInfo Failed:{}", ret);
	}

	if (m_bUdpMode) {
		int bRet = client_Ptr->Init(m_FrontIP.c_str(), m_nPort);
		if (bRet != 0)
		{
			write_log(m_Sink, LL_ERROR, "[TraderEsunny] UDP Initialization failed:{}", ret);
		}
		else {
			write_log(m_Sink, LL_INFO, "[TraderEsunny] UDP Initialization success:{}", ret);
		}
	}

	ret = m_pUserAPI->Init();
	if (ret != 0)
	{
		// 2026-12-09: Init 失败重试 —— 20:40 夜盘开盘前窗口实测仿真前置瞬态拒绝(-5),
		// 原实现单次失败即整个交易时段无交易通道(且无重试无告警)。同步重试阻塞
		// trader init 线程, MD 解析器独立加载不受影响; 12次×15s=3分钟覆盖开盘前窗。
		constexpr int MAX_INIT_RETRIES = 12;
		for (int i = 1; i <= MAX_INIT_RETRIES && ret != 0; i++)
		{
			write_log(m_Sink, LL_ERROR, "[TraderEsunny] Login initialization failed:{} (retry {}/{})",
			          ret, i, MAX_INIT_RETRIES);
			std::this_thread::sleep_for(std::chrono::seconds(15));
			ret = m_pUserAPI->Init();
		}
		if (ret != 0)
			write_log(m_Sink, LL_ERROR,
			          "[TraderEsunny] Login initialization FAILED_FINAL:{} after {} retries — trading channel dead until next restart",
			          ret, MAX_INIT_RETRIES);
		else
			write_log(m_Sink, LL_INFO, "[TraderEsunny] Login initialization recovered on retry");
	}
}


int TraderEsunny::login(const char* user, const char* pass, const char* productInfo)
{
	return 0;
}

int TraderEsunny::logout()
{
	return 0;
}

/*
DstarApiAuthCodeType TraderEsunny::GetUdpAuthCode()
{
	return m_LoginInfo.UdpAuthCode;
}
*/

void TraderEsunny::OnApiReady(const DstarApiSerialIdType nSerialId)
{
	write_log(m_Sink, LL_INFO, "[TraderEsunny] API Is Ready,SerialID:{}", nSerialId);
	m_bReady = true;
	m_wrapperState = WS_ALLREADY;
	if (m_bUdpMode) UdpAuth();
	if (!m_pUserAPI) return;

	//Esunny快照模型(文档§5.3): Init自动推送的OnRspFund/OnRspPosition/OnRspOrder/OnRspMatch
	//已累积于m_ayXxx, OnApiReady标志快照就绪——在此统一投递(恰为框架channel-ready同步时点)。
	//锁内关闭收集门并把成员指针detach到局部变量(成员置NULL), 锁外投递局部数组再release():
	//1) 回调期间m_Sink重入或SDK其他线程回调不会与成员指针/vector并发(UAF)也不会污染下一轮快照;
	//2) 局部数组refcount=1, release()内部clear释放全部元素一次并delete数组本体, 无泄漏无double-release。
	WTSArray* ayFund = NULL;
	WTSArray* ayPositions = NULL;
	WTSArray* ayOrders = NULL;
	WTSArray* ayTrades = NULL;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		m_collectingInitSnapshot = false;
		ayFund = m_ayFund ? m_ayFund : WTSArray::create();
		ayPositions = m_ayPositions ? m_ayPositions : WTSArray::create();
		ayOrders = m_ayOrders ? m_ayOrders : WTSArray::create();
		ayTrades = m_ayTrades ? m_ayTrades : WTSArray::create();
		m_ayFund = NULL;
		m_ayPositions = NULL;
		m_ayOrders = NULL;
		m_ayTrades = NULL;
	}

	write_log(m_Sink, LL_INFO, "[TraderEsunny] Snapshot ready, deliver: fund:{}, positions:{}, orders:{}, trades:{}",
		ayFund->size(), ayPositions->size(), ayOrders->size(), ayTrades->size());
	if (m_Sink)
	{
		m_Sink->onRspAccount(ayFund);
		m_Sink->onRspPosition(ayPositions);
		m_Sink->onRspOrders(ayOrders);
		//确保ready链末次onRspTrades内部调queryAccount时处于「首轮未就绪+节流戳清零」状态:
		//即便WS_ALLREADY置位后~onRspTrades前有并发queryAccount/提前资金应答, 此处也会强制真正发出ReqQryFund。
		m_initialFundReady = false;
		m_lastQryFundMs = 0;
		m_Sink->onRspTrades(ayTrades);
	}
	ayFund->release();
	ayPositions->release();
	ayOrders->release();
	ayTrades->release();
}


bool TraderEsunny::IsErrorRspInfo(const DstarApiRspLoginField* pRspInfo)
{
	if (pRspInfo && pRspInfo->ErrorCode != 0)
		return true;

	return false;
}

void TraderEsunny::OnRspUserLogin(const DstarApiRspLoginField* pRspUserLogin)
{
	m_LoginInfo = *pRspUserLogin;
	write_log(m_Sink, LL_INFO, "[TraderEsunny] Login Response,AccountIndex:{},AccountNo:{},UdpAuthCode:{},ErrCode:{}", pRspUserLogin->AccountIndex, pRspUserLogin->AccountNo, pRspUserLogin->UdpAuthCode, pRspUserLogin->ErrorCode);

	if (!IsErrorRspInfo(pRspUserLogin))
	{
		m_wrapperState = WS_LOGINED;
		m_accountIndex = pRspUserLogin->AccountIndex;
		m_udpAuthCode = pRspUserLogin->UdpAuthCode;

		// 新会话/新交易日重置订单通知去重与委托摘要缓存
		m_orderTracker.clear();
		{
			std::lock_guard<std::mutex> lock(m_tradeDedupMtx);
			m_tradeSeen.clear();
			m_tradeFifo.clear();
		}
		{
			std::lock_guard<std::mutex> lock(m_pendingMtx);
			m_pendingByRef.clear();
			m_orderIdToRef.clear();
			m_pendingFifo.clear();
		}

		m_lDate = std::atoi(pRspUserLogin->TradeDate);
		write_log(m_Sink, LL_INFO, "[TraderEsunny][{}] Login succeed...,TradeDate:{},AccountIndex:{},UdpAuthCode:{}", pRspUserLogin->AccountNo,m_lDate, m_accountIndex,m_udpAuthCode);
		

		{
			//初始化委托单缓存器
			std::stringstream ss;
			ss << m_strFlowDir << "local/" << m_strBroker << "/";
			std::string path = StrUtil::standardisePath(ss.str());
			if (!StdFile::exists(path.c_str()))
				boost::filesystem::create_directories(path.c_str());
			ss << m_strAccountNo << "_eid.sc";
			m_eidCache.init(ss.str().c_str(), m_lDate, [this](const char* message) {
				write_log(m_Sink, LL_WARN, message);
				});
		}

		{
			//初始化订单标记缓存器
			std::stringstream ss;
			ss << m_strFlowDir << "local/" << m_strBroker << "/";
			std::string path = StrUtil::standardisePath(ss.str());
			if (!StdFile::exists(path.c_str()))
				boost::filesystem::create_directories(path.c_str());
			ss << m_strAccountNo << "_oid.sc";
			m_oidCache.init(ss.str().c_str(), m_lDate, [this](const char* message) {
				write_log(m_Sink, LL_WARN, message);
				});
		}


		if (m_Sink) {
			m_Sink->onLoginResult(true, "login success.", std::atoi(pRspUserLogin->TradeDate));
			write_log(m_Sink, LL_INFO, "[TraderEsunny][{}] Send Login Info Success.", pRspUserLogin->AccountNo);
		}
	}
	else
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny][{}] Login failed: {}", pRspUserLogin->AccountNo, pRspUserLogin->ErrorCode);
		m_wrapperState = WS_LOGINFAILED;

		std::string errMsg = "errCode:" + std::to_string(pRspUserLogin->ErrorCode);
		if (m_Sink) {
			//	m_Sink->onLoginResult(false, fmt::format("{}", pRspUserLogin->ErrorCode).c_str(), std::atoi(pRspUserLogin->TradeDate));
			std::string errMsg = "errCode:" + std::to_string(pRspUserLogin->ErrorCode);
			m_Sink->onLoginResult(false, errMsg.c_str(), std::atoi(pRspUserLogin->TradeDate));
		}
	}
}

void TraderEsunny::OnRspUdpAuth(const DstarApiRspUdpAuthField* pRspUdpAuth)
{
	if (pRspUdpAuth->ErrorCode == 0)
	{
		m_isUdpAuth = true;
		write_log(m_Sink, LL_INFO, "[TraderEsunny] UdpAuth Success,AccountIndex:{} UdpAuthCode:{} ErrorCode:{}", pRspUdpAuth->AccountIndex, pRspUdpAuth->UdpAuthCode, pRspUdpAuth->ErrorCode);
	}
	else {
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] UdpAuth Failed,AccountIndex:{} UdpAuthCode:{} ErrorCode:{}", pRspUdpAuth->AccountIndex, pRspUdpAuth->UdpAuthCode, pRspUdpAuth->ErrorCode);
	}
}

int TraderEsunny::orderInsert(WTSEntrust* entrust)
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Trading channels have not been ready");
		return -1;
	}

	if (m_bUdpMode && !m_isUdpAuth) return -1;

	//合约索引前置校验(未命中=-1, 不下单)
	const int contractIdx = getContractIdx(entrust->getCode());
	if (contractIdx < 0) return -1;

	int iResult = 0;
	if (m_bUdpMode)  //UDP下单
	{
		std::string strCode = entrust->getCode();
		char sendbuf[1024] = { 0 };
		DstarApiHead* head = (DstarApiHead*)sendbuf;
		DstarApiReqOrderInsertField* req = (DstarApiReqOrderInsertField*)&sendbuf[sizeof(DstarApiHead)];
		FillHead(head, CMD_API_Req_OrderInsert, sizeof(DstarApiReqOrderInsertField));
		req->Direct = wrapDirectionType(entrust->getDirection(), entrust->getOffsetType());
		req->Offset = wrapOffsetType(entrust->getOffsetType());
		req->Hedge = DSTAR_API_HEDGE_SPECULATE;	//futu全投机; 通用化时需从entrust接线套保标志
		req->OrderType = wrapPriceType(entrust->getPriceType());
		//WOF_FAK->IOC(即时部分,对齐CTP: IOC+VC_AV); WOF_FOK->FOK(即时全部)
		req->ValidType = (entrust->getOrderFlag() == WOF_FAK) ? DSTAR_API_VALID_IOC
			: (entrust->getOrderFlag() == WOF_FOK) ? DSTAR_API_VALID_FOK : DSTAR_API_VALID_GFD;
		//报单引用统一从entrustID提取(框架下单前已makeEntrustID), 失败则自增取新
		{
			uint32_t accountIdx = 0, authCode = 0, orderref = 0;
			if (extractEntrustID(entrust->getEntrustID(), accountIdx, authCode, orderref))
				req->Reference = orderref;
			else
				req->Reference = m_orderRef.fetch_add(1) + 1;
		}
		req->SeatIndex = m_seatIndex;
		req->AccountIndex = GetAccountIndex();;
		req->UdpAuthCode = GetUdpAuthCode();
		req->ClientReqId = client_reqid++;
		req->ContractIndex = contractIdx;
		strncpy(req->ContractNo, toEsunnyCode(entrust->getCode()).c_str(), sizeof(DstarApiContractNoType) - 1);	//易盛合约号全大写
		req->OrderQty = entrust->getVolume();
		req->OrderPrice = entrust->getPrice();
		req->MinQty = 0;
		iResult = client_Ptr->Send(sendbuf, sizeof(DstarApiReqOrderInsertField) + sizeof(DstarApiHead));
	}
	else
	{
		std::string strContractCode = entrust->getCode();
		DstarApiReqOrderInsertField reqOrder;
		memset(&reqOrder, 0, sizeof(reqOrder));

		if (strlen(entrust->getUserTag()) > 0)
		{
			m_eidCache.put(entrust->getEntrustID(), entrust->getUserTag(), 0, [this](const char* message) {
				write_log(m_Sink, LL_WARN, message);
				});
		}

		//买卖方向
		reqOrder.Direct = wrapDirectionType(entrust->getDirection(), entrust->getOffsetType());
		//开平标志
		reqOrder.Offset = wrapOffsetType(entrust->getOffsetType());
		//投机套保(futu全投机; 通用化时需从entrust接线)
		reqOrder.Hedge = DSTAR_API_HEDGE_SPECULATE;
		// 委托类型
		reqOrder.OrderType = wrapPriceType(entrust->getPriceType());
		// 有效类型: WOF_FAK->IOC(即时部分,对齐CTP), WOF_FOK->FOK(即时全部)
		reqOrder.ValidType = (entrust->getOrderFlag() == WOF_FAK) ? DSTAR_API_VALID_IOC
			: (entrust->getOrderFlag() == WOF_FOK) ? DSTAR_API_VALID_FOK : DSTAR_API_VALID_GFD;

		// 席位索引,0轮询席位,非0指定席位
		reqOrder.SeatIndex = m_seatIndex;
		// 客户索引
		reqOrder.AccountIndex = m_LoginInfo.AccountIndex;
		// 合约索引
		reqOrder.ContractIndex = contractIdx;
		// 合约编号
		strncpy(reqOrder.ContractNo, toEsunnyCode(strContractCode.c_str()).c_str(), sizeof(DstarApiContractNoType) - 1);	//易盛合约号全大写
		// 委托数量
		reqOrder.OrderQty = entrust->getVolume();
		// 最小成交量
		reqOrder.MinQty = 0;
		// 委托价格
		reqOrder.OrderPrice = entrust->getPrice();
		// 客户请求号
		reqOrder.ClientReqId = client_reqid++;
		// 报单引用统一从entrustID提取(框架下单前已makeEntrustID), 失败则自增取新
		{
			uint32_t accountIdx = 0, authCode = 0, orderref = 0;
			if (extractEntrustID(entrust->getEntrustID(), accountIdx, authCode, orderref))
				reqOrder.Reference = orderref;
			else
				reqOrder.Reference = m_orderRef.fetch_add(1) + 1;
		}

		write_log(m_Sink, LL_DEBUG, "[TraderEsunny] Order inserting,EntrustID:{},UserTag:{},OrderRef:{}", entrust->getEntrustID(), entrust->getUserTag(), reqOrder.Reference);
		// udp认证码
		reqOrder.UdpAuthCode = m_LoginInfo.UdpAuthCode;
		iResult = m_pUserAPI->ReqOrderInsert(&reqOrder);
		if (iResult == 0)
		{
			PendingEntrust pe;
			pe.code = entrust->getCode();
			pe.exchg = entrust->getExchg();
			if (pe.exchg.empty() && m_bdMgr)
			{
				WTSContractInfo* ct = m_bdMgr->getContract(entrust->getCode(), entrust->getExchg());
				if (ct) pe.exchg = ct->getExchg();
			}
			if (pe.exchg.empty())
				pe.exchg = getExchangeOf(entrust->getCode());
			pe.userTag = entrust->getUserTag();
			pe.entrustID = entrust->getEntrustID();
			pe.direction = entrust->getDirection();
			pe.offsetType = entrust->getOffsetType();
			pe.volume = entrust->getVolume();
			pe.price = entrust->getPrice();
			pe.orderRef = reqOrder.Reference;
			rememberPendingEntrust(pe);
		}
	}

	if (iResult != 0)
	{
		// 2026-12-21: SDK 同步拒发必须返回 <0, 否则适配器误判已发出并空等回报
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Order inserting failed: {}, EntrustID:{}", iResult, entrust->getEntrustID());
		return -1;
	}
	return 0;
}


int TraderEsunny::orderAction(WTSEntrustAction* action)
{
	if (m_wrapperState != WS_ALLREADY || m_pUserAPI == nullptr || !m_bReady)
		return -1;
	if (action == NULL) return -1;
	if (m_bUdpMode && !m_isUdpAuth) return -1;

	//OrderId为uint64: from_chars无异常解析; 原stoull会把"123abc"截断成123误撤别的单、且接受前导空白/'-'
	uint64_t orderId = 0;
	if (!parseOrderIdStrict(action->getOrderID(), orderId)) {
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] cancel order failed, invalid OrderID:{}", action->getOrderID());
		return -1;
	}

	int iRet = 0;
	if (m_bUdpMode)
	{
		uint32_t accountIdx, authCode, orderref;
		if (!extractEntrustID(action->getEntrustID(), accountIdx, authCode, orderref))
		{
			write_log(m_Sink, LL_ERROR, "[TraderEsunny] cancel order by UDP error,orderref is not exists.");
			return -1;
		}

		//UDP撤单
		char sendbuf[256] = { 0 };
		DstarApiHead* head = (DstarApiHead*)sendbuf;
		head->ProtocolCode = CMD_API_Req_OrderDelete;
		head->DataLen = sizeof(DstarApiReqOrderDeleteField);
		DstarApiReqOrderDeleteField* req = (DstarApiReqOrderDeleteField*)&sendbuf[sizeof(DstarApiHead)];
		req->AccountIndex = GetAccountIndex();
		req->ClientReqId = client_reqid++;
		req->UdpAuthCode = GetUdpAuthCode();
		req->SeatIndex = m_seatIndex;     //0从报单席位撤单,非0从指定席位撤单
		req->Reference = orderref;
		req->OrderId = orderId; // 对委托号相对应系统号的单子进行撤单(此字段为必填项)
		iRet = client_Ptr->Send(sendbuf, sizeof(DstarApiReqOrderDeleteField) + sizeof(DstarApiHead)); //UDP发送
	}
	else
	{
		uint32_t accountIdx, authCode, orderref;
		if (!extractEntrustID(action->getEntrustID(), accountIdx, authCode, orderref))
		{
			write_log(m_Sink, LL_ERROR, "[TraderEsunny] cancel order by TCP error,orderref is not exists.");
			return -1;
		}

		DstarApiReqOrderDeleteField  req;
		memset(&req, 0, sizeof(req));
		req.AccountIndex = GetAccountIndex();
		req.ClientReqId = client_reqid++;
		req.Reference = orderref;

		req.OrderId = orderId;
		write_log(m_Sink, LL_DEBUG, "[TraderEsunny] cancel order,orderid:{},reference:{}", action->getOrderID(), orderref);
		req.UdpAuthCode = GetUdpAuthCode();
		req.SeatIndex = m_seatIndex;
		iRet = m_pUserAPI->ReqOrderDelete(&req);
	}
	if (iRet != 0)
	{
		// 2026-12-21: 撤单同步发送失败返回 <0, 交适配器既有重试/对账链处理
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Sending cancel request failed: errCode{},orderId:{}", iRet, action->getOrderID());
		return -1;
	}

	return 0;
}



int TraderEsunny::doReqFundDirect()
{
	if (m_pUserAPI == NULL)
		return -1;

	//无网关5s节流直接发起ReqQryFund; 仅发送成功时刷新节流戳(发送失败不阻塞下次立即重试)
	uint64_t nowMs = (uint64_t)TimeUtils::getLocalTimeNow();
	int bRet = m_pUserAPI->ReqQryFund();
	if (bRet == 0)
		m_lastQryFundMs = nowMs;
	else
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] ReqQryFund failed: {}", bRet);
	return bRet;
}

int TraderEsunny::queryAccount()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	//首轮初始化/ready同步未完成时不走5s节流:
	//TraderAdapter(_state状态机, 与本类m_wrapperState是两套状态)仅在onRspTrades末尾先把_state置为
	//AS_TRADES_QRYED再调一次queryAccount, 之后必须等下一次onRspAccount(来自OnRspQryFund)才能推到AS_ALLREADY。
	//若本次queryAccount被5s节流吞掉(例如刚置WS_ALLREADY后onRspTrades前的窗口内有queryAccount已发过ReqQryFund
	//且其应答在_state进入AS_TRADES_QRYED前到达被忽略, 或重连后残留上一轮m_lastQryFundMs), ready链将永远卡住。
	//注: OnApiReady在投递快照前已把m_wrapperState置为WS_ALLREADY, 故ready链内的queryAccount能通过上面的状态门。
	if (!m_initialFundReady.load() || m_wrapperState != WS_ALLREADY)
		return doReqFundDirect();

	//稳态节流>=5s(参照文档对ReqLastClientReqId的限频约定)
	uint64_t nowMs = (uint64_t)TimeUtils::getLocalTimeNow();
	if (nowMs - m_lastQryFundMs < 5000)
		return 0;
	return doReqFundDirect();
}

int TraderEsunny::quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust)
{
	return quoteInsertImpl(bidEntrust, askEntrust, nullptr);
}

int TraderEsunny::quoteInsertRfq(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId)
{
	// EnquiryNo 为 char[21] 系统号字符串，必须非空且限长，严禁 strtoul 解析
	if (rfqId == NULL || rfqId[0] == '\0'
		|| strnlen(rfqId, sizeof(DstarApiReqOfferInsertNewField::EnquiryNo)) >= sizeof(DstarApiReqOfferInsertNewField::EnquiryNo))
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] RFQ quote rejected: empty or oversized EnquiryNo");
		return -1;
	}
	return quoteInsertImpl(bidEntrust, askEntrust, rfqId);
}

int TraderEsunny::quoteInsertImpl(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId)
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY || !m_bReady)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Quote inserting: trading channel not ready");
		return -1;
	}
	if (bidEntrust == NULL || askEntrust == NULL)
		return -1;

	const std::string contractCode = bidEntrust->getCode();
	const int quoteContractIdx = getContractIdx(contractCode);
	if (quoteContractIdx < 0)
		return -1;

	// CZCE/SHFE/DCE/GFEX require equal quantities; all venues require integer
	// U16 quantities (1..65535). Reject locally before registering the pair.
	const std::string quoteExchange = getExchangeOf(contractCode.c_str());
	if (!esunny_quote::validateQuoteQuantities(
		quoteExchange, bidEntrust->getVolume(), askEntrust->getVolume()))
	{
		write_log(m_Sink, LL_ERROR,
			"[TraderEsunny] Quote rejected: invalid/unequal/U16 quantities {} bid={} ask={}",
			contractCode, bidEntrust->getVolume(), askEntrust->getVolume());
		return -1;
	}
	if (!esunny_quote::validateQuotePrices(bidEntrust->getPrice(), askEntrust->getPrice()))
	{
		write_log(m_Sink, LL_ERROR,
			"[TraderEsunny] Quote rejected: invalid prices {} bid={} ask={}",
			contractCode, bidEntrust->getPrice(), askEntrust->getPrice());
		return -1;
	}

	uint32_t accountIdx = 0, authCode = 0, quoteRef = 0;
	if (!extractEntrustID(bidEntrust->getEntrustID(), accountIdx, authCode, quoteRef)
		|| strlen(bidEntrust->getUserTag()) == 0 || strlen(askEntrust->getUserTag()) == 0)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Quote rejected: invalid entrust id or user tag");
		return -1;
	}

	esunny_quote::QuotePair pair;
	pair.reference = static_cast<int64_t>(quoteRef);
	pair.clientReqId = client_reqid + 1;
	pair.entrustId = bidEntrust->getEntrustID();
	pair.code = contractCode;
	pair.exchange = quoteExchange;
	pair.rfqId = (rfqId != NULL ? rfqId : "");   // P4.1: 记录发送询价号用于回声核验
	pair.buy.direct = esunny_quote::DIRECT_BUY;
	pair.buy.direction = bidEntrust->getDirection();
	pair.buy.offset = bidEntrust->getOffsetType();
	pair.buy.price = bidEntrust->getPrice();
	pair.buy.quantity = bidEntrust->getVolume();
	pair.buy.userTag = bidEntrust->getUserTag();
	pair.sell.direct = esunny_quote::DIRECT_SELL;
	pair.sell.direction = askEntrust->getDirection();
	pair.sell.offset = askEntrust->getOffsetType();
	pair.sell.price = askEntrust->getPrice();
	pair.sell.quantity = askEntrust->getVolume();
	pair.sell.userTag = askEntrust->getUserTag();
	if (!m_quoteState.registerQuote(pair))
		return -1;

	if (strlen(bidEntrust->getUserTag()) > 0)
	{
		m_eidCache.put(bidEntrust->getEntrustID(), bidEntrust->getUserTag(), 0,
			[this](const char* message) { write_log(m_Sink, LL_WARN, message); });
	}

	DstarApiReqOfferInsertNewField req;
	memset(&req, 0x00, sizeof(req));
	req.BuyOffset = wrapOffsetType(bidEntrust->getOffsetType());
	req.SellOffset = wrapOffsetType(askEntrust->getOffsetType());
	req.SeatIndex = m_seatIndex;
	req.AccountIndex = GetAccountIndex();
	req.ClientReqId = pair.clientReqId;
	req.ContractIndex = quoteContractIdx;
	strncpy(req.ContractNo, toEsunnyCode(contractCode.c_str()).c_str(),
		sizeof(DstarApiContractNoType) - 1);
	req.BuyOrderQty = bidEntrust->getVolume();
	req.SellOrderQty = askEntrust->getVolume();
	req.BuyPrice = bidEntrust->getPrice();
	req.SellPrice = askEntrust->getPrice();
	req.Reference = pair.reference;
	req.ReplaceId = DSTAR_API_REPLACE_NORMAL;   // v1 never assumes native replace
	if (rfqId != NULL && rfqId[0] != '\0')
		wt_strncpy_s(req.EnquiryNo, sizeof(req.EnquiryNo), rfqId); // F1: 防短rfqId源越界读	// P3: 询价回应标识

	const int iResult = m_pUserAPI->ReqOfferInsertNew(&req);
	if (iResult != 0)
	{
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] Quote inserting failed: {}", iResult);
		m_quoteState.unregisterQuote(pair.reference);
		return -1;
	}

	write_log(m_Sink, LL_DEBUG,
		"[TraderEsunny] Quote inserted: contract={} ref={} bid={}x{} ask={}x{}",
		contractCode, pair.reference, req.BuyPrice, req.BuyOrderQty,
		req.SellPrice, req.SellOrderQty);
	return 0;
}

int TraderEsunny::quoteAction(WTSEntrustAction* action)
{
	// Esunny has no separate quote-cancel API; ReqOrderDelete identifies the
	// report by its OrderId. When the report has not arrived yet, beginCancel
	// records AwaitingOrderId and returns "not sent"; no 0 or child ID is ever
	// substituted. The caller's next retry is a new physical attempt.
	if (m_wrapperState != WS_ALLREADY || m_pUserAPI == nullptr || !m_bReady)
		return -1;
	if (action == NULL || strlen(action->getEntrustID()) == 0)
		return -1;

	const uint32_t clientReqId = ++client_reqid;
	// 2026-12-21 P1: 移除 "FORCE" 魔法字符串；适配器层已去重，
	// EsunnyQuoteState 以自身 cancelInFlight 为物理在途唯一真源（在途重复调用返回 AlreadyPending）
	esunny_quote::CancelRequest request =
		m_quoteState.beginCancel(action->getEntrustID(), clientReqId, false);
	if (request.kind != esunny_quote::CancelBeginKind::Ready)
	{
		write_log(m_Sink, LL_INFO,
			"[TraderEsunny] cancel quote not sent: kind={} entrust={}",
			static_cast<int>(request.kind), action->getEntrustID());
		// 2026-12-21 P1.1: AlreadyPending 返回 1（物理撤单仍在途，本次未重复发送），
		// 适配器保持双层在途闩锁；丢终态由 OQM 收敛到 CancelStuck 保守冻结，不重发不丢弃。
		if (request.kind == esunny_quote::CancelBeginKind::AlreadyPending)
			return 1;
		return -1;
	}

	DstarApiReqOrderDeleteField req;
	memset(&req, 0, sizeof(req));
	req.AccountIndex = GetAccountIndex();
	req.ClientReqId = request.clientReqId;
	req.Reference = request.reference;
	req.OrderId = request.orderId;
	req.UdpAuthCode = GetUdpAuthCode();
	req.SeatIndex = m_seatIndex;
	const int iRet = m_pUserAPI->ReqOrderDelete(&req);
	m_quoteState.finishCancel(request.token, iRet == 0);
	if (iRet != 0)
	{
		write_log(m_Sink, LL_ERROR,
			"[TraderEsunny] Sending quote cancel failed: errCode={},orderId={}",
			iRet, request.orderId);
		return -1;
	}
	return 0;
}

int TraderEsunny::queryPositions()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	//Esunny为快照+按需查询模型: 运行时持仓查询直连ReqQryPosition, 应答走OnRspQryPosition(bLast)
	//节流>=5s(参照文档对ReqLastClientReqId的限频约定)
	uint64_t nowMs = (uint64_t)TimeUtils::getLocalTimeNow();
	if (nowMs - m_lastQryPosMs < 5000)
		return 0;
	m_lastQryPosMs = nowMs;
	int bRet = m_pUserAPI->ReqQryPosition();
	if (bRet != 0)
		write_log(m_Sink, LL_ERROR, "[TraderEsunny] ReqQryPosition failed: {}", bRet);
	return bRet;
}

int TraderEsunny::queryOrders()
{
	//Esunny快照模型(文档§5): 委托由Init自动快照OnRspOrder覆盖(已在OnApiReady统一投递), 无按需查询接口
	return 0;
}

int TraderEsunny::queryTrades()
{
	//Esunny快照模型(文档§5): 成交由Init自动快照OnRspMatch覆盖(已在OnApiReady统一投递), 无按需查询接口
	return 0;
}

int TraderEsunny::querySettlement(uint32_t uDate)
{
	return 0;
}

void TraderEsunny::OnRspOrder(const DstarApiOrderField* pOrder)
{
	if (NULL == pOrder) return;
	WTSOrderInfo* orderInfo = makeOrderInfo(pOrder);
	if (orderInfo == NULL) return;

	bool appended = false;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_collectingInitSnapshot.load())
		{
			if (NULL == m_ayOrders) m_ayOrders = WTSArray::create();
			//append(..., false)接管create()的1引用(原true多retain一次, clear后仍残留1引用泄漏)
			m_ayOrders->append(orderInfo, false);
			appended = true;
		}
	}
	//运行期/投递完成后到达的非收集期快照回调不混入m_ayOrders, 直接释放防跨轮累积污染
	if (!appended)
		orderInfo->release();
}

void TraderEsunny::OnRspQryPosition(const DstarApiPositionField* pPosition, bool bLast)
{
	//运行时按需持仓查询应答(ReqQryPosition的响应): 累积到独立数组,bLast统一投递
	//(与Init快照数组m_ayPositions隔离; pPosition在bLast时可能为NULL)
	if (pPosition)
	{
		if (NULL == m_ayQryPositions)
			m_ayQryPositions = WTSArray::create();

		WTSPositionItem* pos_buy = makePositionItem(pPosition, WDT_LONG);
		if (pos_buy) m_ayQryPositions->append(pos_buy, false);
		WTSPositionItem* pos_sell = makePositionItem(pPosition, WDT_SHORT);
		if (pos_sell) m_ayQryPositions->append(pos_sell, false);
	}

	if (bLast)
	{
		if (NULL == m_ayQryPositions)
			m_ayQryPositions = WTSArray::create();
		write_log(m_Sink, LL_INFO, "[TraderEsunny] QryPosition done, deliver {} position items.", m_ayQryPositions->size());
		if (m_Sink) m_Sink->onRspPosition(m_ayQryPositions);
		m_ayQryPositions->clear();
	}
}

void TraderEsunny::OnRspContract(const DstarApiContractField* pContract)
{
	m_nContractIdx = pContract->ContractIndex;
	std::string strCode = pContract->ContractNo;
	//全量建立合约索引与交易所映射(删除原19个AP/PF硬编码白名单)
	m_contractIndex[strCode] = pContract->ContractIndex;
	m_mapContractExchg[strCode] = mapExchangeId(pContract->ExchangeId);
	//合约快照DEBUG级输出(全量数百合约, 避免启动刷屏)
	write_log(m_Sink, LL_DEBUG, "[TraderEsunny] OnRspContract ExchangeId:{} ContractIndex:{} ContractNo:{}", pContract->ExchangeId, pContract->ContractIndex, pContract->ContractNo);
}

void TraderEsunny::OnRspCmbContract(const DstarApiCmbContractField* pCmbContract)
{
}

void TraderEsunny::OnFrontDisconnected()
{
	m_wrapperState = WS_NOTLOGIN;
	m_bReady = false;
	m_initialFundReady = false;
	m_lastQryFundMs = 0;
	//断线后准备重连快照: 丢弃旧轮残留快照数组并重新开启收集门, 兼容SDK内部自动重连(不再经DoLogin)路径
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_ayFund) { m_ayFund->release(); m_ayFund = NULL; }
		if (m_ayPositions) { m_ayPositions->release(); m_ayPositions = NULL; }
		if (m_ayOrders) { m_ayOrders->release(); m_ayOrders = NULL; }
		if (m_ayTrades) { m_ayTrades->release(); m_ayTrades = NULL; }
		m_collectingInitSnapshot = true;
	}
	if (m_Sink)
		m_Sink->handleEvent(WTE_Close, 0);
}

void TraderEsunny::OnRspError(DstarApiErrorCodeType nErrorCode)
{
	write_log(m_Sink, LL_ERROR, "[TraderEsunny] Api Run failed,ErrCode:{}", nErrorCode);
	//m_Sink->handleTraderLog(LL_ERROR, fmtutil::format("{} Rsponse ErrCode: {} : {}", nErrorCode));
}

void TraderEsunny::OnRspPwdMod(const DstarApiRspPwdModField* pRspPwdModField)
{
}

void TraderEsunny::OnRspSubmitInfo(const DstarApiRspSubmitInfoField* pRspSubmitInfo)
{
	write_log(m_Sink, LL_INFO, "[TraderEsunny] {} Submit SystemInfo Response,ErrCode:{}", pRspSubmitInfo->AccountNo, pRspSubmitInfo->ErrorCode);
}

void TraderEsunny::OnRspSeat(const DstarApiSeatField* pSeat)
{
}

void TraderEsunny::OnRspTrdFeeParam(const DstarApiTrdFeeParamField* pFeeParam)
{
}

///保证金参数响应
void TraderEsunny::OnRspTrdMarParam(const DstarApiTrdMarParamField* pMarParam)
{
}

///交易权限响应
void TraderEsunny::OnRspTradeRight(const DstarApiTradeRightField* pTradeRight)
{
}

///客户品种白名单响应
void TraderEsunny::OnRspAccountCommList(const DstarApiAccountCommListField* pAccountCommList)
{
}

///市场状态信息响应
void TraderEsunny::OnRspTrdExchangeState(const DstarApiTrdExchangeStateField* pTrdExchangeState)
{
}

///资金快照响应
void TraderEsunny::OnRspFund(const DstarApiFundField* pFund)
{
	if (NULL == pFund) return;
	WTSAccountInfo* fundInfo = WTSAccountInfo::create();
	fundInfo->setPreBalance(pFund->PreEquity);
	fundInfo->setCloseProfit(pFund->CloseProfit);
	fundInfo->setDynProfit(pFund->PositionProfit);
	fundInfo->setMargin(pFund->Margin);
	fundInfo->setAvailable(pFund->Avail);
	fundInfo->setCommission(pFund->Fee);
	fundInfo->setFrozenMargin(pFund->FrozenMargin);
	//fundInfo->setFrozenCommission(pFund->F);
	fundInfo->setDeposit(pFund->CashIn);
	fundInfo->setWithdraw(pFund->CashOut);
	fundInfo->setBalance(fundInfo->getPreBalance() + fundInfo->getCloseProfit() - fundInfo->getCommission() + fundInfo->getDeposit() - fundInfo->getWithdraw());
	fundInfo->setCurrency("CNY");
	//write_log(m_Sink, LL_INFO, "[TraderEsunny] QryFund Response Info1,AccountNo:{}", pFund->AccountNo);
	bool appended = false;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_collectingInitSnapshot.load())
		{
			if (NULL == m_ayFund) m_ayFund = WTSArray::create();
			m_ayFund->append(fundInfo, false);
			appended = true;
		}
	}
	if (!appended)
		fundInfo->release();
}

///昨持仓快照响应(当日不变的BOD权威源, 缓存供日亏锚定/对账使用)
void TraderEsunny::OnRspPrePosition(const DstarApiPrePositionField* pPrePosition)
{
	if (NULL == pPrePosition) return;
	m_mapPrePos[pPrePosition->ContractNo] = *pPrePosition;
	write_log(m_Sink, LL_DEBUG, "[TraderEsunny] OnRspPrePosition ContractNo:{}, PreBuy:{}@{}, PreSell:{}@{}",
		pPrePosition->ContractNo, pPrePosition->PreBuyQty, pPrePosition->PreBuyAvgPrice,
		pPrePosition->PreSellQty, pPrePosition->PreSellAvgPrice);
}

///实时持仓快照响应
void TraderEsunny::OnRspPosition(const DstarApiPositionField* pPosition)
{
	//write_log(m_Sink, LL_INFO, "[TraderEsunny] Run Function OnRspPosition Sequence:{}.", client_sequenceid);
	//write_log(m_Sink, LL_INFO, "[TraderEsunny] OnRspPosition,AccountNo:{},ContractNo:{},PreBuyQty:{},TodayBuyQty:{},PreSellQty:{},TodaySellQty:{},BuyAvgPrice:{},SellAvgPrice:{}", pPosition->AccountNo, pPosition->ContractNo, pPosition->PreBuyQty, pPosition->TodayBuyQty, pPosition->PreSellQty, pPosition->TodaySellQty, pPosition->BuyAvgPrice, pPosition->SellAvgPrice);
	if (NULL == pPosition) return;
	client_sequenceid++;

	WTSPositionItem* pos_buy = makePositionItem(pPosition, WDT_LONG);
	WTSPositionItem* pos_sell = makePositionItem(pPosition, WDT_SHORT);
	uint32_t curSize = 0;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_collectingInitSnapshot.load())
		{
			if (NULL == m_ayPositions)
				m_ayPositions = WTSArray::create();
			if (pos_buy) { m_ayPositions->append(pos_buy, false); pos_buy = NULL; }
			if (pos_sell) { m_ayPositions->append(pos_sell, false); pos_sell = NULL; }
			curSize = m_ayPositions->size();
		}
	}
	if (pos_buy) pos_buy->release();
	if (pos_sell) pos_sell->release();
	write_log(m_Sink, LL_DEBUG, "[TraderEsunny] OnRspPosition,ContractNo:{},PositionData:{}", pPosition->ContractNo, curSize);
}


void TraderEsunny::OnRspOffer(const DstarApiOfferField* pOffer)
{
	// Snapshot reports cache IDs/matches and unseen terminals, never new rejects.
	handleQuoteOffer(pOffer, esunny_quote::OfferEventSource::Snapshot);
}

///成交响应
void TraderEsunny::OnRspMatch(const DstarApiMatchField* pMatch)
{
	if (NULL == pMatch) return;
	WTSTradeInfo* traderInfo = makeTradeInfo(pMatch);
	if (traderInfo == NULL) return;

	bool appended = false;
	{
		std::lock_guard<std::mutex> lock(m_snapMtx);
		if (m_collectingInitSnapshot.load())
		{
			if (NULL == m_ayTrades) m_ayTrades = WTSArray::create();
			//append(..., false)接管create()的1引用(原true多retain一次导致clear后泄漏)
			m_ayTrades->append(traderInfo, false);
			appended = true;
		}
	}
	if (!appended)
		traderInfo->release();
}

///出入金响应
void TraderEsunny::OnRspCashInOut(const DstarApiCashInOutField* pCashInOut)
{
}

///报单应答
void TraderEsunny::OnRspOrderInsert(const DstarApiRspOrderInsertField* pOrderInsert)
{
	if (pOrderInsert == NULL)
		return;

	write_log(m_Sink, pOrderInsert->ErrCode == 0 ? LL_DEBUG : LL_ERROR,
		"[TraderEsunny] OnRspOrderInsert OrderId:{} ErrCode:{} Ref:{} ClientReqId:{} SeatIndex:{}",
		pOrderInsert->OrderId, pOrderInsert->ErrCode, pOrderInsert->Reference,
		pOrderInsert->ClientReqId, pOrderInsert->SeatIndex);

	bindPendingOrderId(static_cast<int64_t>(pOrderInsert->OrderId),
		static_cast<int64_t>(pOrderInsert->Reference));

	// 报单应答拒单(如 20018 资金不足 / 20039 价格异常)必须送达策略 on_entrust(false)
	if (pOrderInsert->ErrCode != 0 && m_Sink)
	{
		const int64_t oid = static_cast<int64_t>(pOrderInsert->OrderId);
		const int64_t ref = static_cast<int64_t>(pOrderInsert->Reference);
		if (!m_orderTracker.onInsertReject(oid))
			return;		// 后续 OnRtnOrder(FAIL) 不再重复上报

		char msg[128];
		snprintf(msg, sizeof(msg), "OrderInsert rejected, ErrCode:%u, OrderId:%llu",
			(unsigned)pOrderInsert->ErrCode, (unsigned long long)pOrderInsert->OrderId);
		WTSError* err = makeErrorInfo(WEC_ORDERINSERT, msg);

		// 应答无合约/方向/数量字段: 用下单时缓存的 PendingEntrust 还原 WTSEntrust,
		// 否则适配器 getContract(NULL) 提前返回, 策略永远收不到拒单。
		PendingEntrust pe;
		WTSEntrust* entrust = lookupPendingEntrust(ref, oid, pe) ? makeEntrustFromPending(pe) : nullptr;
		if (entrust != nullptr)
		{
			m_Sink->onRspEntrust(entrust, err);
			entrust->release();
		}
		else
		{
			write_log(m_Sink, LL_ERROR, "[TraderEsunny] OnRspOrderInsert reject without cached entrust: ErrCode={}, OrderId={}, Ref={}",
				pOrderInsert->ErrCode, pOrderInsert->OrderId, pOrderInsert->Reference);
		}
		err->release();
	}
}

void TraderEsunny::OnRspOfferInsert(const DstarApiRspOfferInsertField* pOfferInsert)
{
	if (pOfferInsert == NULL)
		return;

	const int64_t reference = static_cast<int64_t>(pOfferInsert->Reference);
	const auto event = m_quoteState.onInsertAck(reference,
		pOfferInsert->ClientReqId,
		static_cast<uint64_t>(pOfferInsert->OrderId),
		pOfferInsert->ErrCode);
	if (event.kind != esunny_quote::QuoteEventKind::InsertRejected)
		return;

	esunny_quote::QuotePairSnapshot snapshot;
	if (!m_quoteState.snapshot(event.reference, snapshot))
		return;
	const std::string message = "Esunny quote insert rejected: ErrCode=" +
		std::to_string(pOfferInsert->ErrCode);
	notifyQuoteLegReject(snapshot, esunny_quote::DIRECT_BUY, message.c_str());
	notifyQuoteLegReject(snapshot, esunny_quote::DIRECT_SELL, message.c_str());
}

///撤单应答
void TraderEsunny::OnRspOrderDelete(const DstarApiRspOrderDeleteField* pOrderDelete)
{
	if (pOrderDelete == NULL)
		return;

	write_log(m_Sink, pOrderDelete->ErrCode == 0 ? LL_DEBUG : LL_ERROR,
		"[TraderEsunny] OnRspOrderDelete OrderId:{} ErrCode:{} Ref:{} ClientReqId:{} SeatIndex:{}",
		pOrderDelete->OrderId, pOrderDelete->ErrCode, pOrderDelete->Reference,
		pOrderDelete->ClientReqId, pOrderDelete->SeatIndex);

	bindPendingOrderId(static_cast<int64_t>(pOrderDelete->OrderId),
		static_cast<int64_t>(pOrderDelete->Reference));

	const auto deleteEvent = m_quoteState.onDeleteAck(
		static_cast<int64_t>(pOrderDelete->Reference),
		static_cast<uint64_t>(pOrderDelete->OrderId),
		pOrderDelete->ClientReqId, pOrderDelete->ErrCode);

	if (pOrderDelete->ErrCode == 0)
		return;

	// quote 腿的撤单被拒：补传带代表腿 userTag / entrustId / orderId 的 action。
	// 过期 ClientReqId 的迟到应答(kind == Normal)不上抛，避免误清新在途撤单闩锁。
	if (deleteEvent.kind != esunny_quote::QuoteEventKind::Unknown)
	{
		esunny_quote::QuotePairSnapshot snapshot;
		if (deleteEvent.reportCancelReject && m_Sink
			&& m_quoteState.snapshot(deleteEvent.reference, snapshot))
		{
			reportQuoteCancelReject(snapshot, static_cast<uint64_t>(pOrderDelete->OrderId),
				pOrderDelete->ErrCode, "OnRspOrderDelete");
		}
		return;
	}

	// 普通报单的撤单被拒统一走 onTraderError(WEC_ORDERCANCEL, action)。
	char oid[64] = { 0 };
	snprintf(oid, sizeof(oid), "%lld", (long long)pOrderDelete->OrderId);

	const char* usertag = m_oidCache.get(oid);
	if (usertag == NULL || strlen(usertag) == 0)
	{
		char eid[64] = { 0 };
		generateEntrustID(eid, m_accountIndex, m_udpAuthCode, (uint32_t)pOrderDelete->Reference);
		usertag = m_eidCache.get(eid);
	}

	PendingEntrust pe;
	const bool hasPending = lookupPendingEntrust(
		static_cast<int64_t>(pOrderDelete->Reference), static_cast<int64_t>(pOrderDelete->OrderId), pe);
	if ((usertag == NULL || strlen(usertag) == 0) && hasPending && !pe.userTag.empty())
		usertag = pe.userTag.c_str();

	const char* code = hasPending ? pe.code.c_str() : "";
	const char* exchg = hasPending ? pe.exchg.c_str() : "";
	WTSEntrustAction* action = WTSEntrustAction::create(code, exchg);
	action->setOrderID(oid);
	if (usertag != NULL && strlen(usertag) > 0)
		action->setUserTag(usertag);

	reportCancelReject(action, pOrderDelete->ErrCode, "OnRspOrderDelete", false);
	action->release();
}

///最新请求号应答
void TraderEsunny::OnRspLastReqId(const DstaApiRspLastReqIdField* pLastReqId)
{
}

// 密码修改通知（收到此通知后API会主动断开连接）
void TraderEsunny::OnRtnPwdMod(const DstarApiPwdModField* pPwdModField)
{

}

///委托通知 (撤单失败时返回委托通知,委托状态不变或终态,包含撤单失败的错误码)
void TraderEsunny::OnRtnOrder(const DstarApiOrderField* pOrder)
{
	if (pOrder == NULL)
		return;

	// Native quote child attribution. Quote children are classified by
	// EsunnyQuoteState (never m_orderTracker, which is keyed by shared OrderId)
	// and normalized into synthesized per-leg WTSOrderInfo via dispatchQuoteEvent.
	{
		esunny_quote::OfferStatus childStatus = esunny_quote::OfferStatus::Live;
		switch (pOrder->OrderState) {
		case DSTAR_API_STATUS_FILL: childStatus = esunny_quote::OfferStatus::Filled; break;
		case DSTAR_API_STATUS_FAIL: childStatus = esunny_quote::OfferStatus::Failed; break;
		case DSTAR_API_STATUS_DELETE:
		case DSTAR_API_STATUS_LEFTDELETE:
		case DSTAR_API_STATUS_SYSDELETE:
			childStatus = esunny_quote::OfferStatus::Canceled; break;
		default: break;
		}
		const auto childEvent = m_quoteState.onOrderNotification(
			static_cast<int64_t>(pOrder->Reference), pOrder->Direct,
			static_cast<uint64_t>(pOrder->OrderId), pOrder->ErrCode, childStatus,
			static_cast<double>(pOrder->MatchQty));
		if (childEvent.kind != esunny_quote::QuoteEventKind::Unknown)
		{
			write_log(m_Sink, LL_DEBUG,
				"[TraderEsunny] OnRtnOrder quote child id={} ref={} dir={} state={} err={} match={}",
				pOrder->OrderId, pOrder->Reference, pOrder->Direct,
				pOrder->OrderState, pOrder->ErrCode, pOrder->MatchQty);
			esunny_quote::QuotePairSnapshot snapshot;
			if (m_quoteState.snapshot(childEvent.reference, snapshot))
				dispatchQuoteEvent(childEvent, snapshot, pOrder->OrderState, pOrder->ErrCode);
			return;
		}
	}

	// 2026-12-21: 报单失败通知与终态推送去重分离(原 m_orderInfo 终态即删导致
	// B/81004 误报下单失败 261 次/日, 且 1/2 后到的 8/85002 拒单被吞 80 次/日)。
	const auto decision = m_orderTracker.onRtnOrder(
		static_cast<int64_t>(pOrder->OrderId), pOrder->OrderState, pOrder->ErrCode);

	const std::string exchg = getExchangeOf(pOrder->ContractNo1);
	const std::string fwCode = exchg.empty() ? std::string(pOrder->ContractNo1)
		: toFrameworkCode(pOrder->ContractNo1, exchg);

	char eid[64] = { 0 };
	generateEntrustID(eid, m_accountIndex, m_udpAuthCode, (uint32_t)pOrder->Reference);
	const char* usertag = m_eidCache.get(eid);
	if (usertag == NULL || strlen(usertag) == 0)
	{
		char oidBuf[64];
		snprintf(oidBuf, sizeof(oidBuf), "%lld", (long long)pOrder->OrderId);
		usertag = m_oidCache.get(oidBuf);
	}

	// 单行精简日志(原 23 字段全量 + userTag + orderID + RspEntrust 共 4~5 行/推送, 日均 55MB)
	write_log(m_Sink, LL_DEBUG,
		"[TraderEsunny] OnRtnOrder id={} ref={} code={} dir={} off={} state={} err={} qty={} match={} price={} tag={}",
		pOrder->OrderId, pOrder->Reference, pOrder->ContractNo1,
		pOrder->Direct, pOrder->Offset, pOrder->OrderState, pOrder->ErrCode,
		pOrder->OrderQty, pOrder->MatchQty, pOrder->OrderPrice,
		(usertag && strlen(usertag) > 0) ? usertag : "-");

	// 缓存委托摘要(若下单时未缓存, 例如会话恢复/手工单), 供撤单被拒补全合约与 usertag
	if (!exchg.empty() && usertag != NULL && strlen(usertag) > 0)
	{
		PendingEntrust existing;
		if (!lookupPendingEntrust(static_cast<int64_t>(pOrder->Reference),
			static_cast<int64_t>(pOrder->OrderId), existing))
		{
			PendingEntrust pe;
			pe.code = fwCode;
			pe.exchg = exchg;
			pe.userTag = usertag;
			pe.entrustID = eid;
			pe.direction = wrapDirectionType(pOrder->Direct, pOrder->Offset);
			pe.offsetType = wrapOffsetType(pOrder->Offset);
			pe.volume = pOrder->OrderQty;
			pe.price = pOrder->OrderPrice;
			pe.orderRef = static_cast<int64_t>(pOrder->Reference);
			pe.orderId = static_cast<int64_t>(pOrder->OrderId);
			rememberPendingEntrust(pe);
		}
		else
		{
			bindPendingOrderId(static_cast<int64_t>(pOrder->OrderId),
				static_cast<int64_t>(pOrder->Reference));
		}
	}

	// 1) 仅 OrderState == FAIL('8') 才是真正的下单被拒; B/C/D/7 带 ErrCode(如 81004) 绝不报下单失败
	if (decision.notifyInsertFail)
	{
		WTSEntrust* entrust = makeEntrust(pOrder);
		if (entrust != nullptr)
		{
			std::string msg = fmtutil::format("Order Insert Error.(ErrCode={})", pOrder->ErrCode);
			WTSError* err = WTSError::create(WEC_ORDERINSERT, msg.c_str());
			if (m_Sink)
				m_Sink->onRspEntrust(entrust, err);
			err->release();
			entrust->release();
		}
	}

	// 2) 非 FAIL 状态携带 ErrCode != 0 -> 撤单被拒(含 OrderState:B/C/7 ErrCode:81004 重复撤单)
	if (decision.reportCancelReject && m_Sink)
	{
		char oid[64];
		snprintf(oid, sizeof(oid), "%lld", (long long)pOrder->OrderId);
		WTSEntrustAction* action = WTSEntrustAction::create(fwCode.c_str(), exchg.c_str());
		action->setOrderID(oid);
		action->setEntrustID(eid);
		if (usertag != NULL && strlen(usertag) > 0)
			action->setUserTag(usertag);
		reportCancelReject(action, pOrder->ErrCode, "OnRtnOrder", false);
		action->release();
	}

	// 3) 订单状态推送(重复终态已去重)
	if (decision.pushOrder)
	{
		WTSOrderInfo* orderInfo = makeOrderInfo(pOrder);
		if (orderInfo)
		{
			if (pOrder->OrderState == DSTAR_API_STATUS_FAIL)
				orderInfo->setError(true);	// FAIL 是拒单错单, 不是普通已撤单
			if (m_Sink)
				m_Sink->onPushOrder(orderInfo);
			orderInfo->release();
		}
	}
}

///成交通知
void TraderEsunny::OnRtnMatch(const DstarApiMatchField* pMatch)
{
	write_log(m_Sink, LL_INFO, "[TraderEsunny] OnRtnMatch MatchId:{} AccountNo:{} CloseProfit:{} ContractNo:{} Direct:{} ExchMatchNo:{} Fee:{} FrozenMargin:{} Hedge:{} Margin:{} MatchId:{} MatchPrice:{} MatchQty:{} MatchTime:{} Offset:{} OrderId:{} OrderType:{} Premium:{} Reference:{} SerialId:{} SystemNo:{} UpdateTime:{}", pMatch->MatchId, pMatch->AccountNo, pMatch->CloseProfit, pMatch->ContractNo, pMatch->Direct, pMatch->ExchMatchNo, pMatch->Fee, pMatch->FrozenMargin, pMatch->Hedge, pMatch->Margin, pMatch->MatchId, pMatch->MatchPrice, pMatch->MatchQty, pMatch->MatchTime, pMatch->Offset, pMatch->OrderId, pMatch->OrderType, pMatch->Premium, pMatch->Reference, pMatch->SerialId, pMatch->SystemNo, pMatch->UpdateTime);
	WTSTradeInfo* tRecord = makeTradeInfo(pMatch);
	if (tRecord)
	{
		if (m_Sink)
			m_Sink->onPushTrade(tRecord);
		tRecord->release();
	}
}

///出入金通知
void TraderEsunny::OnRtnCashInOut(const DstarApiCashInOutField* pCashInOut)
{
}

///报价通知 (撤单失败时返回报价通知,报价状态不变,包含撤单失败的错误码)
void TraderEsunny::OnRtnOffer(const DstarApiOfferField* pOffer)
{
	// Realtime merged quote notification: synthesizes per-leg WTSOrderInfo.
	handleQuoteOffer(pOffer, esunny_quote::OfferEventSource::Realtime);
}

///询价通知
void TraderEsunny::OnRtnEnquiry(const DstarApiEnquiryField* pEnquiry)
{
	// P4.1/v6.3: Esunny 询价经交易接口通知流 OnRtnEnquiry 下发（行情接口无此接口）。
	// EnquiryNo 为 char[21] 不透明字符串（严禁 strtoul）；Direct 'N'(DSTAR_API_DIRECT_ALL) 归一化为 0=双边。
	if (pEnquiry == NULL || m_Sink == NULL)
		return;
	const std::string enqId(pEnquiry->EnquiryNo, strnlen(pEnquiry->EnquiryNo, sizeof(pEnquiry->EnquiryNo)));
	const std::string rawContract(pEnquiry->ContractNo, strnlen(pEnquiry->ContractNo, sizeof(pEnquiry->ContractNo)));
	if (enqId.empty() || rawContract.empty())
		return;
	if (enqId.size() >= sizeof(wtp::WTSRfqInfo::rfqId) || rawContract.size() >= sizeof(wtp::WTSRfqInfo::stdCode)) {
		write_log(m_Sink, LL_WARN, "[TraderEsunny] OnRtnEnquiry ignored: id/contract too long id={} code={}",
			enqId.c_str(), rawContract.c_str());
		return;
	}

	// DstarApiEnquiryField 无 ExchangeId 字段：必须命中合约快照交易所映射（与 makeOrderInfo 一致），
	// 未命中时严禁拼接裸 fwCode 上抛（裸码无交易所前缀会导致 findOqmForCode 误路由/误标 Unsupported）。
	const std::string exchg = getExchangeOf(rawContract.c_str());
	if (exchg.empty()) {
		write_log(m_Sink, LL_WARN, "[TraderEsunny] OnRtnEnquiry skipped: unknown exchange (contract snapshot not ready?) code={} id={}",
			rawContract, enqId);
		return;
	}

	const std::string fwCode = toFrameworkCode(rawContract.c_str(), exchg);
	std::string stdCode = exchg + "." + fwCode;
	if (m_bdMgr != NULL) {
		if (WTSContractInfo* c = m_bdMgr->getContract(fwCode.c_str(), exchg.c_str()))
			stdCode = c->getFullCode();
	}
	if (stdCode.size() >= sizeof(wtp::WTSRfqInfo::stdCode)) {
		write_log(m_Sink, LL_WARN, "[TraderEsunny] OnRtnEnquiry skipped: stdCode too long ({})", stdCode);
		return;
	}

	wtp::WTSRfqInfo rfq{};
	wt_strncpy_s(rfq.rfqId, sizeof(rfq.rfqId), enqId.c_str()); // F1: 防短enqId源越界读63B
	wt_strncpy_s(rfq.stdCode, sizeof(rfq.stdCode), stdCode.c_str()); // F1: 防短stdCode源越界读63B
	rfq.direct = esunny_rfq::normalizeRfqDirect(pEnquiry->Direct);
	rfq.exchTimeMs = 0;	// DstarApiEnquiryField 无时间字段
	rfq.recvMs = static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
	// channelId 留空由 TraderAdapter 填入自身通道 ID，保证适配器去重/路由一致

	write_log(m_Sink, LL_INFO, "[TraderEsunny] OnRtnEnquiry id={} code={} direct={}",
		rfq.rfqId, rfq.stdCode, rfq.direct);
	m_Sink->onRtnRfq(&rfq);
}
///市场状态通知
void TraderEsunny::OnRtnTrdExchangeState(const DstarApiTrdExchangeStateField* pTrdExchangeState)
{
}

///浮盈通知
void TraderEsunny::OnRtnPosiProfit(const DstarApiPosiProfitField* pPosiProfit)
{
}

///席位信息通知
void TraderEsunny::OnRtnSeat(const DstarApiSeatField* pSeat)
{
}

///交易权限通知 (当添加或者修改某个品种交易权限时，会推送此通知)
void TraderEsunny::OnRtnTradeRight(const DstarApiTradeRightField* pTradeRight)
{
}

///交易权限删除通知 (当删除某个品种交易权限时，会推送此通知)
void TraderEsunny::OnRtnTradeRightDel(const DstarApiTradeRightDelField* pTradeRightDel)
{
}

///资金查询响应(运行时按需查询ReqQryFund的应答)
void TraderEsunny::OnRspQryFund(const DstarApiFundField* pFund)
{
	if (NULL == pFund) return;
	//仅投递本次查询的资金应答(快照资金已在OnApiReady统一投递, 不动快照数组)
	WTSArray* ayFund = WTSArray::create();
	WTSAccountInfo* fundInfo = WTSAccountInfo::create();
	fundInfo->setPreBalance(pFund->PreEquity);
	fundInfo->setCloseProfit(pFund->CloseProfit);
	fundInfo->setDynProfit(pFund->PositionProfit);
	fundInfo->setMargin(pFund->Margin);
	fundInfo->setAvailable(pFund->Avail);
	fundInfo->setCommission(pFund->Fee);
	fundInfo->setFrozenMargin(pFund->FrozenMargin);
	fundInfo->setDeposit(pFund->CashIn);
	fundInfo->setWithdraw(pFund->CashOut);
	fundInfo->setBalance(fundInfo->getPreBalance() + fundInfo->getCloseProfit() - fundInfo->getCommission() + fundInfo->getDeposit() - fundInfo->getWithdraw());
	fundInfo->setCurrency("CNY");
	ayFund->append(fundInfo, false);
	if (m_Sink) m_Sink->onRspAccount(ayFund);
	ayFund->release();
	//首轮查询资金应答已投递给适配器(onRspAccount内完成AS_TRADES_QRYED->AS_ALLREADY切换),
	//此后进入稳态, 后续queryAccount恢复5s节流。必须在onRspAccount返回后(锁外)再置true。
	m_initialFundReady = true;
}
