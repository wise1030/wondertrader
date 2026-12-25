/*!
 * \file HftStraContext.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once
#include "ITrdNotifySink.h"
#include <mutex>
#include <vector>
#include "UftDataDefs.h"
#include "../Includes/IUftStraCtx.h"
#include "../Includes/FasterDefs.h"
#include "../Share/fmtlib.h"

#include "../Share/BoostMappingFile.hpp"
typedef std::shared_ptr<BoostMappingFile> BoostMFPtr;

class UftStrategy;

NS_WTP_BEGIN
class WtUftEngine;
class TraderAdapter;
class EventNotifier;  // R1: 告警外发通道 (WtUftRunner 注入, 策略层通过 ctx 获取)

class UftStraContext : public IUftStraCtx, public ITrdNotifySink
{
public:
	UftStraContext(WtUftEngine* engine, const char* name);
	virtual ~UftStraContext();

	void set_strategy(UftStrategy* stra){ _strategy = stra; }
	UftStrategy* get_stragety() { return _strategy; }

	void setTrader(TraderAdapter* trader);
	void detachForShutdown();	// F5: 停机链摘除 sink 并置空 _strategy/_trader/notifier (非虚不改 vtable)

	/// R1: EventNotifier 注入 (WtUftRunner 在创建 ctx 后调用)
	void setEventNotifier(EventNotifier* notifier) { _event_notifier = notifier; }
	/// R1: 获取 EventNotifier (策略层在 on_init 中通过 dynamic_cast 获取)
	EventNotifier* getEventNotifier() const { return _event_notifier; }

public:
	virtual uint32_t id() { return _context_id; }

	virtual void on_init() override;

	virtual void on_tick(const char* code, WTSTickData* newTick) override;

	virtual void on_order_queue(const char* stdCode, WTSOrdQueData* newOrdQue) override;

	virtual void on_order_detail(const char* stdCode, WTSOrdDtlData* newOrdDtl) override;

	virtual void on_transaction(const char* stdCode, WTSTransData* newTrans) override;

	virtual void on_bar(const char* code, const char* period, uint32_t times, WTSBarStruct* newBar) override;

	virtual void on_trade(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price) override;

	virtual void on_order(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled = false) override;

	virtual void on_channel_ready(uint32_t tradingday) override;

	virtual void on_channel_lost() override;

	virtual void on_entrust(uint32_t localid, const char* stdCode, bool bSuccess, const char* message) override;

	virtual void on_cancel_reject(uint32_t localid, const char* stdCode, WTSCancelRejectType type) override;

	virtual void on_position(const char* stdCode, bool isLong, double prevol, double preavail, double newvol, double newavail, uint32_t tradingday) override;

	virtual void on_session_begin(uint32_t uTDate) override;
	virtual void on_session_end(uint32_t uTDate) override;

	virtual void on_params_updated() override;


public:
	//virtual void watch_param(const char* name, const char* val) override;
	//virtual void watch_param(const char* name, double val) override;
	//virtual void watch_param(const char* name, uint32_t val) override;
	//virtual void watch_param(const char* name, uint64_t val) override;
	//virtual void watch_param(const char* name, int32_t val) override;
	//virtual void watch_param(const char* name, int64_t val) override;

	virtual const char*	watch_param(const char* name, const char* initVal = "") override;
	virtual double		watch_param(const char* name, double initVal = 0) override;
	virtual uint32_t	watch_param(const char* name, uint32_t initVal = 0) override;
	virtual uint64_t	watch_param(const char* name, uint64_t initVal = 0) override;
	virtual int32_t		watch_param(const char* name, int32_t initVal = 0) override;
	virtual int64_t		watch_param(const char* name, int64_t initVal = 0) override;

	virtual void commit_param_watcher() override;

	virtual const char*	read_param(const char* name, const char* defVal = "") override;
	virtual double		read_param(const char* name, double defVal = 0) override;
	virtual uint32_t	read_param(const char* name, uint32_t defVal = 0) override;
	virtual uint64_t	read_param(const char* name, uint64_t defVal = 0) override;
	virtual int32_t		read_param(const char* name, int32_t defVal = 0) override;
	virtual int64_t		read_param(const char* name, int64_t defVal = 0) override;

	virtual const char*	sync_param(const char* name, const char* initVal = "", bool bForceWrite = false) override;
	virtual double*		sync_param(const char* name, double initVal = 0, bool bForceWrite = false) override;
	virtual uint32_t*	sync_param(const char* name, uint32_t initVal = 0, bool bForceWrite = false) override;
	virtual uint64_t*	sync_param(const char* name, uint64_t initVal = 0, bool bForceWrite = false) override;
	virtual int32_t*	sync_param(const char* name, int32_t initVal = 0, bool bForceWrite = false) override;
	virtual int64_t*	sync_param(const char* name, int64_t initVal = 0, bool bForceWrite = false) override;

public:
	//////////////////////////////////////////////////////////////////////////
	//IHftStraCtx 接口
	virtual uint32_t stra_get_date() override;
	virtual uint32_t stra_get_time() override;
	virtual uint32_t stra_get_secs() override;

	virtual bool stra_cancel(uint32_t localid) override;

	virtual OrderIDs stra_cancel_all(const char* stdCode) override;

	/*
	 *	下单接口: 买入
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual OrderIDs	stra_buy(const char* stdCode, double price, double qty, int flag = 0) override;

	/*
	 *	下单接口: 卖出
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual OrderIDs	stra_sell(const char* stdCode, double price, double qty, int flag = 0) override;

	/*
	 *	下单接口: 开多
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	virtual uint32_t	stra_enter_long(const char* stdCode, double price, double qty, int flag = 0) override;

	/*
	 *	下单接口: 开空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	virtual uint32_t	stra_enter_short(const char* stdCode, double price, double qty, int flag = 0) override;

	/*
	 *	下单接口: 平多
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual uint32_t	stra_exit_long(const char* stdCode, double price, double qty, bool isToday = false, int flag = 0) override;

	/*
	 *	下单接口: 平空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual uint32_t	stra_exit_short(const char* stdCode, double price, double qty, bool isToday = false, int flag = 0) override;

	virtual WTSCommodityInfo* stra_get_comminfo(const char* stdCode) override;

	virtual WTSKlineSlice* stra_get_bars(const char* stdCode, const char* period, uint32_t count) override;

	virtual WTSTickSlice* stra_get_ticks(const char* stdCode, uint32_t count) override;

	virtual WTSOrdDtlSlice*	stra_get_order_detail(const char* stdCode, uint32_t count) override;

	virtual WTSOrdQueSlice*	stra_get_order_queue(const char* stdCode, uint32_t count) override;

	virtual WTSTransSlice*	stra_get_transaction(const char* stdCode, uint32_t count) override;

	virtual WTSTickData* stra_get_last_tick(const char* stdCode) override;

	virtual void stra_log_info(const char* message) override;
	virtual void stra_log_debug(const char* message) override;
	virtual void stra_log_error(const char* message) override;

	virtual double stra_get_position(const char* stdCode, bool bOnlyValid = false, int32_t iFlag = 3) override;
	virtual double stra_get_local_position(const char* stdCode) override;
	virtual double stra_get_local_posprofit(const char* stdCode) override;
	virtual double stra_get_local_closeprofit(const char* stdCode) override;
	virtual double stra_enum_position(const char* stdCode) override;
	virtual double stra_get_price(const char* stdCode) override;
	virtual double stra_get_undone(const char* stdCode) override;
	virtual uint32_t stra_get_infos(const char* stdCode) override;

	virtual void stra_sub_ticks(const char* stdCode) override;
	virtual void stra_sub_order_details(const char* stdCode) override;
	virtual void stra_sub_order_queues(const char* stdCode) override;
	virtual void stra_sub_transactions(const char* stdCode) override;

	//==========================================================================
	// Market-Making Extensions (做市专用交易接口实现)
	//==========================================================================
	
	/*
	 *	双边报价：同时下买单和卖单
	 *	@return std::pair<bidOrderId, askOrderId>
	 */
	virtual std::pair<uint32_t, uint32_t> stra_quote(const char* stdCode, double bidPrice, double bidQty,
								double askPrice, double askQty, const char* userTag = "") override;

	/*
	 *	撤销双边报价
	 */
	virtual bool		stra_cancel_quote(uint32_t localid) override;

private:
	template<typename... Args>
	void log_debug(const char* format, const Args& ...args)
	{
		std::string buffer = fmtutil::format(format, args...);
		stra_log_debug(buffer.c_str());
	}

	template<typename... Args>
	void log_info(const char* format, const Args& ...args)
	{
		std::string buffer = fmtutil::format(format, args...);
		stra_log_info(buffer.c_str());
	}

	template<typename... Args>
	void log_error(const char* format, const Args& ...args)
	{
		std::string buffer = fmtutil::format(format, args...);
		stra_log_error(buffer.c_str());
	}

private:
	typedef struct _PosBlkPair
	{
		uft::PositionBlock*	_block;
		BoostMFPtr			_file;
		SpinMutex			_mutex;

		_PosBlkPair()
		{
			_block = NULL;
			_file = NULL;
		}

	} PosBlkPair;

	typedef struct _OrdBlkPair
	{
		uft::OrderBlock*	_block;
		BoostMFPtr			_file;
		SpinMutex			_mutex;

		_OrdBlkPair()
		{
			_block = NULL;
			_file = NULL;
		}

	} OrdBlkPair;

	typedef struct _TrdBlkPair
	{
		uft::TradeBlock*	_block;
		BoostMFPtr			_file;
		SpinMutex			_mutex;

		_TrdBlkPair()
		{
			_block = NULL;
			_file = NULL;
		}

	} TrdBlkPair;

	typedef struct _RndBlkPair
	{
		uft::RoundBlock*	_block;
		BoostMFPtr			_file;
		SpinMutex			_mutex;

		_RndBlkPair()
		{
			_block = NULL;
			_file = NULL;
		}

	} RndBlkPair;

	void	load_local_data();
	void rolloverLocalDataInPlace(uint32_t new_tdate);
	bool _local_data_loaded_once = false;
	// F2 先发后登孤儿事件暂存与回放 (保护 _order_ids 的同时不丢早到回调, 不破坏 is_my_order 跨策略隔离)
	enum class OrphanKind : uint8_t { Trade, Order, Entrust, CancelReject };
	struct OrphanEvt
	{
		OrphanKind kind;
		uint64_t steady_ms;
		std::string stdCode;
		bool isLong = false;
		uint32_t offset = 0;
		double totalQty = 0.0;
		double leftQty = 0.0;
		double price = 0.0;
		bool flagBool = false;   // Trade/Order 复用 isCanceled; Entrust 复用 bSuccess
		uint32_t crType = 0;
		std::string message;
	};
	// 返回 true 表示已暂存/丢弃(调用方直接 return); 返回 false 表示 localid 已在册(调用方继续走正常处理)
	bool handleOrphanGate(uint32_t localid, const OrphanEvt& ev);
	void pruneOrphansLocked(uint64_t now_steady_ms);
	mutable std::mutex _order_map_mtx;
	wt_hashmap<uint32_t, std::vector<OrphanEvt>> _pending_orphans;
	mutable std::recursive_mutex _pos_mtx; // 保护 _positions map 及 PosInfo::_details vector (叶子锁, 持锁不调策略)

	PosBlkPair		_pos_blk;
	OrdBlkPair		_ord_blk;
	TrdBlkPair		_trd_blk;
	RndBlkPair		_rnd_blk;

	typedef struct _Position
	{
		//多仓数据
		double	_volume;
		double	_opencost;
		double	_dynprofit;

		double	_total_profit;

		uint32_t _valid_idx;

		std::vector<uft::DetailStruct*> _details;

		_Position():_volume(0),_valid_idx(0), _total_profit(0),
			_opencost(0),_dynprofit(0)
		{
		}
	} PosInfo;

	wt_hashmap<std::string, PosInfo> _positions;

	wt_hashmap<uint32_t, uft::OrderStruct*> _order_ids;
	// 2026-10-18: 本 context 的 localid -> stdCode，用于策略级 cancelAll；
	// 多策略共享一个 TraderAdapter 时，禁止账户级 cancelAll 误撤其他策略。
	wt_hashmap<uint32_t, std::string> _order_codes;

	void registerOrder(uint32_t localid, const char* stdCode);

	inline bool is_my_order(uint32_t localid) const
	{
		// F2: _order_ids 加锁读, 防与 registerOrder/回调并发 rehash 数据竞争
		std::lock_guard<std::mutex> lk(_order_map_mtx);
		auto it = _order_ids.find(localid);
		return it != _order_ids.end();
	}

private:
	uint32_t		_context_id;
	WtUftEngine*	_engine;
	TraderAdapter*	_trader;
	EventNotifier*	_event_notifier = nullptr;  ///< R1: 告警外发通道 (WtUftRunner 注入)
	uint32_t		_tradingday;

	UftStrategy*	_strategy;
};

NS_WTP_END