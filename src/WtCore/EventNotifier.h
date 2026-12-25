/*!
 * \file EventCaster.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief UDP广播对象定义
 */
#pragma once

#include <boost/asio/io_service.hpp>
#include <atomic>
#include <cstdint>

#include "../Includes/WTSMarcos.h"
#include "../Includes/WTSObject.hpp"
#include "../Share/StdUtils.hpp"

// 复核修正 (P2-6 ABI): 与 src/WtMsgQue/WtMsgQue.h 导出函数真实签名严格一致!
// 原 typedef 给 create_server 只声明 1 个参数而真实导出为 (const char*, bool confirm), x86-64 下 bool confirm 从不确定的寄存器读随机值,
// 随机 true 时 MQServer 在无订阅者场景抱着消息睡 60s! 且句柄/长度真实为 WtUInt32 (uint32_t) 而非 unsigned long (LP64 64位)。
typedef uint32_t(*FuncCreateMQServer)(const char* url, bool confirm);
typedef void(*FuncDestroyMQServer)(uint32_t sid);
typedef void(*FundPublishMessage)(uint32_t sid, const char* topic, const char* data, uint32_t dataLen);

typedef void(*FuncLogCallback)(uint32_t id, const char* message, bool bServer);
typedef void(*FuncRegCallbacks)(FuncLogCallback);


NS_WTP_BEGIN
class WTSTradeInfo;
class WTSOrderInfo;
class WTSVariant;

class EventNotifier
{
public:
	EventNotifier();
	~EventNotifier();


private:
	void	tradeToJson(const char* trader, uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo, std::string& output);
	void	orderToJson(const char* trader, uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo, std::string& output);

public:
	bool	init(WTSVariant* cfg);

	void	notify(const char* trader, uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo);
	void	notify(const char* trader, uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo);
	void	notify(const char* trader, const char* message);

	void	notify_log(const char* tag, const char* message);

	void	notify_event(const char* message);

	void	notify_chart_marker(uint64_t time, const char* straId, double price, const char* icon, const char* tag);
	void	notify_chart_index(uint64_t time, const char* straId, const char* idxName, const char* lineName, double val);
	void	notify_trade(const char* straId, const char* stdCode, bool isLong, bool isOpen, uint64_t curTime, double price, const char* userTag);

private:
	std::string		_url;
	uint32_t		_mq_sid;
	FuncCreateMQServer	_creator;
	FuncDestroyMQServer	_remover;
	FundPublishMessage	_publisher;
	FuncRegCallbacks	_register;

	std::atomic<bool>	_stopped{false};
	boost::asio::io_service		_asyncio;
	StdThreadPtr				_worker;
};

NS_WTP_END