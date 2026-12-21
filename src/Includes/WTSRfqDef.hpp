/*!
 * \file WTSRfqDef.hpp
 * \project WonderTrader
 *
 * \brief 柜台无关的询价通知（RFQ）载荷（2026-12-21，P1）
 *
 * 独立 POD，不改变任何既有 WTS* 对象布局。
 * 经 ITraderSpi::onRtnRfq 同步回调传递，指针仅在回调期间有效，接收方必须拷贝。
 */
#pragma once

#include <stdint.h>
#include "WTSMarcos.h"

NS_WTP_BEGIN

struct WTSRfqInfo
{
	char		rfqId[64] = { 0 };		// CTP ForQuoteSysID / Esunny EnquiryNo（不透明字符串，<= 20 字符）
	char		stdCode[64] = { 0 };	// 框架标准合约代码（如 SHFE.cu2701C70000）
	int32_t		direct = 0;				// 0=双边询价（CTP），'B'/'S'=单边询价（Esunny）；首版仅作展示/审计元数据
	uint64_t	exchTimeMs = 0;			// 交易所询价时间（可解析时填写，否则 0）
	uint64_t	recvMs = 0;				// 网关收到回调的本地时间戳
	char		channelId[32] = { 0 };	// 来源交易通道 ID
};

NS_WTP_END
