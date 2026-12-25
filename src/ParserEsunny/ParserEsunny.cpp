#include "ParserEsunny.h"
#include <string_view>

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

	// 2026-12-21: 原 512B 固定缓冲区 + 无长度 format_to 存在溢出风险, 改用 std::string
	std::string msg = fmt::format(format, args...);
	sink->handleParserLog(ll, msg.c_str());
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
	: m_uTradingDate(0)
	, m_loginState(LS_NOTLOGIN)
	, m_pUserAPI(nullptr)
	, m_bReconnect(false)
	, m_nPort(0)
	, m_bStopped(false)
	, m_isFuture(false)
	, m_bReady(false)
	, m_Sink(nullptr)
	, m_pBaseDataMgr(nullptr)
	, m_hInstYS(nullptr)
	, m_funcCreator(nullptr)
	, m_funcDestroyer(nullptr)
	, m_funcGetApiVersion(nullptr)
{
	// F3: 初始化原 ctor 未初始化的 m_nPort/m_isFuture/m_Sink/m_pBaseDataMgr/m_hInstYS/函数指针成员
}

ParserEsunny::~ParserEsunny()
{
	disconnect();
}

bool ParserEsunny::init(WTSVariant* config)
{
	// 复核加固 (P2-2): 重入 init 先完整清理上一轮 API/worker/句柄/订阅集合, 杜绝状态割裂与线程覆盖;
	// disconnect 内部自行获取 m_lifecycleMtx, 因此必须在未持 m_lifecycleMtx 时调用
	disconnect();

	std::lock_guard<std::mutex> lifeLk(m_lifecycleMtx);
	if (config == nullptr)
		return false;

	m_bStopped.store(false, std::memory_order_release);
	m_bReady.store(false, std::memory_order_release);
	{
		std::lock_guard<std::mutex> volLk(m_volMtx);
		m_volBaselines.clear();
	}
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
	fprintf(stderr, "[ParserEsunny] init: dllpath=%s\n", dllpath.c_str());
	m_hInstYS = DLLHelper::load_library(dllpath.c_str());
	if (m_hInstYS == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: load_library FAILED: %s\n", dllpath.c_str());
		cleanupResourcesLocked();
		return false;
	}

	m_funcCreator = (YSCreator)DLLHelper::get_symbol(m_hInstYS, creatorName);
	m_funcDestroyer = (YSDestroyer)DLLHelper::get_symbol(m_hInstYS, destroyName);
	m_funcGetApiVersion = (YSGetApiVersion)DLLHelper::get_symbol(m_hInstYS, "GetApiVersion");
	if (m_funcCreator == NULL || m_funcDestroyer == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: get_symbol FAILED creator=%p destroyer=%p\n",
			(void*)m_funcCreator, (void*)m_funcDestroyer);
		cleanupResourcesLocked();
		return false;
	}

	m_pUserAPI = m_funcCreator();
	if (m_pUserAPI == NULL)
	{
		fprintf(stderr, "[ParserEsunny] init: CreateDstarQuoteApi returned NULL\n");
		cleanupResourcesLocked();
		return false;
	}
	fprintf(stderr, "[ParserEsunny] init: API created, version=%s\n",
		m_funcGetApiVersion ? m_funcGetApiVersion() : "unknown");

	bool iRet = m_pUserAPI->SetSpi(this);
	if (iRet != 0)
    {
	    write_log(m_Sink, LL_ERROR, "[ParserEsunny] SetAPINotify fail,err: {}", iRet);
		cleanupResourcesLocked();
	    return false;
    }

    if (m_pUserAPI)
    {
	    DoLogin();
	    int ret = m_pUserAPI->Start();
	    if (ret != 0)
	    {
		    if (m_Sink) write_log(m_Sink, LL_ERROR, "[ParserEsunny] Login(Start)initialization  failed: {}", ret);
			cleanupResourcesLocked();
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
	std::lock_guard<std::mutex> lck(mtx);
	// 复核修正 (P0): 绝不在 OnApiReady 里写 m_bStopped=false!
	// 否则 disconnect 置停止标志后、join worker 期间若 SDK 迟到回调 OnApiReady, 会把 m_bStopped 冲回 false 导致 worker 永不退出、join 永久死锁。
	if (m_bStopped.load(std::memory_order_acquire))
		return;
	m_bReady.store(true, std::memory_order_release);
	cv.notify_all();
}

void ParserEsunny::OnDisconnect(int ReasonCode)
{
	const bool wasReady = m_bReady.exchange(false);
	cv.notify_all();
	{
		// 复核加固 (P2-3): 断线期间累计量仍在交易所侧增长, 重连首帧差分会把整段断线成交量合成一笔巨量尖峰;
		// 清空基线让重连首帧只建基线 volume=0, 防毒性成交量信号被污染
		std::lock_guard<std::mutex> volLk(m_volMtx);
		m_volBaselines.clear();
	}
	if (m_Sink == NULL)
		return;

	// 2026-12-21: SetAutoRelogin(true) 在休市/前置关闭期间每数秒回调一次(-1)。
	// 仅在「已连接后掉线」或距上次告警 >=60s 时上抛 WPE_Close 与错误日志,
	// 避免单日数千次无效断连事件冲刷引擎(12-18 实测 2979 次/日)。
	const uint64_t nowMs = (uint64_t)TimeUtils::getLocalTimeNow();
	if (!wasReady && m_lastDiscLogMs != 0 && nowMs >= m_lastDiscLogMs && nowMs - m_lastDiscLogMs < 60000ULL)
		return;

	m_lastDiscLogMs = nowMs;
	m_Sink->handleParserLog(LL_ERROR, StrUtil::printf("[ParserEsunny] Market Service Disconnect,ErrorCode: %d...", ReasonCode).c_str());
	if (wasReady)
		m_Sink->handleEvent(WPE_Close, 0);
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

bool ParserEsunny::splitContractCode(const std::string& rawCode, std::string& product, std::string& month)
{
	product.clear();
	month.clear();
	auto it = std::find_if(rawCode.begin(), rawCode.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
	if (it == rawCode.begin() || it == rawCode.end())
		return false;
	product.assign(rawCode.begin(), it);
	month.assign(it, rawCode.end());
	return true;
}

void ParserEsunny::OnRtnQuote(const DstarApiQuoteData* info)
{
    if (m_pBaseDataMgr == NULL || info == NULL) return;

	// F3: 热路径去掉 StrUtil::split 多次 vector/string 堆分配, 用 string_view 精确下标切分 (边界与 split 完全一致:
	// ay[3] 在第 4 个 '|' 截止, vec[1] 在第 2 个空格截止)
	std::string_view code_sv(info->QContractNo, strnlen(info->QContractNo, sizeof(info->QContractNo)));
	std::string strContractCode;
	const size_t p1 = code_sv.find('|');
	const size_t p2 = (p1 != std::string_view::npos) ? code_sv.find('|', p1 + 1) : std::string_view::npos;
	const size_t p3 = (p2 != std::string_view::npos) ? code_sv.find('|', p2 + 1) : std::string_view::npos;
	if (p1 != std::string_view::npos && p2 != std::string_view::npos && p3 != std::string_view::npos)
	{
		const size_t p4 = code_sv.find('|', p3 + 1);
		std::string_view prod = code_sv.substr(p2 + 1, p3 - (p2 + 1));
		std::string_view month = (p4 != std::string_view::npos)
			? code_sv.substr(p3 + 1, p4 - (p3 + 1))
			: code_sv.substr(p3 + 1);
		const bool isZCE = (p1 == 3 && code_sv.compare(0, 3, "ZCE") == 0);
		std::string prod_str(prod);
		if (!isZCE)
			std::transform(prod_str.begin(), prod_str.end(), prod_str.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
		strContractCode.reserve(prod_str.size() + month.size());
		strContractCode.append(prod_str);
		strContractCode.append(month.data(), month.size());
	}
	else
	{
		// 未知格式回退 (与原逻辑逐字节一致)
		if (code_sv.size() < 12)
			return;
		strContractCode = std::string(code_sv.substr(6, 2)) + std::string(code_sv.substr(9, 3));
	}

	WTSContractInfo* contract = m_pBaseDataMgr->getContract(strContractCode.c_str());
	if (contract == NULL)
		return;
	WTSCommodityInfo* pCommInfo = contract->getCommInfo();
	if (pCommInfo == NULL)
		return;

	WTSTickData* tick = WTSTickData::create(strContractCode.c_str());
	tick->setContractInfo(contract);
	WTSTickStruct& quote = tick->getTickStruct();
	wt_strncpy_s(quote.exchg, sizeof(quote.exchg), pCommInfo->getExchg());

	uint32_t curDate = 0, curTime = 0;
	TimeUtils::getDateTime(curDate, curTime);

	// 复核修正: 严格解析易盛时间戳并规范化为 9 位 HHMMSSmmm (毫秒右补零/超3位截断), 非标准格式整体回退本机时间
	bool parsed_ts = false;
	uint32_t parsedHhmm = 0;
	if (parseQuoteTimestamp(info->QDateTimeStamp, strnlen(info->QDateTimeStamp, sizeof(info->QDateTimeStamp)),
		quote.action_date, quote.action_time, parsedHhmm))
	{
		parsed_ts = true;
	}
	if (!parsed_ts)
	{
		quote.action_date = curDate;
		quote.action_time = curTime;
	}

	// F3: 用交易所行情自带日期/时间喂交易日历 calcTradingDate (入参 HHMM = HHMMSSmmm/100000),
	// 不再用本机墙钟 curHour 与行情 hour 差值启发式推 ±1 天 (回放/仿真/本机时钟偏差时不再推错交易日)
	uint32_t baseDate = parsed_ts ? quote.action_date : curDate;
	uint32_t baseHhmm = parsed_ts ? parsedHhmm : (uint32_t)(curTime / 100000ULL);
	const uint32_t calcDate = m_pBaseDataMgr->calcTradingDate(
		pCommInfo->getFullPid(), baseDate, baseHhmm, false);
	const uint32_t tradingDate = (calcDate != 0) ? calcDate : baseDate;

	quote.price = info->QLastPrice;
	quote.open = info->QOpeningPrice;
	quote.high = info->QHighPrice;
	quote.low = info->QLowPrice;
	const double totalVol = (double)info->QTotalQty;
	quote.total_volume = totalVol;
	quote.trading_date = tradingDate;

	// F3: 补填 quote.volume (单 tick 成交量增量, 此前 ParserEsunny 从不赋值导致 volume() 恒 0 退化下游成交量信号)。
	// 口径与策略 PredictiveToxicity 差分兜底抗尖峰规则对齐:
	//   - 首帧/跨交易日 trading_date 变化: 只建基线, volume = 0 (同一夜盘跨零点 trading_date 不变仍连续差值);
	//   - 同日累计量不减: volume = total - last (可为 0);
	//   - 累计量回落(重置/清基): 视为基线重建 volume = 0 (不注入 total 巨额假增量)。
	// 短锁只护基线 map, 出锁后再写 quote.volume 与调 handleQuote (锁不跨下游策略回调)。
	double tickVolume = 0.0;
	{
		std::lock_guard<std::mutex> volLk(m_volMtx);
		VolBaseline& b = m_volBaselines[strContractCode];
		if (b.valid && b.tradingDate == quote.trading_date && totalVol >= b.total)
			tickVolume = totalVol - b.total;
		else
			tickVolume = 0.0;
		b.total = totalVol;
		b.tradingDate = quote.trading_date;
		b.valid = true;
	}
	quote.volume = tickVolume;

	if (info->QSettlePrice != 0.0) quote.settle_price = info->QSettlePrice;
	if (info->QTotalTurnOver != 0.0) quote.total_turnover = info->QTotalTurnOver;

	quote.open_interest = (uint32_t)(info->QPositionQty + 0.5);
	quote.upper_limit = info->QLimitUpPrice;
	quote.lower_limit = info->QLimitDownPrice;
	quote.pre_close = info->QPreClosingPrice;
	quote.pre_settle = info->QPreSettlePrice;
	quote.pre_interest = (uint32_t)(info->QPrePositionQty + 0.5);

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

	quote.ask_qty[0] = (uint32_t)(info->QAskQty1+0.5);
	quote.ask_qty[1] = (uint32_t)(info->QAskQty2 + 0.5);
	quote.ask_qty[2] = (uint32_t)(info->QAskQty3 + 0.5);
	quote.ask_qty[3] = (uint32_t)(info->QAskQty4 + 0.5);
	quote.ask_qty[4] = (uint32_t)(info->QAskQty5 + 0.5);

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
	std::lock_guard<std::mutex> lifeLk(m_lifecycleMtx);
	cleanupResourcesLocked();
	return true;
}

void ParserEsunny::cleanupResourcesLocked()
{
	// 1) 锁内置停止标志并唤醒 cv (释放 mtx 后再拿 m_apiMtx, 绝不形成 mtx -> m_apiMtx 嵌套)
	{
		std::lock_guard<std::mutex> lock(mtx);
		m_bStopped.store(true, std::memory_order_release);
		m_bReady.store(false, std::memory_order_release);
		cv.notify_all();
	}

	// 2) 复核修正 (P0): 先 SetSpi(nullptr) 切断 SDK 新回调来源, 再 join worker; API 对象本体保留到 join 完成后才销毁,
	//    使 worker 正在执行的 Subscribe 调用安全返回, 同时迟到回调无法再触碰状态
	{
		std::lock_guard<std::mutex> apiLock(m_apiMtx);
		if (m_pUserAPI)
			m_pUserAPI->SetSpi(nullptr);
	}

	// 3) 安全 join worker: 在 mtx 内把 m_subThread move 到局部线程对象再出锁 join (并发 join 安全);
	//    极端 self 调用只置停止标志直接返回, 绝不 self-join / detach 后继续销毁造成 UAF
	std::thread workerToJoin;
	{
		std::lock_guard<std::mutex> lock(mtx);
		if (m_subThread.joinable())
		{
			if (m_subThread.get_id() == std::this_thread::get_id())
			{
				fprintf(stderr, "[ParserEsunny] disconnect called on subscribe worker thread itself; defer API destroy to external thread\n");
				return;
			}
			workerToJoin = std::move(m_subThread);
		}
	}
	if (workerToJoin.joinable())
		workerToJoin.join();

	// 4) worker 已退出, 在 m_apiMtx 下销毁 API 对象 (SDK 回调线程随对象销毁/释放而终止)
	{
		std::lock_guard<std::mutex> apiLock(m_apiMtx);
		if (m_pUserAPI)
		{
			if (m_funcDestroyer)
				m_funcDestroyer(m_pUserAPI);
			m_pUserAPI = nullptr;
		}
	}

	{
		std::lock_guard<std::mutex> volLock(m_volMtx);
		m_volBaselines.clear();
	}

	{
		std::lock_guard<std::mutex> lock(mtx);
		m_filterSubs.clear();
		m_pendingSubs.clear();
	}

	// 5) 库句柄释放放在 API 对象销毁之后, 且置空函数指针防二次 disconnect 调用已卸载模块代码
	if (m_hInstYS)
	{
		DLLHelper::free_library(m_hInstYS);
		m_hInstYS = nullptr;
		m_funcCreator = nullptr;
		m_funcDestroyer = nullptr;
		m_funcGetApiVersion = nullptr;
	}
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
	// F3 长驻订阅 worker + 复核加固:
	// - 所有「查 m_filterSubs + Subscribe」与 unsubscribe 的「删 m_filterSubs + UnSubscribe」都在 m_apiMtx 下原子互斥 (统一锁序 m_apiMtx -> mtx);
	// - 批次中途掉线 (m_bReady=false) 或 API 不可用未处理完的剩余合约重灌回 m_pendingSubs, 绝不静默丢弃;
	//   掉线场景留在 pending 等下次 OnApiReady notify_all 补订, API 空但 m_bReady 残留 true 场景加 200ms 可中断退避防 CPU 忙旋;
	// - 任何 write_log 外部回调均不在 mtx / m_apiMtx 锁内调用。
	while (!m_bStopped.load(std::memory_order_acquire))
	{
		CodeSet batch;
		std::string commodity;
		bool isFuture = false;
		bool needTimeoutLog = false;
		size_t timeoutPendingCount = 0;
		bool hasBatch = false;
		{
			std::unique_lock<std::mutex> lck(mtx);
			const bool signaled = cv.wait_for(lck, std::chrono::seconds(60), [this] {
				return m_bStopped.load(std::memory_order_acquire) ||
					(m_bReady.load(std::memory_order_acquire) && !m_pendingSubs.empty());
			});
			if (m_bStopped.load(std::memory_order_acquire))
				return;
			if (!signaled)
			{
				// OnApiReady 未到: 保留 m_pendingSubs 继续等, 出锁后再打日志, 不持 mtx 调外部回调
				if (!m_subTimeoutLogged && !m_pendingSubs.empty())
				{
					m_subTimeoutLogged = true;
					needTimeoutLog = true;
					timeoutPendingCount = m_pendingSubs.size();
				}
			}
			else if (!m_pendingSubs.empty())
			{
				m_subTimeoutLogged = false;
				batch.swap(m_pendingSubs);
				commodity = m_strCommodity;
				isFuture = m_isFuture;
				hasBatch = true;
			}
		}

		if (needTimeoutLog)
			write_log(m_Sink, LL_ERROR, "[ParserEsunny] Subscribe waiting OnApiReady over 60s, keep pending and wait (pending={})", timeoutPendingCount);
		if (!hasBatch)
			continue;

		auto commLow = StrUtil::split(commodity, "|");
		for (auto& c : commLow)
			std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });

		std::vector<std::string> whitelistSkipped;
		bool requeueAndStopBatch = false;
		bool requeueBackoffNeeded = false;
		size_t requeueCount = 0;

		for (auto bit = batch.begin(); bit != batch.end(); ++bit)
		{
			if (m_bStopped.load(std::memory_order_acquire))
				return;

			const std::string sym = *bit;
			size_t nPos = sym.find('.');
			if (nPos == std::string::npos)
			{
				write_log(m_Sink, LL_WARN, "[ParserEsunny] Invalid contract code {}, skip", sym);
				continue;
			}
			std::string strExchange = sym.substr(0, nPos);
			std::string strCode = sym.substr(nPos + 1);
			std::string zceExch = mapExchgForQuote(strExchange);
			if (zceExch.empty())
			{
				write_log(m_Sink, LL_WARN, "[ParserEsunny] Exchange {} not supported yet, skip {}", strExchange, sym);
				continue;
			}

			std::string sProduct, sCode;
			if (!splitContractCode(strCode, sProduct, sCode))
			{
				write_log(m_Sink, LL_WARN, "[ParserEsunny] Invalid contract code {}, skip", sym);
				continue;
			}
			std::string sProductLow = sProduct;
			std::transform(sProductLow.begin(), sProductLow.end(), sProductLow.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
			if (std::count(commLow.begin(), commLow.end(), sProductLow) == 0)
			{
				whitelistSkipped.push_back(sym);
				continue;
			}

			std::string subProduct = zceExch + (isFuture ? "|F|" : "|O|");
			std::string sProductUp = sProduct;
			std::transform(sProductUp.begin(), sProductUp.end(), sProductUp.begin(), [](unsigned char ch) { return (char)std::toupper(ch); });
			subProduct += sProductUp + "|" + sCode;

			bool doSub = false;
			bool needRequeue = false;
			bool apiNullWhileReady = false;
			int ret = -1;
			{
				std::lock_guard<std::mutex> apiLock(m_apiMtx);
				{
					std::lock_guard<std::mutex> subLock(mtx);
					if (m_bStopped.load(std::memory_order_acquire))
					{
						// 停机中不再订阅, 退出由外层循环/检查处理
					}
					else if (!m_bReady.load(std::memory_order_acquire) || m_pUserAPI == nullptr)
					{
						needRequeue = true; // 掉线或 API 未就绪: 当前及剩余合约全部回灌 pending
						apiNullWhileReady = (m_pUserAPI == nullptr);
					}
					else if (m_filterSubs.find(sym) != m_filterSubs.end())
					{
						// 与 m_apiMtx 互斥保证: 若 unsubscribe 已先持 m_apiMtx 删表+UnSubscribe, 这里必查不到而跳过;
						// 若这里先持 m_apiMtx 查到并 Subscribe, unsubscribe 随后拿 m_apiMtx 必再发 UnSubscribe 抵消 —— 最终绝不残留退订合约
						doSub = true;
					}
				}
				if (doSub)
					ret = m_pUserAPI->Subscribe(subProduct.c_str());
			}

			if (doSub)
			{
				if (ret != 0)
					write_log(m_Sink, LL_ERROR, "[ParserEsunny] Esunny Market Subscribe Failed, ContractCode:{}, errCode:{}", subProduct, ret);
				else
					write_log(m_Sink, LL_INFO, "[ParserEsunny] Esunny Market Subscribe Success, ContractCode:{}", subProduct);
			}

			if (needRequeue)
			{
				// 锁内收集当前迭代器及后续所有仍在 m_filterSubs 的合约重灌 m_pendingSubs (当前 sym 尚未订阅也包含在内)
				{
					std::lock_guard<std::mutex> lock(mtx);
					for (auto rit = bit; rit != batch.end(); ++rit)
					{
						if (m_filterSubs.find(*rit) != m_filterSubs.end())
							requeueCount += (m_pendingSubs.insert(*rit).second ? 1u : 0u);
					}
				}
				requeueAndStopBatch = true;
				requeueBackoffNeeded = apiNullWhileReady;
				break;
			}
		}

		if (!whitelistSkipped.empty())
		{
			std::string sample;
			const size_t show_n = std::min<size_t>(whitelistSkipped.size(), 10);
			for (size_t i = 0; i < show_n; i++)
			{
				if (i) sample += ",";
				sample += whitelistSkipped[i];
			}
			write_log(m_Sink, LL_WARN,
				"[ParserEsunny] {} contract(s) skipped by commodity whitelist (whitelist='{}', sample: {})",
				whitelistSkipped.size(), commodity, sample);
		}

		if (requeueAndStopBatch)
		{
			if (m_bStopped.load(std::memory_order_acquire))
				return;
			write_log(m_Sink, LL_WARN, "[ParserEsunny] Subscribe batch interrupted (not ready or API unavailable), re-queued {} remaining contracts back to pending", requeueCount);
			if (requeueBackoffNeeded)
			{
				// 防 m_bReady==true 但 m_pUserAPI==nullptr 时 cv.wait_for 谓词立即满足造成 100% CPU 忙旋
				std::unique_lock<std::mutex> lk(mtx);
				cv.wait_for(lk, std::chrono::milliseconds(200), [this] { return m_bStopped.load(std::memory_order_acquire); });
			}
		}
	}
}

void ParserEsunny::subscribe(const CodeSet& vecSymbols)
{
	bool threadStartFailed = false;
	{
		std::lock_guard<std::mutex> lock(mtx);
		if (m_bStopped.load(std::memory_order_acquire))
			return;
		m_filterSubs.insert(vecSymbols.begin(), vecSymbols.end());
		m_pendingSubs.insert(vecSymbols.begin(), vecSymbols.end());
		if (!m_subThread.joinable())
		{
			try
			{
				m_subThread = std::thread(&ParserEsunny::DoSubscribeMD, this);
			}
			catch (const std::exception&)
			{
				// 线程创建失败不抛出引擎栈, 保留 m_pendingSubs 待下次 subscribe 重试
				threadStartFailed = true;
			}
		}
		cv.notify_all();
	}
	if (threadStartFailed)
		write_log(m_Sink, LL_ERROR, "[ParserEsunny] Failed to start subscribe worker thread, pending symbols retained for retry");
}

void ParserEsunny::unsubscribe(const CodeSet& vecSymbols)
{
	// 统一锁序 m_apiMtx -> mtx: 把「从 m_filterSubs/m_pendingSubs 删除」与「SDK UnSubscribe」放进同一个 m_apiMtx 临界区,
	// 与 worker 的「查 m_filterSubs + Subscribe」互斥, 消除退订后又被并发订回且永不纠正的竞态。
	// 所有 write_log 日志统一收集结果后在锁外输出。
	struct UnsubResult { std::string label; int ret; bool isWarnSkip; std::string exch; };
	std::vector<UnsubResult> results;

	{
		std::lock_guard<std::mutex> apiLock(m_apiMtx);
		{
			std::lock_guard<std::mutex> lock(mtx);
			for (const auto& sym : vecSymbols)
			{
				m_pendingSubs.erase(sym);
				m_filterSubs.erase(sym);
			}
		}

		const bool canCallSdk = (m_pUserAPI != nullptr && !m_bStopped.load(std::memory_order_acquire));
		for (const auto& sym : vecSymbols)
		{
			size_t nPos = sym.find('.');
			if (nPos == std::string::npos)
			{
				results.push_back({ sym, 0, true, "" });
				continue;
			}
			std::string strExchange = sym.substr(0, nPos);
			std::string strCode = sym.substr(nPos + 1);
			std::string zceExch = mapExchgForQuote(strExchange);
			if (zceExch.empty())
			{
				results.push_back({ sym, 0, true, strExchange });
				continue;
			}
			std::string sProd, sMonth;
			if (!splitContractCode(strCode, sProd, sMonth))
			{
				results.push_back({ sym, 0, true, "" });
				continue;
			}
			if (!canCallSdk)
				continue;

			std::string subProduct = zceExch + (m_isFuture ? "|F|" : "|O|");
			std::transform(sProd.begin(), sProd.end(), sProd.begin(), [](unsigned char ch) { return (char)std::toupper(ch); });
			subProduct += sProd + "|" + sMonth;
			int ret = m_pUserAPI->UnSubscribe(subProduct.c_str());
			results.push_back({ subProduct, ret, false, "" });
		}
	}

	for (const auto& r : results)
	{
		if (r.isWarnSkip)
		{
			if (!r.exch.empty())
				write_log(m_Sink, LL_WARN, "[ParserEsunny] unsubscribe: exchange {} not supported yet, skip {}", r.exch, r.label);
		}
		else if (r.ret != 0)
		{
			write_log(m_Sink, LL_ERROR, "[ParserEsunny] Market UnSubscribe Failed, ContractCode:{}, errCode:{}", r.label, r.ret);
		}
	}
}

bool ParserEsunny::isConnected()
{
	//真实连接语义: API对象存在且OnApiReady已触发; 加 m_apiMtx 读指针消除与 disconnect 销毁的数据竞争
	std::lock_guard<std::mutex> apiLock(m_apiMtx);
	return m_pUserAPI != nullptr && m_bReady.load(std::memory_order_acquire);
}

bool ParserEsunny::parseQuoteTimestamp(const char* raw, size_t rawLen, uint32_t& outDate, uint32_t& outTime, uint32_t& outHhmm)
{
	// 复核修正 (P1-3): 严格校验固定宽度 "YYYY-MM-DD HH:MM:SS[.ms]" 格式, 防非补零日期/非3位毫秒导致
	// action_time/100000 算错 HHMM (如 1位毫秒 .5 原会算成 00:21) 进而污染 calcTradingDate 与 volume 基线。
	if (!raw || rawLen == 0)
		return false;
	std::string_view sv(raw, rawLen);
	const size_t b = sv.find_first_not_of(" \t");
	if (b == std::string_view::npos)
		return false;
	const size_t e = sv.find_last_not_of(" \t");
	sv = sv.substr(b, e - b + 1);
	if (sv.size() < 19)
		return false;
	if (sv[4] != '-' || sv[7] != '-' || sv[10] != ' ' || sv[13] != ':' || sv[16] != ':')
		return false;
	auto digits = [&](size_t pos, size_t n) -> bool {
		for (size_t i = 0; i < n; ++i)
		{
			const char ch = sv[pos + i];
			if (ch < '0' || ch > '9') return false;
		}
		return true;
	};
	if (!digits(0, 4) || !digits(5, 2) || !digits(8, 2) || !digits(11, 2) || !digits(14, 2) || !digits(17, 2))
		return false;

	const uint32_t year = (uint32_t)strtoul(std::string(sv.substr(0, 4)).c_str(), nullptr, 10);
	const uint32_t mon = (uint32_t)strtoul(std::string(sv.substr(5, 2)).c_str(), nullptr, 10);
	const uint32_t day = (uint32_t)strtoul(std::string(sv.substr(8, 2)).c_str(), nullptr, 10);
	const uint32_t hh = (uint32_t)strtoul(std::string(sv.substr(11, 2)).c_str(), nullptr, 10);
	const uint32_t mm = (uint32_t)strtoul(std::string(sv.substr(14, 2)).c_str(), nullptr, 10);
	const uint32_t ss = (uint32_t)strtoul(std::string(sv.substr(17, 2)).c_str(), nullptr, 10);
	if (year < 1970 || year > 2999 || mon < 1 || mon > 12 || day < 1 || day > 31 || hh > 23 || mm > 59 || ss > 60)
		return false;

	uint32_t ms = 0;
	if (sv.size() > 19)
	{
		if (sv[19] != '.')
			return false;
		const std::string_view frac = sv.substr(20);
		if (frac.empty())
			return false;
		for (char ch : frac)
			if (ch < '0' || ch > '9') return false;
		// 不足 3 位右侧补 '0' (如 .5 -> 500ms, .50 -> 500ms), 超 3 位截断到毫秒 (如 .5000 -> 500ms)
		char msBuf[4] = { '0', '0', '0', '\0' };
		const size_t copyN = std::min<size_t>(frac.size(), 3);
		for (size_t i = 0; i < copyN; ++i) msBuf[i] = frac[i];
		ms = (uint32_t)strtoul(msBuf, nullptr, 10);
	}

	outDate = year * 10000u + mon * 100u + day;
	outTime = (uint32_t)(((uint64_t)(hh * 100u + mm) * 100u + ss) * 1000u + ms);
	outHhmm = hh * 100u + mm;
	return true;
}

