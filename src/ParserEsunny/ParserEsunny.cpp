#include "ParserEsunny.h"

#include "../Includes/WTSVersion.h"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/IBaseDataMgr.h"

#include "../Share/ModuleHelper.hpp"
#include "../Share/TimeUtils.hpp"
#include "../Share/StdUtils.hpp"

#include "../Share/fmtlib.h"
#include <vector>
#include <algorithm>

#include <boost/filesystem.hpp>

#include <iostream>
//using namespace std;

template<typename... Args>
inline void write_log(IParserSpi* sink, WTSLogLevel ll, const char* format, const Args&... args)
{
	if (sink == NULL)
		return;

	static thread_local char buffer[512] = { 0 };
	fmtutil::format_to(buffer, format, args...);

	sink->handleParserLog(ll, buffer);
}



extern "C"
{
	EXPORT_FLAG IParserApi* createParser()
	{
		ParserEsunny* parser = new ParserEsunny();
		return parser;
	}

	EXPORT_FLAG void deleteParser(IParserApi*& parser)
	{
		if (NULL != parser)
		{
			delete parser;
			parser = NULL;
		}
	}
};


uint32_t strToTime(const char* strTime)
{
	std::string str = strTime;
	StrUtil::replace(str, ":", "");
	StrUtil::replace(str, ".", "");

	return strtoul(str.c_str(), NULL, 10);
}


ParserEsunny::ParserEsunny()
	:m_pUserAPI(nullptr)
	, m_uTradingDate(0)
	, m_loginState(LS_NOTLOGIN)
	, m_bStopped(false)
	, m_bReconnect(false)
	, m_bReady(false)
{
}

ParserEsunny::~ParserEsunny()
{
	if (m_pUserAPI) m_funcDestroyer(m_pUserAPI);
	m_pUserAPI = nullptr;
}

bool ParserEsunny::init(WTSVariant* config)
{
	m_strHost = config->getCString("host");
	m_nPort = config->getInt32("port");
	m_strLogPath = config->getCString("logpath");
	m_strCommodity = config->getCString("commodity");
	m_isFuture = config->getBoolean("isFuture");
	if (config->get("cpuid")) m_cpuId = config->getInt32("cpuid");	//未配置则不绑核(原硬编码SetCpuId(2))

	std::string module = config->getCString("esunnymodule");
	if (module.empty()) module = "libdstarquoteapi";
    const char* creatorName = "CreateDstarQuoteApi";
	const char* destroyName = "FreeDstarQuoteApi";
	std::string dllpath = getBinDir() + DLLHelper::wrap_module(module.c_str(), "");
	//init阶段m_Sink为NULL(write_log静默丢弃), 关键步骤用stderr追踪(nohup_start.log可见)
	fprintf(stderr, "[ParserEsunny] init: dllpath=%s\n", dllpath.c_str());
	m_hInstYS = DLLHelper::load_library(dllpath.c_str());
	if (m_hInstYS == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: load_library FAILED: %s\n", dllpath.c_str());
		return false;
	}

	m_funcCreator = (YSCreator)DLLHelper::get_symbol(m_hInstYS, creatorName);
	m_funcDestroyer = (YSDestroyer)DLLHelper::get_symbol(m_hInstYS, destroyName);
	m_funcGetApiVersion = (YSGetApiVersion)DLLHelper::get_symbol(m_hInstYS, "GetApiVersion");
	if (m_funcCreator == NULL || m_funcDestroyer == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: get_symbol FAILED creator=%p destroyer=%p\n",
			(void*)m_funcCreator, (void*)m_funcDestroyer);
		return false;
	}

	m_pUserAPI = m_funcCreator();
	if (m_pUserAPI == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: CreateDstarQuoteApi returned NULL\n");
		return false;
	}
	fprintf(stderr, "[ParserEsunny] init: API created, version=%s\n",
		m_funcGetApiVersion ? m_funcGetApiVersion() : "unknown");

	bool iRet = m_pUserAPI->SetSpi(this);
	if (iRet != 0)
    {
	    write_log(m_Sink, LL_ERROR, "[ParserEsunny] SetAPINotify fail,err: {}", iRet);
	    return false;
    }

    if (m_pUserAPI)
    {
	    //write_log(m_Sink, LL_INFO, "[ParserEsunny] Login Start.");
	    DoLogin();
	    int ret = m_pUserAPI->Start();
	    if (ret != 0)
	    {
		    if (m_Sink) write_log(m_Sink, LL_ERROR, "[ParserEsunny] Login(Start)initialization  failed: {}", ret);
		    return false;
	    }
		write_log(m_Sink, LL_ERROR, "[ParserEsunny] API Set Success,Version: {}", m_funcGetApiVersion ? m_funcGetApiVersion() : "unknown");
    }
	return true;
}


void ParserEsunny::DoLogin()
{
	if (m_pUserAPI == nullptr) {
	        write_log(m_Sink, LL_ERROR, "[ParserEsunny] m_pUserAPI is NULL");
		return;
	}
/*
#if defined WIN32 || defined _WIN32
	char log_path[] = "C:\\Users\\Administrator\\Desktop\\";
#else
	char log_path[] = "/home/esunny/yslog/";
#endif
*/

	if (m_strLogPath.empty())
	{
#if defined WIN32 || defined _WIN32
		m_strLogPath = "C:\\Users\\Administrator\\Desktop\\";
#else
		m_strLogPath = "../../esunny/yslog/";
#endif
	}
	bool bRet = m_pUserAPI->SetHostAddress((char*)m_strHost.c_str(), m_nPort);
	if (!bRet)
    {
	    write_log(m_Sink, LL_ERROR, "[ParserEsunny] HostAddress set wrong.");
    }
	m_pUserAPI->SetApiLogPath(m_strLogPath.c_str());
	//绑核可配置(cpuid>=0生效, 缺省不绑; 原硬编码SetCpuId(2))
	if (m_cpuId >= 0) m_pUserAPI->SetCpuId(m_cpuId);
	// 设置是否自动重启
    m_pUserAPI->SetAutoRelogin(true);
}

void ParserEsunny::release()
{
	disconnect();

}

void ParserEsunny::registerSpi(IParserSpi* listener)
{
	m_Sink = listener;

	if (m_Sink)
		m_pBaseDataMgr = m_Sink->getBaseDataMgr();
}

bool ParserEsunny::connect()
{
	/*write_log(m_Sink, LL_INFO, "[ParserEsunny] Start Connecting...");
	DoLogin();
	int ret = m_pUserAPI->Start();
	if (ret != 0)
	{
		if (m_Sink)
			write_log(m_Sink, LL_ERROR, "[ParserEsunny] Login(Start)initialization  failed: {}", ret);

		return false;
	}*/
	return true;
}

//void ParseriTap::reconnect()
//{
//	login(true);
//}


void ParserEsunny::OnApiReady()
{
	//subscribe();
	{
	        std::unique_lock<std::mutex>lck(mtx);
	        m_bReady = true;
	        cv.notify_one();
	}
}

void ParserEsunny::OnDisconnect(int ReasonCode)
{ 
	if (m_Sink)
	{
		m_Sink->handleParserLog(LL_ERROR, StrUtil::printf("[ParserEsunny] Market Sevice Disconnect,ErrorCode: %d...", ReasonCode).c_str());
		m_Sink->handleEvent(WPE_Close, 0);
	}
}

void ParserEsunny::OnError(int ErrorCode)
{
	if(m_Sink){
		write_log(m_Sink, LL_ERROR, "[ParserEsunny] API Run Error,ErrorCode:{}.",ErrorCode);
	}
}

void ParserEsunny::OnRspCommodity(const DstarQuoteApiCommodityData* buf, bool isLast)
{
	 //write_log(m_Sink, LL_INFO, "[ParserEsunny] Accept Commodity Data.");   
}

void ParserEsunny::OnRspContract(const char* buf, bool isLast)
{
	//std::string strCode=(string)buf;
	//if(strCode.substr(6,2) == "AP" || strCode.substr(6,2) == "PF"){
	//write_log(m_Sink, LL_INFO, "[ParserEsunny] *************************");
	//write_log(m_Sink, LL_INFO, "[ParserEsunny] The Contracts Code:{}", (std::string)buf);
	//write_log(m_Sink, LL_INFO, "[ParserEsunny] *************************");
   // }
}

void ParserEsunny::OnRtnQuote(const DstarApiQuoteData* info)
{
	
	//write_log(m_Sink, LL_INFO, "[ParserEsunny]Start Accept And Parser Dstar Data,ContractNo:{}", info->QContractNo);
	//write_log(m_Sink, LL_INFO, "[ParserEsunny] ContractNo:{}",info->QContractNo);
    if(m_pBaseDataMgr == NULL) return;
    std::string strCode = std::string(info->QContractNo);
	//易盛行情合约格式: SHF|F|AO|2701 / ZCE|F|AP|610 (交易所|品种类型|品种|合约月)
	//框架代码惯例: CZCE大写(AP610), 其余小写(ao2701)
	std::string strContractCode;
	{
		auto ay = StrUtil::split(strCode, "|");
		if (ay.size() >= 4)
		{
			std::string prod = ay[2];
			if (ay[0] != "ZCE")
				std::transform(prod.begin(), prod.end(), prod.begin(), ::tolower);
			strContractCode = prod + ay[3];
		}
		else
		{
			//未知格式回退原解析(郑商所3位月)
			strContractCode = strCode.substr(6,2) + strCode.substr(9,3);
		}
	}

	//WTSContractInfo* contract = m_pBaseDataMgr->getContract(info->QContractNo);
	WTSContractInfo* contract = m_pBaseDataMgr->getContract(strContractCode.c_str());
	if (contract == NULL)
		return;
	WTSCommodityInfo* pCommInfo = contract->getCommInfo();

	//WTSTickData* tick = WTSTickData::create(info->QContractNo);
	WTSTickData* tick = WTSTickData::create(strContractCode.c_str());
	tick->setContractInfo(contract);

	WTSTickStruct& quote = tick->getTickStruct();
	strcpy(quote.exchg, pCommInfo->getExchg());

	
	uint32_t curDate, curTime;
	TimeUtils::getDateTime(curDate, curTime);

	//! 时间戳类型(格式 yyyy-MM-dd hh:nn:ss.xxx)
	auto vec = StrUtil::split(info->QDateTimeStamp, " ");
	StrUtil::replace(vec[0], "-", "");
	quote.action_date = strtoul(vec[0].c_str(), NULL, 10);
	quote.action_time = strToTime(vec[1].c_str());

	uint32_t hour = quote.action_time / 10000000;
	uint32_t curHour = curTime / 10000000;
	if (hour == 23 && curHour == 0)
	{
		//行情时间慢于系统时间
		quote.action_date = TimeUtils::getNextDate(curDate, -1);
	}
	else if (hour == 0 && curHour == 23)
	{
		//系统时间慢于行情时间
		quote.action_date = TimeUtils::getNextDate(curDate, 1);
	}

    if(m_uTradingDate == 0)
    {
	    //行情API无交易日接口(与CTP差异): 以自然日近似, 夜盘(>=20:00)启动归属下一自然日;
	    //周五夜盘->周六的偏差由交易日历在策略侧修正(权威交易日以交易通道TradeDate为准)
	    uint32_t curD = TimeUtils::getCurDate();
	    m_uTradingDate = (curTime / 10000000 >= 20) ? TimeUtils::getNextDate(curD, 1) : curD;
    }

	
	quote.price = info->QLastPrice;
	quote.open = info->QOpeningPrice;
	quote.high = info->QHighPrice;
	quote.low = info->QLowPrice;
	quote.total_volume = (uint32_t)(info->QTotalQty + 0.5);
	quote.trading_date = m_uTradingDate;
	if (info->QSettlePrice != 0.0) quote.settle_price = info->QSettlePrice;
	if (info->QTotalTurnOver != 0.0) quote.total_turnover = info->QTotalTurnOver;

	quote.open_interest = (uint32_t)(info->QPositionQty + 0.5);
	quote.upper_limit = info->QLimitUpPrice;
	quote.lower_limit = info->QLimitDownPrice;
	quote.pre_close = info->QPreClosingPrice;
	quote.pre_settle = info->QPreSettlePrice;
	quote.pre_interest = (uint32_t)(info->QPrePositionQty + 0.5);

	//委买价格
	quote.ask_prices[0] = info->QAskPrice1;
	quote.ask_prices[1] = info->QAskPrice2;
	quote.ask_prices[2] = info->QAskPrice3;
	quote.ask_prices[3] = info->QAskPrice4;
	quote.ask_prices[4] = info->QAskPrice5;

	quote.bid_prices[0] = info->QBidPrice1;
	quote.bid_prices[1] = info->QBidPrice2;
	quote.bid_prices[2] = info->QBidPrice3;
	quote.bid_prices[3] = info->QBidPrice4;
	quote.bid_prices[4] = info->QBidPrice5;

	//委卖量
	quote.ask_qty[0] = (uint32_t)(info->QAskQty1+0.5);
	quote.ask_qty[1] = (uint32_t)(info->QAskQty2 + 0.5);
	quote.ask_qty[2] = (uint32_t)(info->QAskQty3 + 0.5);
	quote.ask_qty[3] = (uint32_t)(info->QAskQty4 + 0.5);
	quote.ask_qty[4] = (uint32_t)(info->QAskQty5 + 0.5);

	//委买量
	quote.bid_qty[0] = (uint32_t)(info->QBidQty1 + 0.5);
	quote.bid_qty[1] = (uint32_t)(info->QBidQty2 + 0.5);
	quote.bid_qty[2] = (uint32_t)(info->QBidQty3 + 0.5);
	quote.bid_qty[3] = (uint32_t)(info->QBidQty4 + 0.5);
	quote.bid_qty[4] = (uint32_t)(info->QBidQty5 + 0.5);

	if (m_Sink)
		m_Sink->handleQuote(tick, 1);

	tick->release();
}

bool ParserEsunny::disconnect()
{
	if (m_pUserAPI)
	{
		m_pUserAPI->SetSpi(nullptr);
		m_funcDestroyer(m_pUserAPI);	//修复释放链: 原置空不Free导致API对象泄漏
		m_pUserAPI = nullptr;
	}
	m_bReady = false;
	return true;
}


//订阅合约的交易所映射(易盛行情格式: ZCE|F|AP|610 / SHF|F|ao|2701)
//CZCE->ZCE经实盘验证; 其余按易盛公开格式惯例(SHF/DCE/CFE/INE/GFE), 实盘验证中逐项确认
static std::string mapExchgForQuote(const std::string& exchg)
{
	if (exchg == "CZCE")  return "ZCE";
	if (exchg == "SHFE")  return "SHF";
	if (exchg == "DCE")   return "DCE";
	if (exchg == "CFFEX") return "CFE";
	if (exchg == "INE")   return "INE";
	if (exchg == "GFEX")  return "GFE";
	return "";
}

void ParserEsunny::DoSubscribeMD()
{
	std::unique_lock<std::mutex>lck(mtx);
	//超时防护: OnApiReady未触发时60s后退出, 避免线程永久挂起
	if (!cv.wait_for(lck, std::chrono::seconds(60), [this] {return m_bReady;}))
	{
		write_log(m_Sink, LL_ERROR, "[ParserEsunny] Subscribe aborted: OnApiReady not received in 60s.");
		return;
	}
	CodeSet codeFilter = m_filterSubs;
	if (codeFilter.empty())
	{//如果订阅礼包只空的,则取出全部合约列表
	    write_log(m_Sink, LL_INFO, "[ParserEsunny] Subscribe Contract is empty...");
		return;
	}
	if (m_pUserAPI && codeFilter.size() > 0)
	{      
		write_log(m_Sink, LL_INFO, "[ParserEsunny] Subscribe one by one.");
		auto vec = StrUtil::split(m_strCommodity, "|");
		for (auto it : codeFilter)
		{
			std::string strCode = "";
			std::string strExchange="";
			size_t nPos=it.find('.');
			if(nPos != std::string::npos)
			{
				strExchange=it.substr(0,nPos);
				strCode=it.substr(nPos+1);
			}
			//交易所映射(原硬编码仅CZCE; ZCE格式经实盘验证, 其余交易所格式待易盛确认后补充)
			std::string zceExch = mapExchgForQuote(strExchange);
			if (zceExch.empty())
			{
				write_log(m_Sink, LL_WARN, "[ParserEsunny] Exchange {} not supported yet, skip {}", strExchange, it);
				continue;
			}
			std::string subProduct = zceExch;
			//期货合约: ZCE|F|; 期权: ZCE|O|
			subProduct += (m_isFuture ? "|F|" : "|O|");

			std::string sProduct = strCode.substr(0, 2);
			std::string sCode = strCode.substr(2);
			// M2-B 修复(2026-12-08): commodity 匹配大小写归一 —— CZCE 框架代码大写(MA701),
			// INE/DCE 小写(ec2701), 配置键统一小写(ec|ma), 匹配前双方归一。
			std::string sProductLow = sProduct;
			std::transform(sProductLow.begin(), sProductLow.end(), sProductLow.begin(), ::tolower);
			if (!std::count(vec.begin(), vec.end(), sProductLow)) continue;
			//易盛合约代码全大写(AO2701/AP610), 框架SHFE/DCE/INE小写(ao2701)——订阅串统一大写化
			std::string sProductUp = sProduct;
			std::transform(sProductUp.begin(), sProductUp.end(), sProductUp.begin(), ::toupper);
			write_log(m_Sink, LL_INFO, "[ParserEsunny] Contract Code:{}",strCode);
            subProduct += sProductUp;
			subProduct += "|";
			subProduct += sCode;
			int ret = m_pUserAPI->Subscribe(subProduct.c_str());
			if (ret != 0)
			{
				if (m_Sink)
					m_Sink->handleParserLog(LL_ERROR, StrUtil::printf("[ParserEsunny]Esunny Market Subsribe Failed，ContractCode:%s,errCode:%d",subProduct.c_str(), ret).c_str());
			}
			else {
				if (m_Sink)
					m_Sink->handleParserLog(LL_INFO, StrUtil::printf("[ParserEsunny]Esunny Market Subscribe Success,ContractCode:%s", subProduct.c_str()).c_str());
			}

		}
	}

}

void ParserEsunny::subscribe(const CodeSet& vecSymbols)
{
	m_filterSubs = vecSymbols;
	//异步订阅: OnApiReady触发后DoSubscribeMD继续; 原join使subscribe阻塞失去异步意义
	std::thread thrd_(&ParserEsunny::DoSubscribeMD, this);
	thrd_.detach();
}

void ParserEsunny::unsubscribe(const CodeSet& vecSymbols)
{
	if (!m_pUserAPI) return;
	for (auto it : vecSymbols)
	{
		size_t nPos = it.find('.');
		if (nPos == std::string::npos) continue;
		std::string strExchange = it.substr(0, nPos);
		std::string strCode = it.substr(nPos + 1);
		std::string zceExch = mapExchgForQuote(strExchange);
		if (zceExch.empty())
		{
			write_log(m_Sink, LL_WARN, "[ParserEsunny] unsubscribe: exchange {} not supported yet, skip {}", strExchange, it);
			continue;
		}
		//合约代码组合成ZCE|F|AP|610格式(同DoSubscribeMD, 品种大写化)
		std::string subProduct = zceExch + (m_isFuture ? "|F|" : "|O|");
		std::string sProd = strCode.substr(0, 2);
		std::transform(sProd.begin(), sProd.end(), sProd.begin(), ::toupper);
		subProduct += sProd;
		subProduct += "|";
		subProduct += strCode.substr(2);
		int ret = m_pUserAPI->UnSubscribe(subProduct.c_str());
		if (ret != 0)
			m_Sink->handleParserLog(LL_ERROR, StrUtil::printf("[ParserEsunny] Market UnSubscribe Failed,ContractCode:%s,errCode:%d", subProduct.c_str(), ret).c_str());
	}
}

bool ParserEsunny::isConnected()
{
	//真实连接语义: API对象存在且OnApiReady已触发(原仅判空恒真)
	return m_pUserAPI != nullptr && m_bReady;
}

