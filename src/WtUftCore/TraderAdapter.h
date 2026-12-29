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
#include <atomic>
#include <functional>

#include "../Includes/FasterDefs.h"
#include "../Includes/ITraderApi.h"
#include "../Share/BoostFile.hpp"
#include "../Share/StdUtils.hpp"
#include "../Includes/WTSCollection.hpp"
#include "../Share/SpinMutex.hpp"
#include "CloseFreezeLedger.h"
#include "TradeIdDedup.h"
#include <mutex>
#include <deque>
#include <utility>

NS_WTP_BEGIN
class WTSVariant;
class WTSContractInfo;
class WTSCommodityInfo;
class ITrdNotifySink;
class ActionPolicyMgr;

typedef std::vector<uint32_t> OrderIDs;
typedef WTSMap<uint32_t> OrderMap;

class TraderAdapter : public ITraderSpi
{
public:
	TraderAdapter();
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

	AdapterState state() const{ return _state.load(); }

	void addSink(ITrdNotifySink* sink)
	{
		if (!sink) return;
		std::lock_guard<std::mutex> lk(_sinks_mtx);
		_sinks.insert(sink);
	}

	// F2: 支持 context 析构/停机关闭时摘除 sink, 防 _sinks 残留悬垂指针
	void removeSink(ITrdNotifySink* sink)
	{
		std::lock_guard<std::mutex> lk(_sinks_mtx);
		_sinks.erase(sink);
	}

private:
	uint32_t doEntrust(WTSEntrust* entrust, const char* stdCodeKey = nullptr);
	void snapshotOrCopySinks(std::vector<ITrdNotifySink*>& out) const;
	std::vector<ITrdNotifySink*> snapshotSinks() const;
	uint32_t parseLocalIdFromTag(const char* usertag) const;
	void reserveUndoneForOrder(uint32_t localid, const char* stdCode, double qty);
	// 以下两个为锁内叶子 helper: 调用方须已持 _mtx_pos (非递归锁, 内部绝不加锁/调回调)
	void reserveUndoneLocked(uint32_t localid, const char* stdCode, double qty);
	double deductUndoneForOrderLocked(uint32_t localid, double max_qty);
	bool markRejectNotifiedOnce(uint32_t localid);
	bool isRejectNotified(uint32_t localid) const;
	void notifyRejectEntrustOnce(uint32_t localid, const std::string& stdCode, double qty, bool isCloseOrder, const char* msg);
	// 复核加固: 拒单统一串行发射器 (单 drainer FIFO: highQ=on_entrust(false), normalQ=伴生 on_order; 不持锁跨 sink 回调, 重入只入队不死锁)
	void emitRejectEvents(uint32_t localid, bool withEntrust, bool withOrder, const std::string& stdCode, const char* entrustMsg,
		const char* orderCode, bool orderIsLong, uint32_t orderOffset, double orderTotalQty, double orderLeftQty, double orderPrice, bool orderCanceled);
	void drainRejectQueue();
	std::string normalizeOrderKey(const char* stdCode);	//统一 normKey (与 doEntrust 预留键一致)
	std::pair<uint32_t, uint32_t> doQuoteEntrust(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* stdCodeKey = nullptr);
	bool	doCancel(WTSOrderInfo* ordInfo);

	inline void	printPosition(const char* stdCode, const PosItem& pItem);

	inline WTSContractInfo* getContract(const char* stdCode);

	inline void updateUndone(const char* stdCode, double qty);

	// F-core(2026-09-04): 平仓可平量 预扣/归还 辅助 —— 下单即预扣, 桥接
	// "报单→柜台首笔推送" 的缓存冻结窗口(该窗口内柜台冻结尚未反映到 PosItem,
	// 同 burst 多档平仓拆分按旧快照 sizing 会并发超卖 → CTP-50/51 拒单风暴)。
	// 语义与 onPushOrder 首推送扣减/撤单归还完全对齐:
	//   平今→只动 newavail; 平昨→先 preavail、溢出动 newavail (预扣);
	//   归还反向: preavail 加回到 prevol 封顶、溢出加 newavail。
	static void deductCloseAvail(PosItem& pItem, bool isLong, bool isToday, double qty);
	// F-core v3.1 C4: 归还一律钳制(newavail<=newvol / preavail<=prevol); 返回 true = 发生钳制
	static bool restoreCloseAvail(PosItem& pItem, bool isLong, bool isToday, double qty);

	// F-core v3.1 C2/C3: 平仓预冻结与按台账 exactly-once 归还
	void freezeCloseAvail(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid);
	bool releaseCloseAvail(uint32_t localid, bool silentMiss = false);

	// F-core v3.1 E(D-batch-E): 平仓异常(拒单/台账未命中/归还钳制) -> 节流重查持仓再基线
	void requestPosRefresh(const char* reason);

	// F-core v3.1 D(方案1/2): 持仓/未完成量账本串行化
	//   SpinMutex 短临界区; 全部为叶子函数(不调用回调/API), 无递归加锁;
	//   下单拆分改读"快照"(锁内拷贝, 锁外发单), 回调遍历同样先快照后回调
	void updateUndoneLocked(const char* stdCode, double qty);
	void freezeCloseAvailLocked(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid);
	PosItem getPosSnapshot(const char* stdCode);
	void deductCloseAvailByCode(const char* stdCode, bool isLong, bool isToday, double qty);
	// F-core v3.2 修复(2026-09-13): _known_localids 因 P1 变为跨线程(发单线程写 / 回报线程读)
	//   -> 读写统一走短锁(叶子函数), 杜绝 wt_hashset 并发 insert/find(rehash) 的 UB
	void markKnownLocalId(uint32_t localid);
	bool isKnownLocalId(uint32_t localid) const;

	const RiskParams* getRiskParams(const char* stdCode);

public:
	double	getPosition(const char* stdCode, bool bValidOnly, int32_t flag = 3);
	double	enumPosition(const char* stdCode = "");
	OrderMap* getOrders(const char* stdCode);
	inline double getUndoneQty(const char* stdCode)
	{
		if (!stdCode || !*stdCode)
			return 0;
		const std::string keyNorm = normalizeOrderKey(stdCode); // 复核修正: 先规范化为与预留/回放一致的键 (锁外解析, 不在 _mtx_pos 内调外部 bd_mgr)
		SpinLock lock(_mtx_pos);
		auto it = _undone_qty.find(keyNorm);
		if (it != _undone_qty.end())
			return it->second;

		return 0;
	}

	// F-core v3.2 E④(2026-09-13 修订): 周期再基线改由 **tick 入口** 驱动
	//   (原 piggyback onPushOrder 在停报/无推送期间失效, 恰是需要自愈的场景);
	//   引擎每 tick 调用, 内部仅一次时间比较, 10min 到点才发 queryPositions
	void onTickPiggyback();

	uint32_t getInfos(const char* stdCode);

	OrderIDs buy(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo = NULL);
	OrderIDs sell(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo = NULL);

	/*
	 *	下单接口: 开多
	 *	
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	uint32_t openLong(const char* stdCode, double price, double qty, int flag);

	/*
	 *	下单接口: 开空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	uint32_t openShort(const char* stdCode, double price, double qty, int flag);

	/*
	 *	下单接口: 平多
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	uint32_t closeLong(const char* stdCode, double price, double qty, bool isToday, int flag);

	/*
	 *	下单接口: 平空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	uint32_t closeShort(const char* stdCode, double price, double qty, bool isToday, int flag);
	
	/*
	 *	做市双边报价接口
	 *
	 *	@stdCode	合约代码
	 *	@bidPrice	买价
	 *	@bidQty		买量
	 *	@askPrice	卖价
	 *	@askQty		卖量
	 *	@flag		下单标志, 0=normal
	 *	@return		双腿本地单号对 {bidLocalId, askLocalId} (失败 {0,0}, 两腿独立 localid)
	 *
	 *	实现走 ITraderApi::quoteInsert 抽象, 由 broker 适配层映射到具体协议
	 *	(CTP -> ReqQuoteInsert; Esunny -> ReqOfferInsertNew). TraderAdapter 不感知 broker 类型.
	 */
	std::pair<uint32_t, uint32_t> quote(const char* stdCode, double bidPrice, double bidQty,
									   double askPrice, double askQty, int flag = 0);

	/*
	 *	撤销做市报价 (走 ITraderApi::quoteAction 抽象)
	 *	@localid	quote 本地单号
	 *	@return		是否成功提交撤单请求
	 */
	bool	cancelQuote(uint32_t localid);

	bool	cancel(uint32_t localid);
	OrderIDs cancelAll(const char* stdCode);

	inline bool	isTradeEnabled(const char* stdCode) const;

	bool	checkCancelLimits(const char* stdCode);
	bool	checkOrderLimits(const char* stdCode);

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

	virtual IBaseDataMgr* getBaseDataMgr() override;

	virtual void handleTraderLog(WTSLogLevel ll, const char* message) override;

private:
	WTSVariant*			_cfg;
	std::string			_id;
	std::string			_order_pattern;

	uint32_t			_trading_day;

	ITraderApi*			_trader_api;
	FuncDeleteTrader	_remover;
	std::atomic<AdapterState>	_state;

	wt_hashset<ITrdNotifySink*>	_sinks;

	IBaseDataMgr*		_bd_mgr;
	ActionPolicyMgr*	_policy_mgr;

	wt_hashmap<std::string, PosItem> _positions;
	// F-core v3.1 C1: 平仓可用量预冻结台账 (可用量 = 柜台基线 - 在途平仓未终态量)
	CloseFreezeLedger _close_freeze;
	// F-core v3.1 D(2026-09-13 复核修订): 持仓/未完成量的跨线程串行化
	//   MdSpi 发单路径(下单即预冻结) 与 TdSpi 回报路径(归还/成交/快照) 并发访问同一容器;
	//   改用项目惯用 SpinMutex + 短临界区(无递归): 所有持锁函数均为叶子函数
	mutable SpinMutex _mtx_pos;

	// F-core v3.1 E: 持仓重查(自愈兜底)节流与计数
	std::atomic<uint64_t>	_pos_refresh_last_ms{ 0 };
	std::mutex	_posRefreshMtx;	///< 上次触发时刻(ms), 0=尚未触发
	std::atomic<uint32_t>	_pos_refresh_count{ 0 };		///< 累计触发次数
	std::atomic<uint32_t>	_pos_refresh_skipped{ 0 };	///< 节流窗口内被跳过次数
	// F-core v3.2 E④(2026-09-13): 周期再基线节拍(piggyback onPushOrder, 10min)
	uint64_t	_pos_refresh_periodic_ms = 0;

	SpinMutex	_mtx_orders;
	OrderMap*	_orders;

	// 撤单被拒契约（2026-12-20）：本通道已见终态的 localid 有界记忆。
	// 终态单在 onPushOrder 中会被移出 _orders（!isAlive() 即 remove），
	// 若无此记忆，「已终态不能再撤」的撤单被拒在适配器侧会退化成 UNKNOWN。
	mutable SpinMutex		_mtx_terminal;
	std::deque<uint32_t>	_terminal_fifo;
	wt_hashset<uint32_t>	_terminal_localids;

	void	markTerminal(uint32_t localid);
	bool	isTerminalSeen(uint32_t localid) const;

	// 撤单被拒的统一处置（onTraderError 入口调用，柜台无关；与 Z1 并存）
	WTSCancelRejectType	handleCancelReject(WTSEntrustAction* action);
	wt_hashset<std::string> _orderids;	//主要用于标记有没有处理过该订单
	// R15-c(2026-09-10): 本进程所下订单的 localid 集合 —— v3.2-P1 起仅 doEntrust/doQuoteEntrust 写入
	// (孤儿成交告警判据: usertag 匹配本通道但不在册 = 幽灵/残留单成交;
	//  不再于登录回放/任意推送写入, 避免幽灵单被误判"已知"而哑火)
	wt_hashset<uint32_t> _known_localids;
	// 2026-10-18: 实时成交去重（交易日|交易所|TradeID）；空 TradeID 不去重
	TradeIdDedup _trade_dedup;
	uint32_t _trade_dedup_date = 0;

	wt_hashmap<std::string, double> _undone_qty;	//未完成数量 (与 _undone_by_lid 同步增减, 防止双扣/多扣)
	// F2: 按 localid 精确未完成台账 (在 _mtx_pos 保护下与 _undone_qty 一起原子增减)
	// value = {stdCodeKey, remaining_qty}; 剩余清零即删条目 -> 后续迟到伪撤/重复终态/Z1 重推扣减恒为 0
	wt_hashmap<uint32_t, std::pair<std::string, double>> _undone_by_lid;

	// 原生 quote 双腿配对跟踪 (仅限 quote 专用路径; 两腿各自独立 localid/UserTag, 共享 quoteEntrustID 一次 quoteAction 撤整对)
	// 锁纪律: _mtx_quotes 临界区只做纯 map 读写, 绝不在持锁期间触碰 _orders 或调用外部 API, 也不与 _mtx_orders 嵌套。
	struct UftQuotePairRec
	{
		uint32_t pairKey = 0;       // = bidLocalId
		uint32_t bidLocalId = 0;
		uint32_t askLocalId = 0;
		std::string stdCode;        // 规范化 fullCode (供 cancelAll 按合约匹配)
		std::string code;           // native code (供 action 构造)
		std::string exchg;          // exchange id
		std::string quoteEntrustID; // 报价对共享 entrustID (插件 quoteAction 按此查私有报价状态)
		bool bidTerminal = false;
		bool askTerminal = false;
	};
	mutable std::mutex _mtx_quotes;
	wt_hashmap<uint32_t, UftQuotePairRec> _quote_pairs_by_key;
	wt_hashmap<uint32_t, uint32_t> _quote_pair_key_by_lid;
	std::atomic<size_t> _quote_tracked_lids_cnt{0};

	// 纯叶子锁内查询: 返回 true 时回填 pairKey (不碰 _orders)
	bool lookupQuotePairKey(uint32_t localid, uint32_t& pairKeyOut) const;
	// onPushOrder 回报驱动腿终态标记; 双腿均终态时清理配对映射防泄漏 (普通单未命中映射直接 no-op)
	void updateQuotePairLegTerminal(uint32_t localid, bool terminal);
	void eraseQuotePairLocked(uint32_t pairKey);

	// F2: 拒单 on_entrust(false) 按 localid 恰好一次记忆 (替代旧「合约 undone==0」伪去重)
	mutable SpinMutex _mtx_reject;
	std::deque<uint32_t> _reject_notified_fifo;
	wt_hashset<uint32_t> _reject_notified_ids;
	std::mutex _rejectQmtx;	//保护拒单发射队列与 _rejectDraining (绝不跨 sink 回调持有)
	std::deque<std::function<void()>> _rejectHighQ;
	std::deque<std::function<void()>> _rejectNormalQ;
	bool _rejectDraining = false;

	mutable std::mutex _sinks_mtx;
	std::atomic<int> _relState{ 0 };	//0=存活, 1=释放中, 2=释放完成 (并发 release 等待完成屏障)
	bool _owns_api = false;	//init 自加载为 true, initExt 外部借用为 false

	typedef WTSHashMap<std::string>	TradeStatMap;
	TradeStatMap*	_stat_map;	//统计数据
	std::mutex	_stat_map_mtx;	//buy/sell 懒创建互斥保护

	//这两个缓存时间内的容器,主要是为了控制瞬间流量而设置的
	typedef std::vector<uint64_t> TimeCacheList;
	typedef wt_hashmap<std::string, TimeCacheList> CodeTimeCacheMap;
	CodeTimeCacheMap	_order_time_cache;	//下单时间缓存
	CodeTimeCacheMap	_cancel_time_cache;	//撤单时间缓存

	//如果被风控了,就会进入到排除队列
	wt_hashset<std::string>	_exclude_codes;

	typedef wt_hashmap<std::string, RiskParams>	RiskParamsMap;
	RiskParamsMap	_risk_params_map;
	bool			_risk_mon_enabled;
};

typedef std::shared_ptr<TraderAdapter>					TraderAdapterPtr;
typedef wt_hashmap<std::string, TraderAdapterPtr>	TraderAdapterMap;


//////////////////////////////////////////////////////////////////////////
//TraderAdapterMgr
class TraderAdapterMgr
{
public:
	void	release();

	void	run();

	const TraderAdapterMap& getAdapters() const { return _adapters; }

	TraderAdapterPtr getAdapter(const char* tname);

	bool	addAdapter(const char* tname, TraderAdapterPtr& adapter);

private:
	TraderAdapterMap	_adapters;
};

NS_WTP_END
