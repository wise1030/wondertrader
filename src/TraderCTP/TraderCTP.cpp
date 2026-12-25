/*!
 * \file TraderCTP.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "TraderCTP.h"
#include "CtpMdRfqSession.h"
#include "CtpRfqRules.h"

#include "../Includes/WTSError.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/IBaseDataMgr.h"

#include "../Share/decimal.h"
#include "../Share/ModuleHelper.hpp"
#include "../Share/CodeHelper.hpp"
#include "../WTSTools/WTSLogger.h"

#include <boost/filesystem.hpp>
#include <algorithm>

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

namespace {
// 支持 VT_String（逗号/分号分隔）或 VT_Array 的字符串列表参数读取
std::vector<std::string> readListParam(WTSVariant* obj, const char* key)
{
	std::vector<std::string> out;
	if (obj == NULL || !obj->has(key))
		return out;
	WTSVariant* v = obj->get(key);
	if (v == NULL)
		return out;
	if (v->type() == WTSVariant::VT_String)
		return ctp_rfq::splitList(v->asCString());
	if (v->type() == WTSVariant::VT_Array)
	{
		for (uint32_t i = 0; i < v->size(); ++i)
		{
			WTSVariant* item = v->get(i);
			if (item == NULL || item->type() != WTSVariant::VT_String)
				continue;
			std::vector<std::string> parts = ctp_rfq::splitList(item->asCString());
			out.insert(out.end(), parts.begin(), parts.end());
		}
	}
	return out;
}
} // namespace

uint32_t strToTime(const char* strTime)
{
	std::string str;
	const char *pos = strTime;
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

extern "C"
{
	EXPORT_FLAG ITraderApi* createTrader()
	{
		TraderCTP *instance = new TraderCTP();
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

TraderCTP::TraderCTP()
	: m_pUserAPI(NULL)
	, m_mapPosition(NULL)
	, m_ayOrders(NULL)
	, m_ayTrades(NULL)
	, m_ayPosDetail(NULL)
	, m_wrapperState(WS_NOTLOGIN)
	, m_uLastQryTime(0)
	, m_iRequestID(0)
	, m_bQuickStart(false)
	, m_bInQuery(false)
	, m_bStopped(false)
	, m_lastQryTime(0)
{
}


TraderCTP::~TraderCTP()
{
	disconnect(); // 确保 worker/posQry 线程 join 后再析构成员 (防 joinable std::thread 析构 terminate)
	if (m_mdRfqSession)
	{
		m_mdRfqSession->stop();
		m_mdRfqSession.reset();
	}
}

bool TraderCTP::init(WTSVariant* params)
{
	auto fontItem = params->get("front");
	if (fontItem)
	{
		if (fontItem->type() == WTSVariant::VT_String)
		{
			m_strFront.push_back(fontItem->asCString());
		}
		else if (fontItem->type() == WTSVariant::VT_Array)
		{
			for (uint32_t i = 0; i < fontItem->size(); i++)
			{
				m_strFront.push_back(fontItem->get(i)->asCString());
			}
		}
	}
	m_strBroker = params->get("broker")->asCString();
	m_strUser = params->get("user")->asCString();
	m_strPass = params->get("pass")->asCString();

	m_strAppID = params->getCString("appid");
	m_strAuthCode = params->getCString("authcode");
	m_strFlowDir = params->getCString("flowdir");

	if (m_strFlowDir.empty())
		m_strFlowDir = "CTPTDFlow";

	m_strFlowDir = StrUtil::standardisePath(m_strFlowDir);

	std::string module = params->getCString("ctpmodule");
	if (module.empty())
		module = "thosttraderapi_se";

	m_strModule = getBinDir() + DLLHelper::wrap_module(module.c_str(), "");

	m_hInstCTP = DLLHelper::load_library(m_strModule.c_str());
#ifdef _WIN32
#	ifdef _WIN64
	const char* creatorName = "?CreateFtdcTraderApi@CThostFtdcTraderApi@@SAPEAV1@PEBD@Z";
#	else
	const char* creatorName = "?CreateFtdcTraderApi@CThostFtdcTraderApi@@SAPAV1@PBD@Z";
#	endif
#else
	const char* creatorName = "_ZN19CThostFtdcTraderApi19CreateFtdcTraderApiEPKc";
#endif
	m_funcCreator = (CTPCreator)DLLHelper::get_symbol(m_hInstCTP, creatorName);

	m_bQuickStart = params->getBoolean("quick");

	// v6.3: ForQuoteSysID 豁免交易所（默认 CFFEX；显式配置时整体替换，空字符串=不豁免任何交易所）
	if (params->has("rfq_omit_forquotesysid_exchanges"))
	{
		m_rfqOmitForQuoteSysIdExchg = ctp_rfq::toUpperSet(
			readListParam(params, "rfq_omit_forquotesysid_exchanges"));
	}

	// v6.3: MD 询价订阅专用会话（默认关闭；仅显式 md_rfq_enabled=true 时启用）
	m_mdRfqEnabled = params->getBoolean("md_rfq_enabled");
	m_mdRfqFronts = readListParam(params, "md_rfq_front");
	m_mdRfqModule = params->getCString("md_rfq_module");
	if (m_mdRfqModule.empty())
		m_mdRfqModule = "thostmduserapi_se";
	m_mdRfqExchanges = params->has("md_rfq_exchanges")
		? ctp_rfq::parseUpperList(params->getCString("md_rfq_exchanges"))
		: ctp_rfq::parseUpperList("DCE,CZCE");
	if (m_mdRfqExchanges.empty())
		m_mdRfqExchanges = ctp_rfq::parseUpperList("DCE,CZCE");
	m_mdRfqProducts = readListParam(params, "md_rfq_products");
	m_mdRfqInstruments = ctp_rfq::normalizeExplicitInstruments(readListParam(params, "md_rfq_instruments"));
	m_mdRfqOptionsOnly = params->getBoolean("md_rfq_options_only");
	m_mdRfqBatchSize = params->has("md_rfq_batch_size") ? (int)params->getInt32("md_rfq_batch_size") : 1000;
	m_mdRfqBatchIntervalMs = params->has("md_rfq_batch_interval_ms") ? (int)params->getInt32("md_rfq_batch_interval_ms") : 1000;
	m_mdRfqPeriodicSec = params->has("md_rfq_periodic_sec") ? (int)params->getInt32("md_rfq_periodic_sec") : 300;

	return true;
}

void TraderCTP::release()
{
	// 复核修正: release 与 disconnect 统一走同一幂等清理 (先停并 join 全部回调/查询线程, 再 Release API), 避免重复 Release 或漏 join m_thrdPosQry
	disconnect();
}

void TraderCTP::connect()
{
	// 重连复位停止标志并清旧查询队列, 防 m_bStopped=true 残留导致新 worker 立即退出/旧 lambda 复活
	m_bStopped.store(false, std::memory_order_release);
	m_bInQuery.store(false, std::memory_order_release);
	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery = QueryQue();
	}
	std::stringstream ss;
	ss << m_strFlowDir << "flows/" << m_strBroker << "/" << m_strUser << "/";
	boost::filesystem::create_directories(ss.str().c_str());
	m_pUserAPI = m_funcCreator(ss.str().c_str());
	m_pUserAPI->RegisterSpi(this);
	if (m_bQuickStart)
	{
		m_pUserAPI->SubscribePublicTopic(THOST_TERT_QUICK);			// 注册公有流
		m_pUserAPI->SubscribePrivateTopic(THOST_TERT_QUICK);		// 注册私有流
	}
	else
	{
		m_pUserAPI->SubscribePublicTopic(THOST_TERT_RESUME);		// 注册公有流
		m_pUserAPI->SubscribePrivateTopic(THOST_TERT_RESUME);		// 注册私有流
	}

	for (std::string front : m_strFront)
	{
		m_pUserAPI->RegisterFront((char*)front.c_str());
		if (m_sink)
			m_sink->handleTraderLog(LL_INFO, fmtutil::format("registerFront: {}", front).c_str());
	}

	if (m_pUserAPI)
	{
		m_pUserAPI->Init();
	}

	if (m_thrdWorker == NULL || !m_thrdWorker->joinable())
	{
		// 复核修正 (P0-1): worker 循环所有 m_queQuery 操作统一在 m_mtxQuery 内, 按值取出任务后锁外执行;
		// m_bInQuery 用原子, 执行完即复位并保留 m_lastQryTime 1s 节流, 防「查询悬挂无回调」导致 m_bInQuery 永真卡死整个队列与停机 join
		m_thrdWorker.reset(new StdThread([this](){
			while (!m_bStopped.load(std::memory_order_acquire))
			{
				CommonExecuter task;
				bool hasTask = false;
				{
					StdUniqueLock lock(m_mtxQuery);
					if (!m_queQuery.empty() && !m_bInQuery.load(std::memory_order_acquire))
					{
						uint64_t curTime = TimeUtils::getLocalTimeNow();
						if (curTime - m_lastQryTime >= 1000)
						{
							task = m_queQuery.front();
							m_queQuery.pop();
							m_bInQuery.store(true, std::memory_order_release);
							hasTask = true;
						}
					}
				}
				if (hasTask)
				{
					if (!m_bStopped.load(std::memory_order_acquire))
						task();
					m_bInQuery.store(false, std::memory_order_release);
					m_lastQryTime = TimeUtils::getLocalTimeNow();
				}
				else
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
			}
		}));
	}

	if (m_thrdPosQry == NULL || !m_thrdPosQry->joinable())
	{
		m_thrdPosQry.reset(new StdThread([this](){
			while (!m_bStopped.load(std::memory_order_acquire))
			{
				// 复核修正: 30s 死睡拆成 30 次 1s 可检查停止标志的短睡, 停机 join 延迟 <1s (原死睡 30s 且从不 join 导致 terminate/长卡)
				for (int i = 0; i < 30 && !m_bStopped.load(std::memory_order_acquire); ++i)
					std::this_thread::sleep_for(std::chrono::seconds(1));
				if (m_bStopped.load(std::memory_order_acquire)) break;
				if (m_wrapperState == WS_ALLREADY && m_pUserAPI != NULL)
					queryPositions();
			}
		}));
	}

	// v6.3: MD 询价订阅会话（默认关闭；初始化失败不影响 TD 交易链路）
	startMdRfqSession();
}

void TraderCTP::startMdRfqSession()
{
	if (!m_mdRfqEnabled || m_mdRfqSession != NULL)
		return;

	CtpMdRfqSessionConfig cfg;
	cfg.fronts = m_mdRfqFronts;
	cfg.broker = m_strBroker;
	cfg.user = m_strUser;
	cfg.pass = m_strPass;
	// 独立 .con 流目录，避免与 ParserCTP 的 CTPMDFlow 流文件冲突
	cfg.flowDir = StrUtil::standardisePath(m_strFlowDir + "md_rfq/");
	cfg.binDir = getBinDir();
	cfg.module = m_mdRfqModule;
	cfg.exchanges = m_mdRfqExchanges;
	cfg.products = m_mdRfqProducts;
	cfg.explicitInstruments = m_mdRfqInstruments;
	cfg.optionsOnly = m_mdRfqOptionsOnly;
	cfg.batchSize = m_mdRfqBatchSize;
	cfg.batchIntervalMs = m_mdRfqBatchIntervalMs;
	cfg.periodicResubscribeSec = m_mdRfqPeriodicSec;

	cfg.listContracts = [this](const std::string& exchg, uint32_t tradingDay) {
		std::vector<CtpMdRfqInstrument> out;
		if (m_bdMgr == NULL)
			return out;
		WTSArray* ay = m_bdMgr->getContracts(exchg.c_str(), tradingDay);
		if (ay != NULL)
		{
			WTSArray::Iterator it = ay->begin();
			for (; it != ay->end(); ++it)
			{
				WTSContractInfo* c = STATIC_CONVERT(*it, WTSContractInfo*);
				if (c == NULL)
					continue;
				CtpMdRfqInstrument item;
				item.nativeCode = c->getCode();
				item.exchg = c->getExchg();
				item.product = c->getProduct();
				item.isOption = (c->getCommInfo() != NULL && c->getCommInfo()->isOption());
				out.push_back(std::move(item));
			}
			ay->release();
		}
		return out;
	};
	cfg.onRfq = [this](const std::string& exchg, const std::string& instId,
		const std::string& sysId, const std::string& tradingDay) {
		emitRfqInfo(exchg.c_str(), instId.c_str(), sysId.c_str(), tradingDay.c_str(), "MD-RFQ");
	};
	cfg.log = [this](WTSLogLevel ll, const std::string& msg) {
		write_log(m_sink, ll, "{}", msg);
	};

	std::unique_ptr<CtpMdRfqSession> session(new CtpMdRfqSession(cfg));
	if (session->init())
	{
		session->start();
		m_mdRfqSession = std::move(session);
		write_log(m_sink, LL_INFO, "[TraderCTP] MD RFQ subscription session started (fronts={}, exchanges={})",
			cfg.fronts.size(), cfg.exchanges.size());
	}
	else
	{
		session->stop();
		write_log(m_sink, LL_WARN, "[TraderCTP] MD RFQ session init failed — TD trading path unaffected");
	}
}

void TraderCTP::disconnect()
{
	StdUniqueLock lifeLock(m_lifecycleMtx);
	// 复核修正 (P0-1):
	// 1) 第一时间原子置 m_bStopped=true, 不再靠 push release lambda 进限流查询队列来置停止标志 (查询悬挂时 lambda 永不执行导致 join 永久挂死);
	// 2) m_queQuery 清空与 pop 全部在 m_mtxQuery 保护下;
	// 3) 先 join 完 m_thrdWorker 与 m_thrdPosQry 再 Release m_pUserAPI, 杜绝 worker 在 m_pUserAPI->ReqQry 途中 API 被释放的 UAF;
	// 4) 重复 disconnect/release 幂等安全 (m_pUserAPI 已置 NULL、线程已 reset)。
	m_bStopped.store(true, std::memory_order_release);
	m_bInQuery.store(false, std::memory_order_release);

	if (m_mdRfqSession)
	{
		m_mdRfqSession->stop();
		m_mdRfqSession.reset();
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery = QueryQue();
	}

	bool onSelfWorker = false;
	const std::thread::id curId = std::this_thread::get_id();
	if (m_thrdWorker)
	{
		if (m_thrdWorker->joinable() && m_thrdWorker->get_id() == curId)
			onSelfWorker = true;
		else
		{
			if (m_thrdWorker->joinable())
				m_thrdWorker->join();
			m_thrdWorker.reset();
		}
	}
	if (m_thrdPosQry)
	{
		if (m_thrdPosQry->joinable() && m_thrdPosQry->get_id() == curId)
			onSelfWorker = true;
		else
		{
			if (m_thrdPosQry->joinable())
				m_thrdPosQry->join();
			m_thrdPosQry.reset();
		}
	}

	if (onSelfWorker)
	{
		// 极端防御: 在 worker 自身线程内调 disconnect 时不销毁 API 本体, 让 worker 栈返回后自行退出, 留待外部线程再次 disconnect 收尾
		fprintf(stderr, "[TraderCTP] disconnect called on internal worker thread; defer API Release to external thread\n");
		return;
	}

	if (m_pUserAPI)
	{
		m_pUserAPI->RegisterSpi(NULL);
		m_pUserAPI->Release();
		m_pUserAPI = NULL;
	}
	m_wrapperState = WS_NOTLOGIN;

	if (m_ayOrders)
		m_ayOrders->clear();

	if (m_ayPosDetail)
		m_ayPosDetail->clear();

	if (m_mapPosition)
		m_mapPosition->clear();

	if (m_ayTrades)
		m_ayTrades->clear();
}

bool TraderCTP::makeEntrustID(char* buffer, int length)
{
	if (buffer == NULL || length == 0)
		return false;

	try
	{
		memset(buffer, 0, length);
		uint32_t orderref = m_orderRef.fetch_add(1) + 1;
		fmt::format_to(buffer, "{:06d}#{:010d}#{:06d}", m_frontID, (uint32_t)m_sessionID, orderref);
		return true;
	}
	catch (...)
	{

	}

	return false;
}

void TraderCTP::registerSpi(ITraderSpi *listener)
{
	m_sink = listener;
	if (m_sink)
	{
		m_bdMgr = listener->getBaseDataMgr();
	}
}

uint32_t TraderCTP::genRequestID()
{
	return m_iRequestID.fetch_add(1) + 1;
}

int TraderCTP::login(const char* user, const char* pass, const char* productInfo)
{
	m_strUser = user;
	m_strPass = pass;
	m_strProdInfo = productInfo;

	if (m_pUserAPI == NULL)
	{
		return -1;
	}

	m_wrapperState = WS_LOGINING;
	authenticate();

	return 0;
}

int TraderCTP::doLogin()
{
	CThostFtdcReqUserLoginField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.UserID, sizeof(req.UserID), m_strUser.c_str());
	wt_strncpy_s(req.Password, sizeof(req.Password), m_strPass.c_str());
	wt_strncpy_s(req.UserProductInfo, sizeof(req.UserProductInfo), m_strProdInfo.c_str());
	int iResult = m_pUserAPI->ReqUserLogin(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Sending login request failed: {}", iResult);
	}

	return 0;
}

int TraderCTP::logout()
{
	if (m_pUserAPI == NULL)
	{
		return -1;
	}

	CThostFtdcUserLogoutField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.UserID, sizeof(req.UserID), m_strUser.c_str());
	int iResult = m_pUserAPI->ReqUserLogout(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Sending logout request failed: {}", iResult);
	}

	return 0;
}

int TraderCTP::orderInsert(WTSEntrust* entrust)
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Trading channel not ready");
		return -1;
	}

	CThostFtdcInputOrderField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

	wt_strcpy(req.InstrumentID, entrust->getCode());
	wt_strcpy(req.ExchangeID, entrust->getExchg());

	if (strlen(entrust->getUserTag()) == 0)
	{
		///报单引用
		fmt::format_to(req.OrderRef, "{}", m_orderRef.fetch_add(0));
	}
	else
	{
		uint32_t fid, sid, orderref;
		extractEntrustID(entrust->getEntrustID(), fid, sid, orderref);
		///报单引用
		fmt::format_to(req.OrderRef, "{}", orderref);
	}

	if (strlen(entrust->getUserTag()) > 0)
	{
		m_eidCache.put(entrust->getEntrustID(), entrust->getUserTag(), 0, [this](const char* message) {
			write_log(m_sink, LL_WARN, message);
		});
	}

	///报单价格条件: 限价
	req.OrderPriceType = wrapPriceType(entrust->getPriceType(), strcmp(entrust->getExchg(), "CFFEX") == 0);
	///买卖方向: 
	req.Direction = wrapDirectionType(entrust->getDirection(), entrust->getOffsetType());
	///组合开平标志: 开仓
	req.CombOffsetFlag[0] = wrapOffsetType(entrust->getOffsetType());
	///组合投机套保标志
	req.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
	///价格
	req.LimitPrice = entrust->getPrice();
	///数量: 1
	req.VolumeTotalOriginal = (int)entrust->getVolume();

	if(entrust->getOrderFlag() == WOF_NOR)
	{
		req.TimeCondition = THOST_FTDC_TC_GFD;
		req.VolumeCondition = THOST_FTDC_VC_AV;
	}
	else if (entrust->getOrderFlag() == WOF_FAK)
	{
		req.TimeCondition = THOST_FTDC_TC_IOC;
		req.VolumeCondition = THOST_FTDC_VC_AV;
	}
	else if (entrust->getOrderFlag() == WOF_FOK)
	{
		req.TimeCondition = THOST_FTDC_TC_IOC;
		req.VolumeCondition = THOST_FTDC_VC_CV;
	}
	//req.MinVolume = 1;
	
	///触发条件: 立即
	req.ContingentCondition = THOST_FTDC_CC_Immediately;
	///强平原因: 非强平
	req.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
	///自动挂起标志: 否
	req.IsAutoSuspend = 0;
	///用户强评标志: 否
	req.UserForceClose = 0;

	int iResult = m_pUserAPI->ReqOrderInsert(&req, genRequestID());
	if (iResult != 0)
	{
		// F2: ReqOrderInsert 非 0 (如 -2 流控未发出) 必须如实返回负值, 否则 TraderAdapter 误判已发出产生永不回报的幽灵单与永不回滚账
		write_log(m_sink, LL_ERROR, "[TraderCTP] Order inserting failed: {}", iResult);
		return (iResult < 0) ? iResult : -1;
	}

	return 0;
}

int TraderCTP::orderAction(WTSEntrustAction* action)
{
	if (m_wrapperState != WS_ALLREADY)
		return -1;

	uint32_t frontid, sessionid, orderref;
	if (!extractEntrustID(action->getEntrustID(), frontid, sessionid, orderref))
		return -1;

	CThostFtdcInputOrderActionField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

	///报单引用
	fmt::format_to(req.OrderRef, "{}", orderref);
	///请求编号
	///前置编号
	req.FrontID = frontid;
	///会话编号
	req.SessionID = sessionid;
	///操作标志
	req.ActionFlag = wrapActionFlag(action->getActionFlag());
	///合约代码
	wt_strcpy(req.InstrumentID, action->getCode());

	wt_strcpy(req.OrderSysID, action->getOrderID());
	wt_strcpy(req.ExchangeID, action->getExchg());

	int iResult = m_pUserAPI->ReqOrderAction(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Sending cancel request failed: {}", iResult);
	}

	return 0;
}

int TraderCTP::quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust)
{
	return quoteInsertImpl(bidEntrust, askEntrust, nullptr);
}

int TraderCTP::quoteInsertRfq(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId)
{
	// P3/v6.3: rfqId 关联令牌必须合法（<=20 字符，与 ForQuoteSysID 域宽一致）；是否写入 wire 由交易所规则决定
	if (rfqId == NULL || rfqId[0] == '\0' || strnlen(rfqId, sizeof(CThostFtdcInputQuoteField::ForQuoteSysID)) >= sizeof(CThostFtdcInputQuoteField::ForQuoteSysID))
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] RFQ quote rejected: empty or oversized ForQuoteSysID");
		return -1;
	}
	return quoteInsertImpl(bidEntrust, askEntrust, rfqId);
}

int TraderCTP::quoteInsertImpl(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId)
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Trading channel not ready");
		return -1;
	}
	if (bidEntrust == NULL || askEntrust == NULL)
		return -1;

	// P2: 本地边界校验，拒绝非法价量与买卖倒挂，避免无效请求占用 QuoteRef/柜台流控
	if (!(bidEntrust->getPrice() > 0) || !(askEntrust->getPrice() > 0)
		|| !(bidEntrust->getPrice() < askEntrust->getPrice())
		|| !(bidEntrust->getVolume() >= 1) || !(askEntrust->getVolume() >= 1)
		|| bidEntrust->getVolume() > 100000000 || askEntrust->getVolume() > 100000000)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Quote rejected: invalid price/qty bid={}x{} ask={}x{}",
			bidEntrust->getPrice(), bidEntrust->getVolume(), askEntrust->getPrice(), askEntrust->getVolume());
		return -1;
	}

	CThostFtdcInputQuoteField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

	// The paired-quote caller passes a WT stdCode. Normalize through base data,
	// falling back to CodeHelper extraction on a miss.
	const char* rawCode = bidEntrust->getCode();
	std::string nativeCode(rawCode);
	std::string nativeExchg = bidEntrust->getExchg();
	WTSContractInfo* quoteCt = m_bdMgr ? m_bdMgr->getContract(rawCode, bidEntrust->getExchg()) : NULL;
	if (quoteCt != NULL)
	{
		nativeCode = quoteCt->getCode();
		nativeExchg = quoteCt->getExchg();
	}
	else
	{
		CodeHelper::CodeInfo ci = CodeHelper::extractStdCode(rawCode, NULL);
		if (strlen(ci._code) > 0)
		{
			nativeCode = ci._code;
			nativeExchg = ci._exchg;
		}
	}
	if (quoteCt == NULL)
		quoteCt = bidEntrust->getContractInfo();
	if (quoteCt == NULL)
		return -1;
	if (nativeExchg.empty() && quoteCt->getExchg() != NULL)
		nativeExchg = quoteCt->getExchg();

	// v6.3 (CTP 指南 p.45): DCE/CZCE 应填 ForQuoteSysID；CFFEX 不填（按询价后时间窗内是否对该合约报价认定）。
	// rfqId 作为内部关联令牌仍需非空，但在豁免交易所不写入 req.ForQuoteSysID，也不记入回声比对 state.rfqId。
	const bool isRfqCall = (rfqId != NULL && rfqId[0] != '\0');
	const std::string wireSysId = isRfqCall
		? ctp_rfq::wireForQuoteSysId(nativeExchg, rfqId, m_rfqOmitForQuoteSysIdExchg,
			sizeof(CThostFtdcInputQuoteField::ForQuoteSysID))
		: std::string();
	const bool fillForQuoteSysId = !wireSysId.empty();
	if (isRfqCall && !fillForQuoteSysId)
	{
		write_log(m_sink, LL_INFO,
			"[TraderCTP] RFQ exchange {} omits ForQuoteSysID on wire (internal rfqId={})",
			nativeExchg, rfqId);
	}

	wt_strcpy(req.InstrumentID, nativeCode.c_str());
	wt_strcpy(req.ExchangeID, nativeExchg.c_str());

	uint32_t frontID = 0, sessionID = 0, quoteRef = 0;
	if (!extractEntrustID(bidEntrust->getEntrustID(), frontID, sessionID, quoteRef)
		|| strlen(bidEntrust->getUserTag()) == 0 || strlen(askEntrust->getUserTag()) == 0)
	{
		// No fetch_add(0) fallback: an unowned quote would break attribution.
		write_log(m_sink, LL_ERROR, "[TraderCTP] Quote rejected: invalid entrust id or user tag");
		return -1;
	}

	// QuoteRef was already consumed by makeEntrustID. Reserve two UNIQUE child
	// refs from the same atomic sequence; they need not be QuoteRef+1/+2.
	const uint32_t base = m_orderRef.fetch_add(2);
	const uint32_t bidRef = base + 1;
	const uint32_t askRef = base + 2;
	fmt::format_to(req.QuoteRef, "{}", quoteRef);
	fmt::format_to(req.BidOrderRef, "{}", bidRef);
	fmt::format_to(req.AskOrderRef, "{}", askRef);

	req.BidPrice = bidEntrust->getPrice();
	req.BidVolume = (int)bidEntrust->getVolume();
	req.BidOffsetFlag = wrapOffsetType(bidEntrust->getOffsetType());
	req.BidHedgeFlag = THOST_FTDC_HF_Speculation;
	req.AskPrice = askEntrust->getPrice();
	req.AskVolume = (int)askEntrust->getVolume();
	req.AskOffsetFlag = wrapOffsetType(askEntrust->getOffsetType());
	req.AskHedgeFlag = THOST_FTDC_HF_Speculation;
	if (fillForQuoteSysId)
		wt_strncpy_s(req.ForQuoteSysID, sizeof(req.ForQuoteSysID), wireSysId.c_str());	// P3/v6.3: 询价回应标识（按交易所规则填写）

	QuoteState state;
	state.quoteRef = quoteRef;
	state.frontID = frontID;
	state.sessionID = sessionID;
	state.bidRef = bidRef;
	state.askRef = askRef;
	char keyBuffer[64] = { 0 };
	generateEntrustID(keyBuffer, frontID, sessionID, quoteRef);
	state.key = keyBuffer;
	state.bid.contract = quoteCt;
	state.bid.direction = bidEntrust->getDirection();
	state.bid.offset = bidEntrust->getOffsetType();
	state.bid.price = bidEntrust->getPrice();
	state.bid.qty = bidEntrust->getVolume();
	state.bid.userTag = bidEntrust->getUserTag();
	if (fillForQuoteSysId)
		state.rfqId = wireSysId;	// P4.1: 仅当 wire 实际发送 ForQuoteSysID 时记录用于回声核验
	state.ask.contract = quoteCt;
	state.ask.direction = askEntrust->getDirection();
	state.ask.offset = askEntrust->getOffsetType();
	state.ask.price = askEntrust->getPrice();
	state.ask.qty = askEntrust->getVolume();
	state.ask.userTag = askEntrust->getUserTag();

	{
		std::lock_guard<std::mutex> lock(m_mtxQuote);
		if (m_quoteStates.find(state.key) != m_quoteStates.end())
			return -1;
		m_quoteStates[state.key] = state;
		m_quoteRefs[quoteRef].push_back(state.key);
	}

	// Full child entrust ids are useful when the broker echoes a real session.
	// A 0/0 child never consults this persistent key; it uses the unique-ref
	// private map above to avoid cross-session misattribution.
	char childKey[64] = { 0 };
	generateEntrustID(childKey, frontID, sessionID, bidRef);
	m_eidCache.put(childKey, state.bid.userTag.c_str(), 0, [this](const char* message) {
		write_log(m_sink, LL_WARN, message);
	});
	generateEntrustID(childKey, frontID, sessionID, askRef);
	m_eidCache.put(childKey, state.ask.userTag.c_str(), 0, [this](const char* message) {
		write_log(m_sink, LL_WARN, message);
	});
	m_eidCache.put(state.key.c_str(), state.bid.userTag.c_str(), 0, [this](const char* message) {
		write_log(m_sink, LL_WARN, message);
	});

	const int iResult = m_pUserAPI->ReqQuoteInsert(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Quote inserting failed: {}", iResult);
		eraseQuoteState(state.key, quoteRef, bidRef, askRef);
		return -1;
	}
	return 0;
}

int TraderCTP::quoteAction(WTSEntrustAction* action)
{
	if (m_wrapperState != WS_ALLREADY)
		return -1;

	uint32_t frontid, sessionid, orderref;
	if (!extractEntrustID(action->getEntrustID(), frontid, sessionid, orderref))
		return -1;

	CThostFtdcInputQuoteActionField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

	fmt::format_to(req.QuoteRef, "{}", orderref);
	req.FrontID = frontid;
	req.SessionID = sessionid;
	req.ActionFlag = wrapActionFlag(action->getActionFlag());
	wt_strcpy(req.InstrumentID, action->getCode());
	wt_strcpy(req.ExchangeID, action->getExchg());

	// QuoteSysID is optional for CTP cancellation. The Adapter never sees it;
	// resolve it from the plugin-private pair state when already reported.
	{
		std::lock_guard<std::mutex> lock(m_mtxQuote);
		if (QuoteState* state = findQuoteState(frontid, sessionid, orderref))
		{
			state->cancelRejectNotified = false;	// P2: 新一次物理撤单尝试，重置拒单去重
			if (!state->quoteSysID.empty())
				wt_strcpy(req.QuoteSysID, state->quoteSysID.c_str());
			if (state->bid.contract != NULL)
			{
				wt_strcpy(req.InstrumentID, state->bid.contract->getCode());
				wt_strcpy(req.ExchangeID, state->bid.contract->getExchg());
			}
		}
	}
	// Unknown pair: QuoteRef+Front+Session remain sufficient. Never fill a
	// caller-supplied child OrderSysID as if it were a QuoteSysID.

	int iResult = m_pUserAPI->ReqQuoteAction(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP] Sending quote cancel request failed: {}", iResult);
		return -1;
	}

	return 0;
}

int TraderCTP::queryAccount()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery.push([this]() {
			CThostFtdcQryTradingAccountField req;
			memset(&req, 0, sizeof(req));
			wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
			wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());
			m_pUserAPI->ReqQryTradingAccount(&req, genRequestID());
		});
	}

	//triggerQuery();

	return 0;
}

int TraderCTP::queryPositions()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery.push([this]() {
			CThostFtdcQryInvestorPositionField req;
			memset(&req, 0, sizeof(req));
			wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
			wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());
			m_pUserAPI->ReqQryInvestorPosition(&req, genRequestID());
		});
	}

	//triggerQuery();

	return 0;
}

int TraderCTP::queryOrders()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery.push([this]() {
			CThostFtdcQryOrderField req;
			memset(&req, 0, sizeof(req));
			wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
			wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

			m_pUserAPI->ReqQryOrder(&req, genRequestID());
		});

		//triggerQuery();
	}

	return 0;
}

int TraderCTP::queryTrades()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery.push([this]() {
			CThostFtdcQryTradeField req;
			memset(&req, 0, sizeof(req));
			wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
			wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

			m_pUserAPI->ReqQryTrade(&req, genRequestID());
		});
	}

	//triggerQuery();

	return 0;
}

int TraderCTP::querySettlement(uint32_t uDate)
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_ALLREADY)
	{
		return -1;
	}

	m_strSettleInfo.clear();
	StdUniqueLock lock(m_mtxQuery);
	m_queQuery.push([this, uDate]() {
		CThostFtdcQrySettlementInfoField req;
		memset(&req, 0, sizeof(req));
		wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
		wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());
		fmt::format_to(req.TradingDay, "{}", uDate);

		m_pUserAPI->ReqQrySettlementInfo(&req, genRequestID());
	});

	//triggerQuery();

	return 0;
}

void TraderCTP::OnFrontConnected()
{
	if (m_sink)
		m_sink->handleEvent(WTE_Connect, 0);
}

void TraderCTP::OnFrontDisconnected(int nReason)
{
	m_wrapperState = WS_NOTLOGIN;
	if (m_sink)
		m_sink->handleEvent(WTE_Close, nReason);
}

void TraderCTP::OnHeartBeatWarning(int nTimeLapse)
{
	write_log(m_sink, LL_DEBUG, "[TraderCTP][{}-{}] Heartbeating...", m_strBroker.c_str(), m_strUser.c_str());
}

void TraderCTP::OnRspAuthenticate(CThostFtdcRspAuthenticateField *pRspAuthenticateField, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (!IsErrorRspInfo(pRspInfo))
	{
		doLogin();
	}
	else
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP][{}-{}] Authentiation failed: [ErrorID={}] {}", m_strBroker.c_str(), m_strUser.c_str(), pRspInfo->ErrorID, pRspInfo->ErrorMsg);
		m_wrapperState = WS_LOGINFAILED;

		if (m_sink)
			m_sink->onLoginResult(false, pRspInfo->ErrorMsg, 0);
	}

}

void TraderCTP::OnRspUserLogin(CThostFtdcRspUserLoginField *pRspUserLogin, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (!IsErrorRspInfo(pRspInfo))
	{
		m_wrapperState = WS_LOGINED;

		// 保存会话参数
		m_frontID = pRspUserLogin->FrontID;
		m_sessionID = pRspUserLogin->SessionID;
		m_orderRef = atoi(pRspUserLogin->MaxOrderRef);
		///获取当前交易日
		const uint32_t loginDate = atoi(m_pUserAPI->GetTradingDay());
		// Same-day reconnect/restart keeps quote mappings for late callbacks.
		// A new trading day cannot receive yesterday's broker callbacks.
		if (m_lDate != 0 && m_lDate != loginDate)
			clearQuoteStates();
		m_lDate = loginDate;

		write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Login succeed, AppID: {}, Sessionid: {}, login time: {}...",
			m_strBroker.c_str(), m_strUser.c_str(), m_strAppID.c_str(), m_sessionID, pRspUserLogin->LoginTime);

		{
			//初始化委托单缓存器
			std::stringstream ss;
			ss << m_strFlowDir << "local/" << m_strBroker << "/";
			std::string path = StrUtil::standardisePath(ss.str());
			if (!StdFile::exists(path.c_str()))
				boost::filesystem::create_directories(path.c_str());
			ss << m_strUser << "_eid.sc";
			m_eidCache.init(ss.str().c_str(), m_lDate, [this](const char* message) {
				write_log(m_sink, LL_WARN, message);
			});
		}

		{
			//初始化订单标记缓存器
			std::stringstream ss;
			ss << m_strFlowDir << "local/" << m_strBroker << "/";
			std::string path = StrUtil::standardisePath(ss.str());
			if (!StdFile::exists(path.c_str()))
				boost::filesystem::create_directories(path.c_str());
			ss << m_strUser << "_oid.sc";
			m_oidCache.init(ss.str().c_str(), m_lDate, [this](const char* message) {
				write_log(m_sink, LL_WARN, message);
			});
		}

		write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Login succeed, trading date: {}...", m_strBroker.c_str(), m_strUser.c_str(), m_lDate);

		write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Querying confirming state of settlement data...", m_strBroker.c_str(), m_strUser.c_str());
		queryConfirm();
	}
	else
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP][{}-{}] Login failed: [ErrorID={}] {}", m_strBroker.c_str(), m_strUser.c_str(), pRspInfo->ErrorID, pRspInfo->ErrorMsg);
		m_wrapperState = WS_LOGINFAILED;

		if (m_sink)
			m_sink->onLoginResult(false, pRspInfo->ErrorMsg, 0);
	}
}

void TraderCTP::OnRspUserLogout(CThostFtdcUserLogoutField *pUserLogout, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	m_wrapperState = WS_NOTLOGIN;
	if (m_sink)
		m_sink->handleEvent(WTE_Logout, 0);
}

void TraderCTP::OnRspQrySettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField *pSettlementInfoConfirm, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (!IsErrorRspInfo(pRspInfo))
	{
		if (pSettlementInfoConfirm != NULL)
		{
			uint32_t uConfirmDate = strtoul(pSettlementInfoConfirm->ConfirmDate, NULL, 10);
			if (uConfirmDate >= m_lDate)
			{
				m_wrapperState = WS_CONFIRMED;

				write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Trading channel initialized...", m_strBroker.c_str(), m_strUser.c_str());
				m_wrapperState = WS_ALLREADY;
				if (m_sink)
					m_sink->onLoginResult(true, "", m_lDate);
			}
			else
			{
				m_wrapperState = WS_CONFIRM_QRYED;

				write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Confirming settlement data...", m_strBroker.c_str(), m_strUser.c_str());
				confirm();
			}
		}
		else
		{
			m_wrapperState = WS_CONFIRM_QRYED;
			confirm();
		}
	}

}

void TraderCTP::OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField *pSettlementInfoConfirm, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (!IsErrorRspInfo(pRspInfo) && pSettlementInfoConfirm != NULL)
	{
		if (m_wrapperState == WS_CONFIRM_QRYED)
		{
			m_wrapperState = WS_CONFIRMED;

			write_log(m_sink, LL_INFO, "[TraderCTP][{}-{}] Trading channel initialized...", m_strBroker.c_str(), m_strUser.c_str());
			m_wrapperState = WS_ALLREADY;
			if (m_sink)
				m_sink->onLoginResult(true, "", m_lDate);
		}
	}
}

void TraderCTP::OnRspOrderInsert(CThostFtdcInputOrderField *pInputOrder, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	// PROBE 2026-12-08 REMOVED (2026-12-09): the field-15 root cause was
	// diagnosed and fixed — futures markup quotes were misrouted into the
	// CTP combined-quote API (ReqQuoteInsert) by the futures OQM's paired
	// default; fixed via orderManager.future config + gateway send-time
	// routing + OQM rewire (commits d4559894/d612c4ce/e732f67d).
	WTSEntrust* entrust = makeEntrust(pInputOrder);
	if (entrust)
	{
		WTSError *err = makeError(pRspInfo, WEC_ORDERINSERT);
		//g_orderMgr.onRspEntrust(entrust, err);
		if (m_sink)
			m_sink->onRspEntrust(entrust, err);
		entrust->release();
		err->release();
	}
	else if(IsErrorRspInfo(pRspInfo))
	{
		// F2: makeEntrust 失败 (如回显 ExchangeID 空导致精确查合约失败) 时也要经 onRspEntrust 下发 on_entrust(false),
		// 不再丢进 onTraderError(WEC_ORDERINSERT) 被适配器忽略产生幽灵在途单
		WTSEntrust* fallback = NULL;
		if (pInputOrder)
		{
			const char* exchg_use = pInputOrder->ExchangeID;
			WTSContractInfo* ct = (m_bdMgr && exchg_use && *exchg_use) ? m_bdMgr->getContract(pInputOrder->InstrumentID, exchg_use) : nullptr;
			if (!ct && m_bdMgr)
				ct = m_bdMgr->getContract(pInputOrder->InstrumentID, "");
			if (ct) exchg_use = ct->getExchg();

			char eid[64] = { 0 };
			generateEntrustID(eid, m_frontID, m_sessionID, atoi(pInputOrder->OrderRef));
			const char* usertag = m_eidCache.get(eid);
			if (usertag && strlen(usertag) > 0)
			{
				fallback = WTSEntrust::create(pInputOrder->InstrumentID, pInputOrder->VolumeTotalOriginal, pInputOrder->LimitPrice, exchg_use);
				if (fallback)
				{
					fallback->setContractInfo(ct);
					// 复核修正 (P1-6a): fallback 必须设置真实方向/开平/价格类型, 否则默认 WDT_LONG+WOT_OPEN 让平仓拒单不走 releaseCloseAvail 导致平仓预冻结永久泄漏
					fallback->setDirection(wrapDirectionType(pInputOrder->Direction, pInputOrder->CombOffsetFlag[0]));
					fallback->setOffsetType(wrapOffsetType(pInputOrder->CombOffsetFlag[0]));
					fallback->setPriceType(wrapPriceType(pInputOrder->OrderPriceType));
					fallback->setEntrustID(eid);
					fallback->setUserTag(usertag);
				}
			}
			// usertag 为空 (如跨 session cache miss) 时 fallback 保持 NULL -> 走下方 onTraderError 保底, 不再静默丢弃原基线路径 (P1-6b)
		}
		WTSError *err = makeError(pRspInfo, WEC_ORDERINSERT);
		if (m_sink && fallback)
			m_sink->onRspEntrust(fallback, err);
		else if (m_sink)
			m_sink->onTraderError(err);
		if (fallback)
			fallback->release();
		if (err)
			err->release();
	}
}

void TraderCTP::OnRspOrderAction(CThostFtdcInputOrderActionField *pInputOrderAction, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (IsErrorRspInfo(pRspInfo))
	{
		// PROBE 2026-12-09 REMOVED (diagnosis complete): the field-15 rejects
		// were futures inserts misrouted into the quote API (see the
		// OnRspOrderInsert removal note).

		// 阶段0（2026-12-20）：网关自打日志 —— 原始码/文本/单号只落网关日志，
		// 不再依赖适配器打印（后续收窄上送内容后仍可排障）。
		write_log(m_sink, LL_ERROR, "[TraderCTP] Cancel rejected: ErrorID={}, msg={}, instrument={}, exchange={}, front={}, session={}, orderref={}, ordersysid={}",
			pRspInfo->ErrorID, pRspInfo->ErrorMsg,
			pInputOrderAction != NULL ? pInputOrderAction->InstrumentID : "",
			pInputOrderAction != NULL ? pInputOrderAction->ExchangeID : "",
			pInputOrderAction != NULL ? (int)pInputOrderAction->FrontID : 0,
			pInputOrderAction != NULL ? (int)pInputOrderAction->SessionID : 0,
			pInputOrderAction != NULL ? pInputOrderAction->OrderRef : "",
			pInputOrderAction != NULL ? pInputOrderAction->OrderSysID : "");

		// 阶段4（2026-12-20）：撤单被拒统一走 onTraderError(WEC_ORDERCANCEL, action)；
		// 原始细节只留上面的网关日志，适配器不解析柜台错误文本。
		WTSEntrustAction* action = pInputOrderAction != NULL ? makeAction(pInputOrderAction) : NULL;
		if (action != NULL)
		{
			reportCancelReject(action, pRspInfo->ErrorID, pRspInfo->ErrorMsg, "OnRspOrderAction");
			action->release();
		}
		else
		{
			write_log(m_sink, LL_ERROR, "[TraderCTP] Cancel rejected without action payload: ErrorID={}, msg={}",
				pRspInfo->ErrorID, pRspInfo->ErrorMsg);
		}
	}
}

void TraderCTP::OnErrRtnOrderAction(CThostFtdcOrderActionField *pOrderAction, CThostFtdcRspInfoField *pRspInfo)
{
	if (!IsErrorRspInfo(pRspInfo))
		return;

	// 网关自打日志：异步通道的原始码/文本/柜台单号只落网关日志
	write_log(m_sink, LL_ERROR, "[TraderCTP] Cancel rejected (async): ErrorID={}, msg={}, instrument={}, exchange={}, front={}, session={}, orderref={}, ordersysid={}",
		pRspInfo->ErrorID, pRspInfo->ErrorMsg,
		pOrderAction != NULL ? pOrderAction->InstrumentID : "",
		pOrderAction != NULL ? pOrderAction->ExchangeID : "",
		pOrderAction != NULL ? (int)pOrderAction->FrontID : 0,
		pOrderAction != NULL ? (int)pOrderAction->SessionID : 0,
		pOrderAction != NULL ? pOrderAction->OrderRef : "",
		pOrderAction != NULL ? pOrderAction->OrderSysID : "");

	if (pOrderAction == NULL)
		return;

	WTSEntrustAction* action = makeAction(pOrderAction);
	if (action != NULL)
	{
		reportCancelReject(action, pRspInfo->ErrorID, pRspInfo->ErrorMsg, "OnErrRtnOrderAction");
		action->release();
	}
}

void TraderCTP::OnRspQuoteInsert(CThostFtdcInputQuoteField *pInputQuote, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (pInputQuote != NULL && IsErrorRspInfo(pRspInfo))
		notifyQuoteReject((uint32_t)atoi(pInputQuote->QuoteRef), pRspInfo);
}

void TraderCTP::OnRtnQuote(CThostFtdcQuoteField *pQuote)
{
	if (pQuote == NULL)
		return;

	WTSContractInfo* contract = m_bdMgr->getContract(pQuote->InstrumentID, pQuote->ExchangeID);
	if (contract == NULL)
		return;

	const uint32_t quoteRef = (uint32_t)atoi(pQuote->QuoteRef);
	std::string quoteTag;
	std::string expectedRfqId;
	{
		std::lock_guard<std::mutex> lock(m_mtxQuote);
		QuoteState* state = findQuoteState(pQuote->FrontID, pQuote->SessionID, quoteRef);
		if (state == NULL)
			state = findQuoteStateByRef(quoteRef);
		if (state != NULL) {
			if (strlen(pQuote->QuoteSysID) > 0)
				state->quoteSysID = pQuote->QuoteSysID;
			if (strlen(pQuote->BidOrderSysID) > 0)
				state->bidSysID = pQuote->BidOrderSysID;
			if (strlen(pQuote->AskOrderSysID) > 0)
				state->askSysID = pQuote->AskOrderSysID;
			quoteTag = state->bid.userTag;
			expectedRfqId = state->rfqId;
		}
	}
	// P4.1: RFQ ForQuoteSysID 回声一致性核验（不一致报硬错误，不伪造终态、保持真实跟踪）
	if (!expectedRfqId.empty() && strlen(pQuote->ForQuoteSysID) > 0
		&& expectedRfqId != std::string(pQuote->ForQuoteSysID, strnlen(pQuote->ForQuoteSysID, sizeof(pQuote->ForQuoteSysID)))) {
		write_log(m_sink, LL_ERROR,
			"[TraderCTP] RFQ ForQuoteSysID echo mismatch: expected={} got={} QuoteRef={}",
			expectedRfqId, pQuote->ForQuoteSysID, quoteRef);
	}

	WTSEntrust* quote = WTSEntrust::create(
		pQuote->InstrumentID,
		(double)(pQuote->BidVolume + pQuote->AskVolume),
		pQuote->BidPrice,
		contract->getExchg());
	quote->setContractInfo(contract);
	quote->setOrderFlag(WOF_QUOTE);
	generateEntrustID(quote->getEntrustID(), pQuote->FrontID, pQuote->SessionID, quoteRef);
	quote->setUserTag(quoteTag.empty() ? quote->getEntrustID() : quoteTag.c_str());

	// Event classification is exact: Canceled/replaced is a normal terminal;
	// only InsertRejected is an insert failure and only CancelRejected is a
	// cancel failure.
	if (pQuote->OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected
		|| pQuote->OrderSubmitStatus == THOST_FTDC_OSS_CancelRejected)
	{
		// OnRtnQuote carries StatusMsg but no CThostFtdcRspInfoField. Preserve
		// the broker text with a non-zero synthetic id so the existing error
		// channel remains usable; exact broker ids still arrive via OnRsp/OnErr.
		CThostFtdcRspInfoField statusInfo;
		memset(&statusInfo, 0, sizeof(statusInfo));
		wt_strcpy(statusInfo.ErrorMsg, pQuote->StatusMsg);
		statusInfo.ErrorID = 1;
		if (pQuote->OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected)
			notifyQuoteReject(quoteRef, &statusInfo);
		else
			notifyQuoteCancelError(pQuote->FrontID, pQuote->SessionID, quoteRef, &statusInfo);
	}

	if (m_sink)
		m_sink->onPushQuote(quote);
	quote->release();
}

void TraderCTP::OnRtnForQuoteRsp(CThostFtdcForQuoteRspField *pForQuoteRsp)
{
	// SHFE/CFFEX 做市商 TD 免订阅直推（CTP 指南 p.27/p.44）；DCE/CZCE 走 MD 会话
	if (pForQuoteRsp == NULL)
		return;
	emitRfqInfo(pForQuoteRsp->ExchangeID, pForQuoteRsp->InstrumentID,
		pForQuoteRsp->ForQuoteSysID, pForQuoteRsp->TradingDay, "TD");
}

void TraderCTP::emitRfqInfo(const char* exchgRaw, const char* instRaw, const char* sysIdRaw,
	const char* tradingDay, const char* source)
{
	if (m_sink == NULL)
		return;

	const std::string sysId(sysIdRaw ? sysIdRaw : "", sysIdRaw ? strnlen(sysIdRaw, 64) : 0);
	const std::string rawCode(instRaw ? instRaw : "", instRaw ? strnlen(instRaw, 64) : 0);
	const std::string exchg(exchgRaw ? exchgRaw : "", exchgRaw ? strnlen(exchgRaw, 32) : 0);
	if (sysId.empty() || rawCode.empty() || sysId.size() >= sizeof(wtp::WTSRfqInfo::rfqId)
		|| rawCode.size() >= sizeof(wtp::WTSRfqInfo::stdCode))
		return;

	// 统一经基础数据映射为框架标准全码；缺失交易所且基础数据查不到时拒绝裸码上抛
	std::string stdCode;
	if (m_bdMgr != NULL)
	{
		if (WTSContractInfo* c = m_bdMgr->getContract(rawCode.c_str(), exchg.c_str()))
			stdCode = c->getFullCode();
	}
	if (stdCode.empty())
	{
		if (exchg.empty())
		{
			write_log(m_sink, LL_WARN, "[TraderCTP] {} RFQ skipped: unknown exchange for code={} id={}",
				source ? source : "CTP", rawCode, sysId);
			return;
		}
		stdCode = exchg + "." + rawCode;
	}
	if (stdCode.size() >= sizeof(wtp::WTSRfqInfo::stdCode))
	{
		write_log(m_sink, LL_WARN, "[TraderCTP] {} RFQ skipped: stdCode too long ({})",
			source ? source : "CTP", stdCode);
		return;
	}

	wtp::WTSRfqInfo rfq{};
	wt_strncpy_s(rfq.rfqId, sizeof(rfq.rfqId), sysId.c_str());
	wt_strncpy_s(rfq.stdCode, sizeof(rfq.stdCode), stdCode.c_str());
	rfq.direct = 0;	// CTP 询价无方向字段，双边回应
	rfq.exchTimeMs = 0;
	rfq.recvMs = static_cast<uint64_t>(TimeUtils::getLocalTimeNow());

	write_log(m_sink, LL_INFO, "[TraderCTP] {} OnRtnForQuoteRsp id={} code={} day={}",
		source ? source : "CTP", rfq.rfqId, rfq.stdCode, tradingDay ? tradingDay : "");
	if (m_sink)
		m_sink->onRtnRfq(&rfq);
}

void TraderCTP::OnErrRtnQuoteInsert(CThostFtdcInputQuoteField *pInputQuote, CThostFtdcRspInfoField *pRspInfo)
{
	if (pInputQuote != NULL && IsErrorRspInfo(pRspInfo))
		notifyQuoteReject((uint32_t)atoi(pInputQuote->QuoteRef), pRspInfo);
}

void TraderCTP::OnErrRtnQuoteAction(CThostFtdcQuoteActionField *pQuoteAction, CThostFtdcRspInfoField *pRspInfo)
{
	if (pQuoteAction != NULL && IsErrorRspInfo(pRspInfo))
		notifyQuoteCancelError(pQuoteAction->FrontID, pQuoteAction->SessionID,
			(uint32_t)atoi(pQuoteAction->QuoteRef), pRspInfo);
}

void TraderCTP::OnRspQuoteAction(CThostFtdcInputQuoteActionField *pInputQuoteAction, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (pInputQuoteAction != NULL && IsErrorRspInfo(pRspInfo))
		notifyQuoteCancelError(pInputQuoteAction->FrontID, pInputQuoteAction->SessionID,
			(uint32_t)atoi(pInputQuoteAction->QuoteRef), pRspInfo);
}

void TraderCTP::OnRspQryTradingAccount(CThostFtdcTradingAccountField *pTradingAccount, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (bIsLast && !IsErrorRspInfo(pRspInfo))
	{
		WTSAccountInfo* accountInfo = WTSAccountInfo::create();
		accountInfo->setPreBalance(pTradingAccount->PreBalance);
		accountInfo->setCloseProfit(pTradingAccount->CloseProfit);
		accountInfo->setDynProfit(pTradingAccount->PositionProfit);
		accountInfo->setMargin(pTradingAccount->CurrMargin);
		accountInfo->setAvailable(pTradingAccount->Available);
		accountInfo->setCommission(pTradingAccount->Commission);
		accountInfo->setFrozenMargin(pTradingAccount->FrozenMargin);
		accountInfo->setFrozenCommission(pTradingAccount->FrozenCommission);
		accountInfo->setDeposit(pTradingAccount->Deposit);
		accountInfo->setWithdraw(pTradingAccount->Withdraw);
		accountInfo->setBalance(accountInfo->getPreBalance() + accountInfo->getCloseProfit() - accountInfo->getCommission() + accountInfo->getDeposit() - accountInfo->getWithdraw());
		accountInfo->setCurrency("CNY");

		WTSArray * ay = WTSArray::create();
		ay->append(accountInfo, false);
		if (m_sink)
			m_sink->onRspAccount(ay);

		ay->release();
	}
}

void TraderCTP::OnRspQryInvestorPosition(CThostFtdcInvestorPositionField *pInvestorPosition, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (!IsErrorRspInfo(pRspInfo) && pInvestorPosition)
	{
		if (NULL == m_mapPosition)
			m_mapPosition = PositionMap::create();

		WTSContractInfo* contract = m_bdMgr->getContract(pInvestorPosition->InstrumentID, pInvestorPosition->ExchangeID);
		if (contract)
		{
			WTSCommodityInfo* commInfo = contract->getCommInfo();
			std::string key = fmt::format("{}-{}", pInvestorPosition->InstrumentID, pInvestorPosition->PosiDirection);
			WTSPositionItem* pos = (WTSPositionItem*)m_mapPosition->get(key);
			if(pos == NULL)
			{
				pos = WTSPositionItem::create(pInvestorPosition->InstrumentID, commInfo->getCurrency(), commInfo->getExchg());
				pos->setContractInfo(contract);
				m_mapPosition->add(key, pos, false);
			}
			pos->setDirection(wrapPosDirection(pInvestorPosition->PosiDirection));
			if(commInfo->getCoverMode() == CM_CoverToday)
			{
				if (pInvestorPosition->PositionDate == THOST_FTDC_PSD_Today)
					pos->setNewPosition(pInvestorPosition->Position);
				else
					pos->setPrePosition(pInvestorPosition->Position);
			}
			else
			{
				pos->setNewPosition(pInvestorPosition->TodayPosition);
				pos->setPrePosition(pInvestorPosition->Position - pInvestorPosition->TodayPosition);
			}

			pos->setMargin(pos->getMargin() + pInvestorPosition->UseMargin);
			pos->setDynProfit(pos->getDynProfit() + pInvestorPosition->PositionProfit);
			pos->setPositionCost(pos->getPositionCost() + pInvestorPosition->PositionCost);

			if (pos->getTotalPosition() != 0)
			{
				pos->setAvgPrice(pos->getPositionCost() / pos->getTotalPosition() / commInfo->getVolScale());
			}
			else
			{
				pos->setAvgPrice(0);
			}

			if (commInfo->getCategoty() != CC_Combination)
			{
				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					if (pInvestorPosition->PositionDate == THOST_FTDC_PSD_Today)
					{
						int availNew = pInvestorPosition->Position;
						if (pInvestorPosition->PosiDirection == THOST_FTDC_PD_Long)
						{
							availNew -= pInvestorPosition->ShortFrozen;
						}
						else
						{
							availNew -= pInvestorPosition->LongFrozen;
						}
						if (availNew < 0)
							availNew = 0;
						pos->setAvailNewPos(availNew);
					}
					else
					{
						int availPre = pInvestorPosition->Position;
						if (pInvestorPosition->PosiDirection == THOST_FTDC_PD_Long)
						{
							availPre -= pInvestorPosition->ShortFrozen;
						}
						else
						{
							availPre -= pInvestorPosition->LongFrozen;
						}
						if (availPre < 0)
							availPre = 0;
						pos->setAvailPrePos(availPre);
					}
				}
				else
				{
					int availNew = pInvestorPosition->TodayPosition;
					if (pInvestorPosition->PosiDirection == THOST_FTDC_PD_Long)
					{
						availNew -= pInvestorPosition->ShortFrozen;
					}
					else
					{
						availNew -= pInvestorPosition->LongFrozen;
					}
					if (availNew < 0)
						availNew = 0;
					pos->setAvailNewPos(availNew);

					double availPre = pos->getNewPosition() + pos->getPrePosition()
						- pInvestorPosition->LongFrozen - pInvestorPosition->ShortFrozen
						- pos->getAvailNewPos();
					pos->setAvailPrePos(availPre);
				}
			}
			else
			{

			}

			if (decimal::lt(pos->getTotalPosition(), 0.0) && decimal::eq(pos->getMargin(), 0.0))
			{
				//有仓位,但是保证金为0,则说明是套利合约,单个合约的可用持仓全部置为0
				pos->setAvailNewPos(0);
				pos->setAvailPrePos(0);
			}
		}
	}

	if (bIsLast)
	{

		WTSArray* ayPos = WTSArray::create();

		if(m_mapPosition && m_mapPosition->size() > 0)
		{
			for (auto it = m_mapPosition->begin(); it != m_mapPosition->end(); it++)
			{
				ayPos->append(it->second, true);
			}
		}

		if (m_sink)
			m_sink->onRspPosition(ayPos);

		if (m_mapPosition)
		{
			m_mapPosition->release();
			m_mapPosition = NULL;
		}

		ayPos->release();
	}
}

void TraderCTP::OnRspQrySettlementInfo(CThostFtdcSettlementInfoField *pSettlementInfo, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (!IsErrorRspInfo(pRspInfo) && pSettlementInfo)
	{
		m_strSettleInfo += pSettlementInfo->Content;
	}

	if (bIsLast && !m_strSettleInfo.empty() && m_sink)
	{
		m_sink->onRspSettlementInfo(atoi(pSettlementInfo->TradingDay), m_strSettleInfo.c_str());
	}
}

void TraderCTP::OnRspQryTrade(CThostFtdcTradeField *pTrade, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (!IsErrorRspInfo(pRspInfo) && pTrade)
	{
		if (NULL == m_ayTrades)
			m_ayTrades = WTSArray::create();

		WTSTradeInfo* trade = makeTradeInfo(pTrade);
		if (trade)
		{
			m_ayTrades->append(trade, false);
		}
	}

	if (bIsLast)
	{
		if (m_sink)
			m_sink->onRspTrades(m_ayTrades);

		if (NULL != m_ayTrades)
			m_ayTrades->clear();
	}
}

void TraderCTP::OnRspQryOrder(CThostFtdcOrderField *pOrder, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (bIsLast)
	{
		m_bInQuery = false;
		//triggerQuery();
	}

	if (!IsErrorRspInfo(pRspInfo) && pOrder)
	{
		if (NULL == m_ayOrders)
			m_ayOrders = WTSArray::create();

		WTSOrderInfo* orderInfo = makeOrderInfo(pOrder);
		if (orderInfo)
		{
			m_ayOrders->append(orderInfo, false);
		}
	}

	if (bIsLast)
	{
		if (m_sink)
			m_sink->onRspOrders(m_ayOrders);

		if (m_ayOrders)
			m_ayOrders->clear();
	}
}

void TraderCTP::OnRspError(CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast)
{
	if (m_sink && pRspInfo)
		m_sink->handleTraderLog(LL_ERROR, fmtutil::format("{} rsp error: {} : {}", nRequestID, pRspInfo->ErrorID, pRspInfo->ErrorMsg).c_str());
}

void TraderCTP::OnRtnOrder(CThostFtdcOrderField *pOrder)
{
	WTSOrderInfo *orderInfo = makeOrderInfo(pOrder);
	if (orderInfo)
	{
		if (m_sink)
			m_sink->onPushOrder(orderInfo);

		orderInfo->release();
	}

	// 阶段4（2026-12-20）：撤单被拒的第三通道（委托通知里带 CancelRejected）
	if (pOrder != NULL && pOrder->OrderSubmitStatus == THOST_FTDC_OSS_CancelRejected)
	{
		WTSEntrustAction* action = WTSEntrustAction::create(pOrder->InstrumentID, pOrder->ExchangeID);
		action->setOrderID(pOrder->OrderSysID);
		generateEntrustID(action->getEntrustID(), pOrder->FrontID, pOrder->SessionID, atoi(pOrder->OrderRef));

		const char* usertag = m_eidCache.get(action->getEntrustID());
		if (strlen(usertag) == 0 && strlen(pOrder->OrderSysID) > 0)
		{
			std::string oid = StrUtil::trim(pOrder->OrderSysID);
			usertag = m_oidCache.get(oid.c_str());
		}
		if (usertag != NULL && strlen(usertag) > 0)
			action->setUserTag(usertag);

		reportCancelReject(action, 0, pOrder->StatusMsg, "OnRtnOrder");
		action->release();
	}

	//ReqQryTradingAccount();
}

void TraderCTP::OnRtnTrade(CThostFtdcTradeField *pTrade)
{
	WTSTradeInfo *tRecord = makeTradeInfo(pTrade);
	if (tRecord)
	{
		if (m_sink)
			m_sink->onPushTrade(tRecord);

		tRecord->release();
	}
}

int TraderCTP::wrapDirectionType(WTSDirectionType dirType, WTSOffsetType offsetType)
{
	if (WDT_LONG == dirType)
		if (offsetType == WOT_OPEN)
			return THOST_FTDC_D_Buy;
		else
			return THOST_FTDC_D_Sell;
	else
		if (offsetType == WOT_OPEN)
			return THOST_FTDC_D_Sell;
		else
			return THOST_FTDC_D_Buy;
}

WTSDirectionType TraderCTP::wrapDirectionType(TThostFtdcDirectionType dirType, TThostFtdcOffsetFlagType offsetType)
{
	if (THOST_FTDC_D_Buy == dirType)
		if (offsetType == THOST_FTDC_OF_Open)
			return WDT_LONG;
		else
			return WDT_SHORT;
	else
		if (offsetType == THOST_FTDC_OF_Open)
			return WDT_SHORT;
		else
			return WDT_LONG;
}

WTSDirectionType TraderCTP::wrapPosDirection(TThostFtdcPosiDirectionType dirType)
{
	if (THOST_FTDC_PD_Long == dirType)
		return WDT_LONG;
	else
		return WDT_SHORT;
}

int TraderCTP::wrapOffsetType(WTSOffsetType offType)
{
	if (WOT_OPEN == offType)
		return THOST_FTDC_OF_Open;
	else if (WOT_CLOSE == offType)
		return THOST_FTDC_OF_Close;
	else if (WOT_CLOSETODAY == offType)
		return THOST_FTDC_OF_CloseToday;
	else if (WOT_CLOSEYESTERDAY == offType)
		return THOST_FTDC_OF_Close;
	else
		return THOST_FTDC_OF_ForceClose;
}

WTSOffsetType TraderCTP::wrapOffsetType(TThostFtdcOffsetFlagType offType)
{
	if (THOST_FTDC_OF_Open == offType)
		return WOT_OPEN;
	else if (THOST_FTDC_OF_Close == offType)
		return WOT_CLOSE;
	else if (THOST_FTDC_OF_CloseToday == offType)
		return WOT_CLOSETODAY;
	else
		return WOT_FORCECLOSE;
}

int TraderCTP::wrapPriceType(WTSPriceType priceType, bool isCFFEX /* = false */)
{
	if (WPT_ANYPRICE == priceType)
		return isCFFEX ? THOST_FTDC_OPT_FiveLevelPrice : THOST_FTDC_OPT_AnyPrice;
	else if (WPT_LIMITPRICE == priceType)
		return THOST_FTDC_OPT_LimitPrice;
	else if (WPT_BESTPRICE == priceType)
		return THOST_FTDC_OPT_BestPrice;
	else
		return THOST_FTDC_OPT_LastPrice;
}

WTSPriceType TraderCTP::wrapPriceType(TThostFtdcOrderPriceTypeType priceType)
{
	if (THOST_FTDC_OPT_AnyPrice == priceType || THOST_FTDC_OPT_FiveLevelPrice == priceType)
		return WPT_ANYPRICE;
	else if (THOST_FTDC_OPT_LimitPrice == priceType)
		return WPT_LIMITPRICE;
	else if (THOST_FTDC_OPT_BestPrice == priceType)
		return WPT_BESTPRICE;
	else
		return WPT_LASTPRICE;
}

int TraderCTP::wrapTimeCondition(WTSTimeCondition timeCond)
{
	if (WTC_IOC == timeCond)
		return THOST_FTDC_TC_IOC;
	else if (WTC_GFD == timeCond)
		return THOST_FTDC_TC_GFD;
	else
		return THOST_FTDC_TC_GFS;
}

WTSTimeCondition TraderCTP::wrapTimeCondition(TThostFtdcTimeConditionType timeCond)
{
	if (THOST_FTDC_TC_IOC == timeCond)
		return WTC_IOC;
	else if (THOST_FTDC_TC_GFD == timeCond)
		return WTC_GFD;
	else
		return WTC_GFS;
}

WTSOrderState TraderCTP::wrapOrderState(TThostFtdcOrderStatusType orderState)
{
	if (orderState == THOST_FTDC_OST_PartTradedNotQueueing)
		return WOS_Canceled;
	else if (orderState == THOST_FTDC_OST_Unknown)
		return WOS_Submitting;
	else
		return (WTSOrderState)orderState;
}

int TraderCTP::wrapActionFlag(WTSActionFlag actionFlag)
{
	if (WAF_CANCEL == actionFlag)
		return THOST_FTDC_AF_Delete;
	else
		return THOST_FTDC_AF_Modify;
}


TraderCTP::QuoteState* TraderCTP::findQuoteState(uint32_t frontID, uint32_t sessionID, uint32_t quoteRef)
{
	char key[64] = { 0 };
	generateEntrustID(key, frontID, sessionID, quoteRef);
	auto it = m_quoteStates.find(key);
	return it == m_quoteStates.end() ? NULL : &it->second;
}

TraderCTP::QuoteState* TraderCTP::findQuoteStateByRef(uint32_t quoteRef)
{
	auto refs = m_quoteRefs.find(quoteRef);
	if (refs == m_quoteRefs.end() || refs->second.size() != 1)
		return NULL;   // zero or ambiguous across sessions: never guess
	auto it = m_quoteStates.find(refs->second.front());
	return it == m_quoteStates.end() ? NULL : &it->second;
}

bool TraderCTP::resolveQuoteLeg(uint32_t frontID, uint32_t sessionID, uint32_t orderRef,
	const char* orderSysID, QuoteState** state, QuoteLegState** leg)
{
	if (state == NULL || leg == NULL)
		return false;
	std::lock_guard<std::mutex> lock(m_mtxQuote);
	QuoteState* found = NULL;
	if (frontID != 0 || sessionID != 0)
	{
		for (auto& item : m_quoteStates) {
			QuoteState& candidate = item.second;
			if (candidate.frontID == frontID && candidate.sessionID == sessionID
				&& (candidate.bidRef == orderRef || candidate.askRef == orderRef)) {
				if (found != NULL && found != &candidate)
					return false;
				found = &candidate;
			}
		}
	}
	if (found == NULL && orderSysID != NULL && strlen(orderSysID) > 0)
	{
		for (auto& item : m_quoteStates) {
			QuoteState& candidate = item.second;
			if (candidate.bidSysID == orderSysID || candidate.askSysID == orderSysID) {
				if (found != NULL && found != &candidate)
					return false;
				found = &candidate;
			}
		}
	}
	if (found == NULL && frontID == 0 && sessionID == 0)
		found = findQuoteStateByRef(orderRef);
	if (found == NULL)
		return false;
	if (orderSysID != NULL && strlen(orderSysID) > 0) {
		if (orderSysID == found->bidSysID && orderRef == found->bidRef)
			*leg = &found->bid;
		else if (orderSysID == found->askSysID && orderRef == found->askRef)
			*leg = &found->ask;
		else
			return false;
	} else if (orderRef == found->bidRef) {
		*leg = &found->bid;
	} else if (orderRef == found->askRef) {
		*leg = &found->ask;
	} else {
		return false;
	}
	*state = found;
	return true;
}

bool TraderCTP::resolveQuoteLeg(uint32_t frontID, uint32_t sessionID, uint32_t orderRef,
	const char* orderSysID, const QuoteState** state, const QuoteLegState** leg) const
{
	QuoteState* mutableState = NULL;
	QuoteLegState* mutableLeg = NULL;
	const bool ok = const_cast<TraderCTP*>(this)->resolveQuoteLeg(
		frontID, sessionID, orderRef, orderSysID, &mutableState, &mutableLeg);
	if (ok) {
		*state = mutableState;
		*leg = mutableLeg;
	}
	return ok;
}

WTSEntrust* TraderCTP::makeQuoteLegEntrust(const QuoteState& state, const QuoteLegState& leg)
{
	if (leg.contract == NULL)
		return NULL;
	WTSEntrust* entrust = WTSEntrust::create(leg.contract->getCode(), leg.qty,
		leg.price, leg.contract->getExchg());
	entrust->setContractInfo(leg.contract);
	entrust->setDirection(leg.direction);
	entrust->setOffsetType(leg.offset);
	entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag(WOF_QUOTE);
	entrust->setUserTag(leg.userTag.c_str());
	entrust->setEntrustID(state.key.c_str());
	return entrust;
}

void TraderCTP::notifyQuoteReject(uint32_t quoteRef, CThostFtdcRspInfoField* rspInfo)
{
	if (!IsErrorRspInfo(rspInfo))
		return;
	QuoteState snapshot;
	{
		std::lock_guard<std::mutex> lock(m_mtxQuote);
		QuoteState* state = findQuoteState(m_frontID, m_sessionID, quoteRef);
		if (state == NULL)
			state = findQuoteStateByRef(quoteRef);
		if (state == NULL) {
			write_log(m_sink, LL_ERROR,
				"[TraderCTP] Quote reject for unknown/ambiguous QuoteRef={}", quoteRef);
			return;
		}
		// P2: 先判错误再置位，且 OnRsp/OnErrRtn/OnRtn 三通道仅通知一次
		if (state->bid.rejectNotified && state->ask.rejectNotified)
			return;
		snapshot = *state;
		state->bid.rejectNotified = true;
		state->ask.rejectNotified = true;
	}
	WTSError* err = makeError(rspInfo, WEC_ORDERINSERT);
	for (QuoteLegState* leg : {&snapshot.bid, &snapshot.ask}) {
		WTSEntrust* entrust = makeQuoteLegEntrust(snapshot, *leg);
		if (entrust != NULL && m_sink != NULL)
			m_sink->onRspEntrust(entrust, err);
		if (entrust != NULL)
			entrust->release();
	}
	err->release();
}

void TraderCTP::notifyQuoteCancelError(uint32_t frontID, uint32_t sessionID, uint32_t quoteRef,
	CThostFtdcRspInfoField* rspInfo)
{
	if (!IsErrorRspInfo(rspInfo))
		return;
	QuoteState snapshot;
	{
		std::lock_guard<std::mutex> lock(m_mtxQuote);
		QuoteState* state = findQuoteState(frontID, sessionID, quoteRef);
		if (state == NULL)
			state = findQuoteStateByRef(quoteRef);
		if (state == NULL || state->cancelRejectNotified)
			return;
		state->cancelRejectNotified = true;
		snapshot = *state;
	}
	QuoteState* state = snapshot.key.empty() ? NULL : &snapshot;
	if (state == NULL)
		return;
	WTSError* err = makeError(rspInfo, WEC_ORDERCANCEL);
	WTSEntrust* entrust = makeQuoteLegEntrust(*state, state->bid);
	if (entrust != NULL && m_sink != NULL)
		m_sink->onRspEntrust(entrust, err);
	if (entrust != NULL)
		entrust->release();
	err->release();
}

void TraderCTP::eraseQuoteState(const std::string& key, uint32_t quoteRef,
	uint32_t /*bidRef*/, uint32_t /*askRef*/)
{
	std::lock_guard<std::mutex> lock(m_mtxQuote);
	m_quoteStates.erase(key);
	auto refs = m_quoteRefs.find(quoteRef);
	if (refs != m_quoteRefs.end()) {
		auto& keys = refs->second;
		keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end());
		if (keys.empty())
			m_quoteRefs.erase(refs);
	}
}

void TraderCTP::clearQuoteStates()
{
	std::lock_guard<std::mutex> lock(m_mtxQuote);
	m_quoteStates.clear();
	m_quoteRefs.clear();
}

WTSOrderInfo* TraderCTP::makeOrderInfo(CThostFtdcOrderField* orderField)
{
	WTSContractInfo* contract = m_bdMgr->getContract(orderField->InstrumentID, orderField->ExchangeID);
	if (contract == NULL)
		return NULL;

	WTSOrderInfo* pRet = WTSOrderInfo::create();
	pRet->setContractInfo(contract);
	pRet->setPrice(orderField->LimitPrice);
	pRet->setVolume(orderField->VolumeTotalOriginal);
	pRet->setDirection(wrapDirectionType(orderField->Direction, orderField->CombOffsetFlag[0]));
	pRet->setPriceType(wrapPriceType(orderField->OrderPriceType));
	pRet->setOffsetType(wrapOffsetType(orderField->CombOffsetFlag[0]));

	// Quote child orders are attributed through the plugin-private Ref/SysID
	// map and retain WOF_QUOTE for downstream pair cancellation.
	QuoteState* quoteState = NULL;
	QuoteLegState* quoteLeg = NULL;
	const bool isQuoteLeg = resolveQuoteLeg(orderField->FrontID, orderField->SessionID,
		(uint32_t)atoi(orderField->OrderRef), orderField->OrderSysID,
		&quoteState, &quoteLeg);
	if (isQuoteLeg)
		pRet->setOrderFlag(WOF_QUOTE);
	else if (orderField->TimeCondition == THOST_FTDC_TC_GFD)
	{
		pRet->setOrderFlag(WOF_NOR);
	}
	else if (orderField->TimeCondition == THOST_FTDC_TC_IOC)
	{
		if (orderField->VolumeCondition == THOST_FTDC_VC_AV || orderField->VolumeCondition == THOST_FTDC_VC_MV)
			pRet->setOrderFlag(WOF_FAK);
		else
			pRet->setOrderFlag(WOF_FOK);
	}

	pRet->setVolTraded(orderField->VolumeTraded);
	pRet->setVolLeft(orderField->VolumeTotal);

	pRet->setCode(orderField->InstrumentID);
	pRet->setExchange(contract->getExchg());

	uint32_t uDate = strtoul(orderField->InsertDate, NULL, 10);
	std::string strTime = orderField->InsertTime;
	StrUtil::replace(strTime, ":", "");
	uint32_t uTime = strtoul(strTime.c_str(), NULL, 10);
	if (uTime >= 210000 && uDate == m_lDate)
	{
		uDate = TimeUtils::getNextDate(uDate, -1);
	}

	pRet->setOrderDate(uDate);
	pRet->setOrderTime(TimeUtils::makeTime(uDate, uTime * 1000));

	pRet->setOrderState(wrapOrderState(orderField->OrderStatus));
	// 阶段4（2026-12-20）：普通报单的撤单被拒（CancelRejected）不再标记为错单——
	// 它表示「撤单请求被拒」，订单本身可能仍在场；只有下单/改单被拒才是错单。
	// quote 子单（isQuoteLeg）保持既有语义不变：quote 路径本方案不动。
	if (isQuoteLeg)
	{
		if (orderField->OrderSubmitStatus >= THOST_FTDC_OSS_InsertRejected)
			pRet->setError(true);
	}
	else if (orderField->OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected ||
		orderField->OrderSubmitStatus == THOST_FTDC_OSS_ModifyRejected)
	{
		pRet->setError(true);
	}

	generateEntrustID(pRet->getEntrustID(), orderField->FrontID, orderField->SessionID, atoi(orderField->OrderRef));
	pRet->setOrderID(orderField->OrderSysID);

	pRet->setStateMsg(orderField->StatusMsg);


	const char* usertag = "";
	// A 0/0 child MUST NOT hit the un-generationed persistent key. Only a
	// uniquely resolved private quote leg may supply its tag.
	if (orderField->FrontID != 0 || orderField->SessionID != 0)
		usertag = m_eidCache.get(pRet->getEntrustID());
	if (strlen(usertag) == 0 && isQuoteLeg)
		usertag = quoteLeg->userTag.c_str();
	if(strlen(usertag) == 0)
	{
		pRet->setUserTag(pRet->getEntrustID());
	}
	else
	{
		pRet->setUserTag(usertag);

		if (strlen(pRet->getOrderID()) > 0)
		{
			m_oidCache.put(StrUtil::trim(pRet->getOrderID()).c_str(), usertag, 0, [this](const char* message) {
				write_log(m_sink, LL_ERROR, message);
			});
		}
	}

	return pRet;
}

WTSEntrust* TraderCTP::makeEntrust(CThostFtdcInputOrderField *entrustField)
{
	if (entrustField == NULL || m_bdMgr == NULL)
		return NULL;
	// 复核修正 (P1-6 治本): 精确交易所查不到时按裸码兜底查合约 (CTP OnRsp/OnErrRtn 回显 ExchangeID 可能为空), 优先走正常 makeEntrust 完整字段
	WTSContractInfo* ct = m_bdMgr->getContract(entrustField->InstrumentID, entrustField->ExchangeID);
	if (ct == NULL)
		ct = m_bdMgr->getContract(entrustField->InstrumentID, "");
	if (ct == NULL)
		return NULL;

	WTSEntrust* pRet = WTSEntrust::create(
		ct->getCode(),
		entrustField->VolumeTotalOriginal,
		entrustField->LimitPrice,
		ct->getExchg());
	if (pRet == NULL)
		return NULL;

	pRet->setContractInfo(ct);

	pRet->setDirection(wrapDirectionType(entrustField->Direction, entrustField->CombOffsetFlag[0]));
	pRet->setPriceType(wrapPriceType(entrustField->OrderPriceType));
	pRet->setOffsetType(wrapOffsetType(entrustField->CombOffsetFlag[0]));
	
	if (entrustField->TimeCondition == THOST_FTDC_TC_GFD)
	{
		pRet->setOrderFlag(WOF_NOR);
	}
	else if (entrustField->TimeCondition == THOST_FTDC_TC_IOC)
	{
		if (entrustField->VolumeCondition == THOST_FTDC_VC_AV || entrustField->VolumeCondition == THOST_FTDC_VC_MV)
			pRet->setOrderFlag(WOF_FAK);
		else
			pRet->setOrderFlag(WOF_FOK);
	}

	//pRet->setEntrustID(generateEntrustID(m_frontID, m_sessionID, atoi(entrustField->OrderRef)).c_str());
	generateEntrustID(pRet->getEntrustID(), m_frontID, m_sessionID, atoi(entrustField->OrderRef));

	const char* usertag = m_eidCache.get(pRet->getEntrustID());
	if (strlen(usertag) > 0)
		pRet->setUserTag(usertag);

	return pRet;
}

WTSEntrustAction* TraderCTP::makeAction(CThostFtdcInputOrderActionField *actionField)
{
	WTSEntrustAction* pRet = WTSEntrustAction::create(actionField->InstrumentID, actionField->ExchangeID);
	pRet->setOrderID(actionField->OrderSysID);

	generateEntrustID(pRet->getEntrustID(), actionField->FrontID, actionField->SessionID, atoi(actionField->OrderRef));

	const char* usertag = m_eidCache.get(pRet->getEntrustID());
	if (strlen(usertag) > 0)
		pRet->setUserTag(usertag);

	return pRet;
}

WTSEntrustAction* TraderCTP::makeAction(CThostFtdcOrderActionField *actionField)
{
	WTSEntrustAction* pRet = WTSEntrustAction::create(actionField->InstrumentID, actionField->ExchangeID);
	pRet->setOrderID(actionField->OrderSysID);

	generateEntrustID(pRet->getEntrustID(), actionField->FrontID, actionField->SessionID, atoi(actionField->OrderRef));

	const char* usertag = m_eidCache.get(pRet->getEntrustID());
	if (strlen(usertag) > 0)
		pRet->setUserTag(usertag);

	return pRet;
}

/*
 *	阶段4（2026-12-20）：撤单被拒统一上报
 *	统一走 ITraderSpi::onTraderError(WEC_ORDERCANCEL, action)：
 *	原始码/文本/柜台单号由本网关自己写日志；适配器不解析柜台错误文本，
 *	处置由适配器按自身订单缓存判定（柜台无关）。
 *	action 必须带 WT 自己的 usertag，映射不出来只写日志、不上报。
 */
void TraderCTP::reportCancelReject(WTSEntrustAction* action, int errorID, const char* errMsg, const char* channel)
{
	if (action == NULL || m_sink == NULL)
		return;

	// quote 子单（原生报价的腿）走 quote 专用路径（OnRspQuoteAction / OnErrRtnQuoteAction /
	// notifyQuoteCancelError），本契约只处理普通报单：quote 路径不动。
	{
		uint32_t frontid = 0, sessionid = 0, orderref = 0;
		QuoteState* quoteState = NULL;
		QuoteLegState* quoteLeg = NULL;
		if (extractEntrustID(action->getEntrustID(), frontid, sessionid, orderref) &&
			resolveQuoteLeg(frontid, sessionid, orderref, action->getOrderID(), &quoteState, &quoteLeg))
		{
			write_log(m_sink, LL_DEBUG, "[TraderCTP] Cancel rejected on quote leg, left to quote path: channel={}, ordersysid={}",
				channel, action->getOrderID());
			return;
		}
	}

	const char* usertag = action->getUserTag();
	if (usertag == NULL || strlen(usertag) == 0)
	{
		// 契约要求必须带 usertag（否则适配器逻辑完全无效），映射不出来宁可不报
		write_log(m_sink, LL_ERROR, "[TraderCTP] Cancel rejected but usertag unresolved, not reported: channel={}, ErrorID={}, msg={}, instrument={}, ordersysid={}",
			channel, errorID, errMsg ? errMsg : "", action->getCode(), action->getOrderID());
		return;
	}

	write_log(m_sink, LL_ERROR, "[TraderCTP] Cancel rejected reported: channel={}, ErrorID={}, msg={}, instrument={}, ordersysid={}, usertag={}",
		channel, errorID, errMsg ? errMsg : "", action->getCode(), action->getOrderID(), usertag);

	if (!m_sink)
		return;
	WTSError* error = WTSError::create(WEC_ORDERCANCEL, errMsg != NULL ? errMsg : "");
	m_sink->onTraderError(error, action);
	error->release();
}

WTSError* TraderCTP::makeError(CThostFtdcRspInfoField* rspInfo, WTSErroCode ec /* = WEC_NONE */)
{
	WTSError* pRet = WTSError::create(ec, fmtutil::format("{}({})", rspInfo->ErrorMsg, rspInfo->ErrorID).c_str());
	return pRet;
}

WTSTradeInfo* TraderCTP::makeTradeInfo(CThostFtdcTradeField *tradeField)
{
	WTSContractInfo* contract = m_bdMgr->getContract(tradeField->InstrumentID, tradeField->ExchangeID);
	if (contract == NULL)
		return NULL;

	WTSTradeInfo *pRet = WTSTradeInfo::create(tradeField->InstrumentID, contract->getExchg());
	pRet->setVolume(tradeField->Volume);
	pRet->setPrice(tradeField->Price);
	pRet->setTradeID(tradeField->TradeID);
	pRet->setContractInfo(contract);

	std::string strTime = tradeField->TradeTime;
	StrUtil::replace(strTime, ":", "");
	uint32_t uTime = strtoul(strTime.c_str(), NULL, 10);
	uint32_t uDate = strtoul(tradeField->TradeDate, NULL, 10);
	
	//如果是夜盘时间，并且成交日期等于交易日，说明成交日期是需要修正
	//因为夜盘是提前的，成交日期必然小于交易日
	//但是这里只能做一个简单修正了
	if(uTime >= 210000 && uDate == m_lDate)
	{
		uDate = TimeUtils::getNextDate(uDate, -1);
	}

	pRet->setTradeDate(uDate);
	pRet->setTradeTime(TimeUtils::makeTime(uDate, uTime * 1000));

	WTSDirectionType dType = wrapDirectionType(tradeField->Direction, tradeField->OffsetFlag);

	pRet->setDirection(dType);
	pRet->setOffsetType(wrapOffsetType(tradeField->OffsetFlag));
	pRet->setRefOrder(tradeField->OrderSysID);
	pRet->setTradeType((WTSTradeType)tradeField->TradeType);

	double amount = contract->getCommInfo()->getVolScale()*tradeField->Volume*pRet->getPrice();
	pRet->setAmount(amount);

	const char* usertag = m_oidCache.get(StrUtil::trim(pRet->getRefOrder()).c_str());
	if (strlen(usertag) == 0)
	{
		// Trade has no Front/Session. OrderRef is usable only when the private
		// quote map resolves it UNIQUELY; an old/new session collision stays
		// unknown instead of being guessed.
		QuoteState* quoteState = NULL;
		QuoteLegState* quoteLeg = NULL;
		if (resolveQuoteLeg(0, 0, (uint32_t)atoi(tradeField->OrderRef),
			tradeField->OrderSysID, &quoteState, &quoteLeg))
			usertag = quoteLeg->userTag.c_str();
	}
	if (strlen(usertag))
		pRet->setUserTag(usertag);

	return pRet;
}

void TraderCTP::generateEntrustID(char* buffer, uint32_t frontid, uint32_t sessionid, uint32_t orderRef)
{
	fmtutil::format_to(buffer, "{:06d}#{:010d}#{:06d}", frontid, sessionid, orderRef);
}

bool TraderCTP::extractEntrustID(const char* entrustid, uint32_t &frontid, uint32_t &sessionid, uint32_t &orderRef)
{
	thread_local static char buffer[64];
	wt_strcpy(buffer, entrustid);
	char* s = buffer;
	auto idx = StrUtil::findFirst(s, '#');
	if (idx == std::string::npos)
		return false;
	s[idx] = '\0';
	frontid = strtoul(s, NULL, 10);
	s += idx + 1;

	idx = StrUtil::findFirst(s, '#');
	if (idx == std::string::npos)
		return false;
	s[idx] = '\0';
	sessionid = strtoul(s, NULL, 10);
	s += idx + 1;

	orderRef = strtoul(s, NULL, 10);

	return true;
}

bool TraderCTP::IsErrorRspInfo(CThostFtdcRspInfoField *pRspInfo)
{
	if (pRspInfo && pRspInfo->ErrorID != 0)
		return true;

	return false;
}

void TraderCTP::OnErrRtnOrderInsert(CThostFtdcInputOrderField *pInputOrder, CThostFtdcRspInfoField *pRspInfo)
{
	// PROBE 2026-12-09 REMOVED (diagnosis complete): the async-reject probe
	// never fired — the field-15 rejects reached onTraderError via the quote
	// API callbacks (OnRspQuoteInsert/OnErrRtnQuoteInsert/OnRtnQuote), which
	// was itself the diagnosis: futures inserts misrouted into the quote API
	// (fixed via orderManager.future config + gateway routing + OQM rewire).
	WTSEntrust* entrust = makeEntrust(pInputOrder);
	if (entrust)
	{
		WTSError *err = makeError(pRspInfo, WEC_ORDERINSERT);
		//g_orderMgr.onRspEntrust(entrust, err);
		if (m_sink)
			m_sink->onRspEntrust(entrust, err);
		entrust->release();
		err->release();
	}
	else if (IsErrorRspInfo(pRspInfo))
	{
		// FIX (2026-12-09, ghost-order root cause): a rejected insert whose
		// echo cannot be converted (makeEntrust NULL — e.g. the OnErrRtn
		// echo carries an empty ExchangeID so the contract lookup fails)
		// previously fell through SILENTLY: no onRspEntrust, no terminal —
		// the order stayed live in the strategy's OQM/registry forever
		// (field-15 rejects at 09:00:34 / 11:26 / 13:50 on 12-09, each
		// leaving 2 ghost futures quotes + a frozen OQM).  Recover the
		// usertag from the OrderRef (the eid cache is populated at SEND
		// time) and route a minimal entrust through the normal
		// onRspEntrust → on_entrust(false) → OQM onOrderRejected so the
		// strategy terminalises the phantom.
		WTSEntrust* fallback = NULL;
		if (pInputOrder)
		{
			char eid[64] = { 0 };
			generateEntrustID(eid, m_frontID, m_sessionID, atoi(pInputOrder->OrderRef));
			const char* usertag = m_eidCache.get(eid);
			if (usertag && strlen(usertag) > 0)
			{
				// F2: 原直接传可能为空的 pInputOrder->ExchangeID 导致适配器查不到合约丢拒单; 先按代码兜底查合约补全交易所
				const char* exchg_use = pInputOrder->ExchangeID;
				WTSContractInfo* ct = (m_bdMgr && exchg_use && *exchg_use) ? m_bdMgr->getContract(pInputOrder->InstrumentID, exchg_use) : nullptr;
				if (!ct && m_bdMgr)
					ct = m_bdMgr->getContract(pInputOrder->InstrumentID, "");
				if (ct) exchg_use = ct->getExchg();
				fallback = WTSEntrust::create(pInputOrder->InstrumentID,
					pInputOrder->VolumeTotalOriginal, pInputOrder->LimitPrice,
					exchg_use);
				if (fallback)
				{
					fallback->setContractInfo(ct);
					// 复核修正 (P1-6a): 同样补齐方向/开平/价格类型与 entrustID, 防平仓拒单冻结泄漏
					fallback->setDirection(wrapDirectionType(pInputOrder->Direction, pInputOrder->CombOffsetFlag[0]));
					fallback->setOffsetType(wrapOffsetType(pInputOrder->CombOffsetFlag[0]));
					fallback->setPriceType(wrapPriceType(pInputOrder->OrderPriceType));
					fallback->setEntrustID(eid);
					fallback->setUserTag(usertag);
				}
			}
		}
		WTSError *err = makeError(pRspInfo, WEC_ORDERINSERT);
		if (fallback && m_sink)
		{
			WTSLogger::log_by_cat("om_quote", LL_WARN,
				"[TraderCTP] rejected insert terminalised via OrderRef recovery: inst={} orderref={}",
				pInputOrder->InstrumentID, pInputOrder->OrderRef);
			m_sink->onRspEntrust(fallback, err);
		}
		else if (m_sink)
			m_sink->onTraderError(err);
		if (err)
			err->release();
		if (fallback)
			fallback->release();
	}
}

void TraderCTP::OnRtnInstrumentStatus(CThostFtdcInstrumentStatusField *pInstrumentStatus)
{
	if (m_sink)
		m_sink->onPushInstrumentStatus(pInstrumentStatus->ExchangeID, pInstrumentStatus->InstrumentID, (WTSTradeStatus)pInstrumentStatus->InstrumentStatus);
}

bool TraderCTP::isConnected()
{
	return (m_wrapperState == WS_ALLREADY);
}

int TraderCTP::queryConfirm()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_LOGINED)
	{
		return -1;
	}

	{
		StdUniqueLock lock(m_mtxQuery);
		m_queQuery.push([this]() {
			CThostFtdcQrySettlementInfoConfirmField req;
			memset(&req, 0, sizeof(req));
			wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
			wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

			int iResult = m_pUserAPI->ReqQrySettlementInfoConfirm(&req, genRequestID());
			if (iResult != 0)
			{
				write_log(m_sink, LL_ERROR, "[TraderCTP][{}-{}] Sending query of settlement data confirming state failed: {}", m_strBroker.c_str(), m_strUser.c_str(), iResult);
			}
		});
	}

	//triggerQuery();

	return 0;
}

int TraderCTP::confirm()
{
	if (m_pUserAPI == NULL || m_wrapperState != WS_CONFIRM_QRYED)
	{
		return -1;
	}

	//std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	CThostFtdcSettlementInfoConfirmField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.InvestorID, sizeof(req.InvestorID), m_strUser.c_str());

	fmt::format_to(req.ConfirmDate, "{}", TimeUtils::getCurDate());
	memcpy(req.ConfirmTime, TimeUtils::getLocalTime().c_str(), 8);

	int iResult = m_pUserAPI->ReqSettlementInfoConfirm(&req, genRequestID());
	if (iResult != 0)
	{
		write_log(m_sink, LL_ERROR, "[TraderCTP][{}-{}] Sending confirming of settlement data failed: {}", m_strBroker.c_str(), m_strUser.c_str(), iResult);
		return -1;
	}

	return 0;
}

int TraderCTP::authenticate()
{
	CThostFtdcReqAuthenticateField req;
	memset(&req, 0, sizeof(req));
	wt_strncpy_s(req.BrokerID, sizeof(req.BrokerID), m_strBroker.c_str());
	wt_strncpy_s(req.UserID, sizeof(req.UserID), m_strUser.c_str());
	//strcpy(req.UserProductInfo, m_strProdInfo.c_str());
	wt_strncpy_s(req.AuthCode, sizeof(req.AuthCode), m_strAuthCode.c_str());
	wt_strncpy_s(req.AppID, sizeof(req.AppID), m_strAppID.c_str());
	m_pUserAPI->ReqAuthenticate(&req, genRequestID());

	return 0;
}

/*
void TraderCTP::triggerQuery()
{
	m_strandIO->post([this](){
		if (m_queQuery.empty() || m_bInQuery)
			return;

		uint64_t curTime = TimeUtils::getLocalTimeNow();
		if (curTime - m_lastQryTime < 1000)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			m_strandIO->post([this](){
				triggerQuery();
			});
			return;
		}


		m_bInQuery = true;
		CommonExecuter& handler = m_queQuery.front();
		handler();

		{
			StdUniqueLock lock(m_mtxQuery);
			m_queQuery.pop();
		}

		m_lastQryTime = TimeUtils::getLocalTimeNow();
	});
}
*/