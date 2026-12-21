/*!
 * \file TraderAdapter.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once

#include "../Includes/ExecuteDefs.h"
#include "../Includes/FasterDefs.h"
#include "../Includes/ITraderApi.h"
#include "../Share/BoostFile.hpp"
#include "../Share/StdUtils.hpp"
#include "../Share/SpinMutex.hpp"

#include <cstdint>
#include <unordered_map>
#include <utility>
#include <deque>

NS_WTP_BEGIN
class WTSVariant;
class ActionPolicyMgr;
class WTSContractInfo;
class WTSCommodityInfo;
class WtLocalExecuter;
class EventNotifier;

class ITrdNotifySink;

typedef std::function<void(const char*, bool, double, double, double, double)> FuncEnumChnlPosCallBack;

class TraderAdapter : public ITraderSpi
{
public:
	TraderAdapter(EventNotifier* caster = NULL);
	~TraderAdapter();

	typedef enum tagAdapterState
	{
		AS_NOTLOGIN,		//未登录
		AS_LOGINING,		//正在登录
		AS_LOGINED,			//已登录
		AS_LOGINFAILED,		//登录失败
		AS_POSITION_QRYED,	//仓位已查
		AS_ORDERS_QRYED,	//订单已查
		AS_TRADES_QRYED,	//成交已查
		AS_ALLREADY			//全部就绪
	} AdapterState;

	typedef struct _PosItem
	{
		//多仓数据
		double	l_newvol;
		double	l_newavail;
		double	l_prevol;
		double	l_preavail;

		//空仓数据
		double	s_newvol;
		double	s_newavail;
		double	s_prevol;
		double	s_preavail;

		_PosItem()
		{
			memset(this, 0, sizeof(_PosItem));
		}

		double total_pos(bool isLong = true) const
		{
			if (isLong)
				return l_newvol + l_prevol;
			else
				return s_newvol + s_prevol;
		}

		double avail_pos(bool isLong = true) const
		{
			if (isLong)
				return l_newavail + l_preavail;
			else
				return s_newavail + s_preavail;
		}

	} PosItem;

	typedef struct _RiskParams
	{
		uint32_t	_order_times_boundary;
		uint32_t	_order_stat_timespan;
		uint32_t	_order_total_limits;

		uint32_t	_cancel_times_boundary;
		uint32_t	_cancel_stat_timespan;
		uint32_t	_cancel_total_limits;

		// 2026-11-27: exclusion self-heal — after a contract is excluded by
		// the risk rules above, it re-enters automatically once this many
		// seconds have passed (0 = legacy permanent exclusion).  A permanent
		// exclusion turned a one-off cancel storm (e.g. missing cancel acks
		// on an unreliable gateway) into a whole-day quoting outage.
		uint32_t	_exclude_cooldown_sec;

		_RiskParams()
		{
			memset(this, 0, sizeof(_RiskParams));
		}
	} RiskParams;

public:
	bool init(const char* id, WTSVariant* params, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr);
	bool initExt(const char* id, ITraderApi* api, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr);

	void release();

	bool run();

	inline const char* id() const{ return _id.c_str(); }

	AdapterState state() const{ return _state; }

	void addSink(ITrdNotifySink* sink)
	{
		_sinks.insert(sink);
	}

	inline bool isReady() const { return _state == AS_ALLREADY; }

	void queryFund();

private:
	uint32_t doEntrust(WTSEntrust* entrust);
	bool	doCancel(WTSOrderInfo* ordInfo);

	struct QuotePairRecord
	{
		uint64_t	pairKey = 0;
		std::string	stdCode;
		std::string	quoteEntrustID;
		WTSContractInfo* contract = NULL;
		uint32_t	bidLocalId = 0;
		uint32_t	askLocalId = 0;
		double		bidRemaining = 0;
		double		askRemaining = 0;
		bool		bidTerminal = false;
		bool		askTerminal = false;
		bool		bidRolledBack = false;
		bool		askRolledBack = false;
		bool		bidRejectNotified = false;
		bool		askRejectNotified = false;
		bool		cancelInFlight = false;
		uint64_t	cancelAttempt = 0;
		uint64_t	cancelGen = 0;		// P1.1: 状态代次，拒单/终态/新尝试均递增，防锁外 ABA 覆写
		bool		isRfqResponse = false;
		char		rfqId[64] = { 0 };
	};

	std::pair<uint32_t, uint32_t> submitQuotePair(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, WTSContractInfo* cInfo, const char* rfqId);
	bool doQuoteCancel(uint64_t pairKey, bool forceAttempt);
	void rollbackQuoteLeg(uint32_t localid, double remaining);
	// 报价腿剩余量单源更新：锁内更新 remaining/terminal 并算带符号差值，锁外同步 updateUndone
	void applyQuoteLegRemaining(uint32_t localid, double newRemaining, bool terminal);
	void handleQuoteCancelReject(uint32_t localid, uint64_t pairKey);
	bool isQuoteLocalId(uint32_t localid, uint64_t* pairKey = NULL) const;

	inline void	printPosition(const char* stdCode, const PosItem& pItem);

	inline WTSContractInfo* getContract(const char* stdCode);
	inline WTSCommodityInfo* getCommodify(const char* stdCommID);

	const RiskParams* getRiskParams(const char* stdCode) const;

	void initSaveData();

	inline void	logTrade(uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo);
	inline void	logOrder(uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo);

	void	saveData(WTSArray* ayFunds = NULL);

	inline void updateUndone(const char* stdCode, double qty, bool bOuput = true);

public:
	double getPosition(const char* stdCode, bool bValidOnly, int32_t flag = 3);
	OrderMap* getOrders(const char* stdCode);
	double getUndoneQty(const char* stdCode)
	{
		auto it = _undone_qty.find(stdCode);
		if (it != _undone_qty.end())
			return it->second;

		return 0;
	}

	void enumPosition(FuncEnumChnlPosCallBack cb);

	uint32_t openLong(const char* stdCode, double price, double qty, int flag, WTSContractInfo* cInfo = NULL);
	uint32_t openShort(const char* stdCode, double price, double qty, int flag, WTSContractInfo* cInfo = NULL);
	uint32_t closeLong(const char* stdCode, double price, double qty, bool isToday, int flag, WTSContractInfo* cInfo = NULL);
	uint32_t closeShort(const char* stdCode, double price, double qty, bool isToday, int flag, WTSContractInfo* cInfo = NULL);
	
	OrderIDs buy(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo = NULL);
	OrderIDs sell(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo = NULL);
	
	// 双边报价接口：返回真实 {bidLocalId, askLocalId}。本地提交是
	// all-or-none；同步失败返回 {0,0}。
	std::pair<uint32_t, uint32_t> quote(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, int flag, WTSContractInfo* cInfo = NULL);

	// 询价回应报价接口（2026-12-21 P1）：携带柜台原始询价号 rfqId（BT_FORQUOTE）。
	// 柜台未覆写 ITraderApi::quoteInsertRfq（默认 -1）时失败关闭，返回 {0,0}。
	std::pair<uint32_t, uint32_t> quoteRfq(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, const char* rfqId, WTSContractInfo* cInfo = NULL);
	
	bool	cancel(uint32_t localid);
	OrderIDs cancel(const char* stdCode, bool isBuy, double qty = 0);
	bool	cancelQuote(uint32_t localid);
	// P1.1: 查询报价腿所属 pair 的撤单是否仍在途（区分 AlreadyPending 与同步失败）
	bool	isQuoteCancelInFlight(uint32_t localid);

	// 撤销某合约全部活委托(从UFT移植)
	OrderIDs cancelAll(const char* stdCode);

	inline bool	isTradeEnabled(const char* stdCode) const;

	bool	checkCancelLimits(const char* stdCode);
	bool	checkOrderLimits(const char* stdCode);

	bool	checkSelfMatch(const char* stdCode, WTSTradeInfo* tInfo);

	inline	bool isSelfMatched(const char* stdCode)
	{
		//如果忽略自成交，则直接返回false
		if (_ignore_sefmatch)
			return false;

		auto it = _self_matches.find(stdCode);
		return it != _self_matches.end();
	}

public:
	//////////////////////////////////////////////////////////////////////////
	//ITraderSpi接口
	virtual void handleEvent(WTSTraderEvent e, int32_t ec) override;

	virtual void onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate) override;

	virtual void onLogout() override;

	virtual void onRspEntrust(WTSEntrust* entrust, WTSError *err) override;

	virtual void onRspAccount(WTSArray* ayAccounts) override;

	virtual void onRspPosition(const WTSArray* ayPositions) override;

	virtual void onRspOrders(const WTSArray* ayOrders) override;

	virtual void onRspTrades(const WTSArray* ayTrades) override;

	virtual void onPushOrder(WTSOrderInfo* orderInfo) override;

	virtual void onPushTrade(WTSTradeInfo* tradeRecord) override;

	virtual void onPushQuote(WTSEntrust* quoteInfo) override;

	virtual void onTraderError(WTSError* err, void* pData = NULL) override;

	virtual void onRtnRfq(const WTSRfqInfo* rfq) override;

	virtual IBaseDataMgr* getBaseDataMgr() override;

	virtual void handleTraderLog(WTSLogLevel ll, const char* message) override;

private:
	WTSVariant*			_cfg;
	std::string			_id;
	std::string			_order_pattern;

	uint32_t			_trading_day;

	ITraderApi*			_trader_api;
	FuncDeleteTrader	_remover;
	AdapterState		_state;

	EventNotifier*		_notifier;

	wt_hashset<ITrdNotifySink*>	_sinks;

	IBaseDataMgr*		_bd_mgr;
	ActionPolicyMgr*	_policy_mgr;

	wt_hashmap<std::string, PosItem> _positions;

	// ② (live-pressure-test) closeable-qty reservations: decrement at order
	// placement (reserve-on-place), restore on entrust-failure / first-push
	// cancel; the first order push skips already-reserved ids. Cleared on
	// broker position snapshots (authoritative availability).
	struct CloseReserve
	{
		std::string	code;
		bool		isLong = false;
		bool		isToday = false;
		double		qtyPre = 0;
		double		qtyNew = 0;
	};
	wt_hashmap<uint32_t, CloseReserve>	_closeReserved;

	void reserveClose(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid);
	void restoreCloseReservation(uint32_t localid);

	SpinMutex	_mtx_orders;
	OrderMap*	_orders;

	// 撤单被拒契约（2026-12-20）：本通道已见终态的 localid 有界记忆。
	// 终态单在 onPushOrder 中会被移出 _orders（!isAlive() 即 remove），
	// 若无此记忆，「已终态不能再撤」的撤单被拒在适配器侧会退化成 UNKNOWN。
	mutable SpinMutex		_mtx_terminal;
	std::deque<uint32_t>	_terminal_fifo;
	wt_hashset<uint32_t>	_terminal_localids;

	// 询价通知（RFQ，2026-12-21 P1）：有界去重记忆（容量 4096，跨交易日清理）
	mutable SpinMutex		_mtx_rfq;
	std::deque<std::string>	_rfq_fifo;
	wt_hashset<std::string>	_rfq_seen;

	// 实时成交去重（2026-12-21 P2）：(tradingDay|exchg|tradeID) 有界 FIFO（容量 8192），
	// 仅作用于 onPushTrade，不影响 onRspTrades 登录快照补账。
	mutable SpinMutex		_mtx_trade_dedup;
	std::deque<std::string>	_trade_fifo;
	wt_hashset<std::string>	_trade_seen;

	void	markTerminal(uint32_t localid);
	bool	isTerminalSeen(uint32_t localid) const;

	// 撤单被拒的统一处置（onTraderError 入口调用，柜台无关）
	void	handleCancelReject(WTSEntrustAction* action);

	// Broker-neutral quote pair state. SDK-specific Ref/SysID mappings stay in
	// the trader plugin and are deliberately absent from this record.
	mutable SpinMutex	_mtx_quotes;
	std::unordered_map<uint64_t, QuotePairRecord>	_quotePairs;
	std::unordered_map<uint32_t, uint64_t>		_quoteLegs;
	wt_hashset<std::string> _orderids;	//主要用于标记有没有处理过该订单

	wt_hashmap<std::string, std::string>		_trade_refs;	//用于记录成交单和订单的匹配
	wt_hashset<std::string>					_self_matches;	//自成交的合约

	/*
	 *	By Wesley @ 2023.03.16
	 *	加一个控制，这样自成交发生以后，还可以恢复交易
	 */
	bool			_ignore_sefmatch;		//忽略自成交限制

	wt_hashmap<std::string, double> _undone_qty;	//未完成数量

	typedef WTSHashMap<std::string>	TradeStatMap;
	TradeStatMap*	_stat_map;	//统计数据

	//这两个缓存时间内的容器,主要是为了控制瞬间流量而设置的
	typedef std::vector<uint64_t> TimeCacheList;
	typedef wt_hashmap<std::string, TimeCacheList> CodeTimeCacheMap;
	CodeTimeCacheMap	_order_time_cache;	//下单时间缓存
	CodeTimeCacheMap	_cancel_time_cache;	//撤单时间缓存

	//如果被风控了,就会进入到排除队列
	// 2026-11-27: code -> exclusion timestamp (ms); isExcluded() re-admits the
	// contract after RiskParams::_exclude_cooldown_sec (0 = permanent, legacy).
	mutable wt_hashmap<std::string, uint64_t>	_exclude_codes;

	bool isExcluded(const char* stdCode) const;
	
	typedef wt_hashmap<std::string, RiskParams>	RiskParamsMap;
	RiskParamsMap	_risk_params_map;
	bool			_risk_mon_enabled;

	bool			_save_data;	//是否保存交易日志
	BoostFilePtr	_trades_log;		//交易数据日志
	BoostFilePtr	_orders_log;		//订单数据日志
	std::string		_rt_data_file;		//实时数据文件
};

typedef std::shared_ptr<TraderAdapter>				TraderAdapterPtr;
typedef wt_hashmap<std::string, TraderAdapterPtr>	TraderAdapterMap;


//////////////////////////////////////////////////////////////////////////
//TraderAdapterMgr
class TraderAdapterMgr : private boost::noncopyable
{
public:
	void	release();

	void	run();

	const TraderAdapterMap& getAdapters() const { return _adapters; }

	TraderAdapterPtr getAdapter(const char* tname);

	bool	addAdapter(const char* tname, TraderAdapterPtr& adapter);

	void	refresh_funds();

private:
	TraderAdapterMap	_adapters;
};

NS_WTP_END
