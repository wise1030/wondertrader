/*!
 * \file IHftStraCtx.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once
#include <stdint.h>
#include <string>
#include <utility>
#include "ExecuteDefs.h"

#include "../Includes/WTSMarcos.h"

NS_WTP_BEGIN
class WTSCommodityInfo;
class WTSTickSlice;
class WTSKlineSlice;
class WTSTickData;
struct WTSBarStruct;

/*
 *	订单标记
 */
static const int HFT_OrderFlag_Nor = 0;
static const int HFT_OrderFlag_FAK = 1;
static const int HFT_OrderFlag_FOK = 2;

class IHftStraCtx
{
public:
	IHftStraCtx(const char* name) :_name(name) {}
	virtual ~IHftStraCtx() {}

	const char* name() const { return _name.c_str(); }

public:
	virtual uint32_t id() = 0;

	//回调函数
	virtual void on_init() = 0;
	virtual void on_tick(const char* stdCode, WTSTickData* newTick) = 0;
	virtual void on_order_queue(const char* stdCode, WTSOrdQueData* newOrdQue) = 0;
	virtual void on_order_detail(const char* stdCode, WTSOrdDtlData* newOrdDtl) = 0;
	virtual void on_transaction(const char* stdCode, WTSTransData* newTrans) = 0;
	virtual void on_bar(const char* stdCode, const char* period, uint32_t times, WTSBarStruct* newBar) {}
	virtual void on_session_begin(uint32_t uTDate) {}
	virtual void on_session_end(uint32_t uTDate) {}
	/*
	 *	回测结束事件
	 *	只在回测下才会触发
	 */
	virtual void on_bactest_end() {};

	virtual void on_tick_updated(const char* stdCode, WTSTickData* newTick) {}
	virtual void on_ordque_updated(const char* stdCode, WTSOrdQueData* newOrdQue) {}
	virtual void on_orddtl_updated(const char* stdCode, WTSOrdDtlData* newOrdDtl) {}
	virtual void on_trans_updated(const char* stdCode, WTSTransData* newTrans) {}

	//策略接口
	virtual bool		stra_cancel(uint32_t localid) = 0;
	virtual OrderIDs	stra_cancel(const char* stdCode, bool isBuy, double qty) = 0;

	/*
	 *	下单接口: 买入
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 *	@bForceClose	强平标志，如果为true，则强制优先平仓
	 */
	virtual OrderIDs	stra_buy(const char* stdCode, double price, double qty, const char* userTag, int flag = 0, bool bForceClose = false) = 0;

	/*
	 *	下单接口: 卖出
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 *	@bForceClose	强平标志，如果为true，则强制优先平仓
	 */
	virtual OrderIDs	stra_sell(const char* stdCode, double price, double qty, const char* userTag, int flag = 0, bool bForceClose = false) = 0;

	/*
	 *	下单接口: 开多
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	virtual uint32_t	stra_enter_long(const char* stdCode, double price, double qty, const char* userTag, int flag = 0) { return 0; }

	/*
	 *	下单接口: 开空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@flag		下单标志: 0-normal，1-fak，2-fok
	 */
	virtual uint32_t	stra_enter_short(const char* stdCode, double price, double qty, const char* userTag, int flag = 0) { return 0; }

	/*
	 *	下单接口: 平多
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual uint32_t	stra_exit_long(const char* stdCode, double price, double qty, const char* userTag, bool isToday = false, int flag = 0) { return 0; }

	/*
	 *	下单接口: 平空
	 *
	 *	@stdCode	合约代码
	 *	@price		下单价格，0则是市价单
	 *	@qty		下单数量
	 *	@isToday	是否今仓，默认false
	 *	@flag		下单标志: 0-normal，1-fak，2-fok，默认0
	 */
	virtual uint32_t	stra_exit_short(const char* stdCode, double price, double qty, const char* userTag, bool isToday = false, int flag = 0) { return 0; }

	/*
	 *	双边报价接口(做市商)
	 *	@stdCode	合约代码
	 *	@bidPrice	买价
	 *	@bidQty		买量
	 *	@askPrice	卖价
	 *	@askQty		卖量
	 *	@userTag	用户标签
	 *	@return		std::pair<bidOrderId, askOrderId>
	 */
	virtual std::pair<uint32_t, uint32_t> stra_quote(const char* stdCode, double bidPrice, double bidQty,
														double askPrice, double askQty, const char* userTag = "") { return {0, 0}; }

	/*
	 *	撤销双边报价
	 *	@localid	本地单号
	 *	@return		是否成功
	 */
	virtual bool		stra_cancel_quote(uint32_t localid) { return false; }

	/*
	 *	撤销某合约全部委托
	 *	@stdCode	合约代码
	 *	@return		被撤的本地单号列表
	 */
	virtual OrderIDs	stra_cancel_all(const char* stdCode) { return OrderIDs(); }

	virtual WTSCommodityInfo* stra_get_comminfo(const char* stdCode) = 0;
	virtual WTSKlineSlice*	stra_get_bars(const char* stdCode, const char* period, uint32_t count) = 0;
	virtual WTSTickSlice*	stra_get_ticks(const char* stdCode, uint32_t count) = 0;
	virtual WTSOrdDtlSlice*	stra_get_order_detail(const char* stdCode, uint32_t count) = 0;
	virtual WTSOrdQueSlice*	stra_get_order_queue(const char* stdCode, uint32_t count) = 0;
	virtual WTSTransSlice*	stra_get_transaction(const char* stdCode, uint32_t count) = 0;
	virtual WTSTickData*	stra_get_last_tick(const char* stdCode) = 0;

	/*
	 *	获取分月合约代码
	 */
	virtual std::string		stra_get_rawcode(const char* stdCode) = 0;

	virtual double stra_get_position(const char* stdCode, bool bOnlyValid = false, int flag = 3) = 0;
	virtual double stra_get_position_avgpx(const char* stdCode) = 0;
	virtual double stra_get_position_profit(const char* stdCode) = 0;
	virtual double stra_get_price(const char* stdCode) = 0;
	virtual double stra_get_undone(const char* stdCode) = 0;

	virtual uint32_t stra_get_date() = 0;
	virtual uint32_t stra_get_time() = 0;
	virtual uint32_t stra_get_secs() = 0;

	virtual void stra_sub_ticks(const char* stdCode) = 0;
	virtual void stra_sub_order_queues(const char* stdCode) = 0;
	virtual void stra_sub_order_details(const char* stdCode) = 0;
	virtual void stra_sub_transactions(const char* stdCode) = 0;

	virtual void stra_log_info(const char* message) = 0;
	virtual void stra_log_debug(const char* message) = 0;
	virtual void stra_log_error(const char* message) = 0;
	virtual void stra_log_warn(const char* message) {}

	virtual void stra_save_user_data(const char* key, const char* val) {}

	virtual const char* stra_load_user_data(const char* key, const char* defVal = "") { return defVal; }

	//==========================================================================
	// Hot-update params (热更新参数, 从UFT移植)
	// sync_param 返回共享内存指针, 外部进程修改后策略实时读取最新值
	// commit_param_watcher 注册监听, 参数变化时触发 on_params_updated
	//==========================================================================
	virtual void on_params_updated() {}

	virtual const char*	sync_param(const char* name, const char* initVal = "", bool bForceWrite = false) { return nullptr; }
	virtual double*	sync_param(const char* name, double initVal = 0, bool bForceWrite = false) { return nullptr; }
	virtual uint32_t* sync_param(const char* name, uint32_t initVal = 0, bool bForceWrite = false) { return nullptr; }
	virtual int32_t*	sync_param(const char* name, int32_t initVal = 0, bool bForceWrite = false) { return nullptr; }

	virtual void	commit_param_watcher() {}

	/*
	 *	查询报价撤单是否仍在途（2026-12-21 P1.1，尾置 additive）
	 *	用于区分「插件 AlreadyPending（物理撤单仍在途）」与「同步发送失败」：
	 *	仍在途时 OQM 保持闩锁并累计等待预算，丢终态收敛到 CancelStuck 保守冻结。
	 */
	virtual bool	stra_is_quote_cancel_in_flight(uint32_t localid) { return false; }

	/*
	 *	询价回应双边报价（2026-12-21 P3，尾置 additive）
	 *	@rfqId		柜台原始询价号（CTP ForQuoteSysID / Esunny EnquiryNo）
	 *	@return		std::pair<bidOrderId, askOrderId>；不支持或失败返回 {0, 0}
	 */
	virtual std::pair<uint32_t, uint32_t> stra_quote_rfq(const char* stdCode, double bidPrice, double bidQty,
		double askPrice, double askQty, const char* rfqId, const char* userTag = "") { return {0, 0}; }

protected:
	std::string _name;
};

NS_WTP_END