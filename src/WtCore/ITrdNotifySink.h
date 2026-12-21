/*!
 * \file ITrdNotifySink.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once
#include <stdint.h>
#include "../Includes/WTSMarcos.h"
#include "../Includes/WTSTypes.h"
#include "../Includes/WTSRfqDef.hpp"

NS_WTP_BEGIN

class ITrdNotifySink
{
public:
	/*
	 *	成交回报
	 */
	virtual void on_trade(uint32_t localid, const char* stdCode, bool isBuy, double vol, double price) = 0;

	/*
	 *	订单回报
	 */
	virtual void on_order(uint32_t localid, const char* stdCode, bool isBuy, double totalQty, double leftQty, double price, bool isCanceled = false) = 0;

	/*
	 *	持仓更新回调
	 */
	virtual void on_position(const char* stdCode, bool isLong, double prevol, double preavail, double newvol, double newavail, uint32_t tradingday) {}

	/*
	 *	交易通道就绪
	 */
	virtual void on_channel_ready() = 0;

	/*
	 *	交易通道丢失
	 */
	virtual void on_channel_lost() = 0;

	/*
	 *	下单回报
	 */
	virtual void on_entrust(uint32_t localid, const char* stdCode, bool bSuccess, const char* message){}

	/*
	 *	资金回调
	 */
	virtual void on_account(const char* currency, double prebalance, double balance, double dynbalance, double avaliable, double closeprofit, double dynprofit, double margin, double fee, double deposit, double withdraw){}

	/*
	 *	撤单被拒
	 *	@localid	本地单号
	 *	@stdCode	标准合约代码
	 *	@type		处置类别，由适配器按自身订单缓存判定（柜台无关）
	 */
	virtual void on_cancel_reject(uint32_t localid, const char* stdCode, WTSCancelRejectType type){}

	/*
	 *	询价通知（RFQ，2026-12-21 P1）
	 *	@rfq	询价载荷，指针仅在同步回调期间有效，接收方必须拷贝
	 */
	virtual void on_rfq(const WTSRfqInfo* rfq){}
};

NS_WTP_END