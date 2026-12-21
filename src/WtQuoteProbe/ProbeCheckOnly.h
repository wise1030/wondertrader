/*!
 * \file ProbeCheckOnly.h
 * \project WonderTrader
 *
 * \brief WtQuoteProbe 只读预检（--check-only）硬门禁与报告格式（2026-12-21，P0）
 *
 * 安全约束：
 *   - CheckOnly 模式下，任何报单/撤单/报价/询价请求动词一律被 ProbeCheckOnlyGuard 拦截；
 *   - 只读预检无法验证柜台是否开通「做市报价权限」（CTP/Esunny SDK 均无 CanQuote 字段），
 *     报告中必须显式标注 quote_permission_verified=NO。
 */
#pragma once

#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>

namespace wt_probe
{

// 2026-12-21 P0 修正：Esunny 权限字符与交易所映射（与 DstarTradeApiDataType.h / 生产插件对齐）
inline std::string TradeRightName(int32_t v)
{
	switch (v)
	{
	case '0': return "0(normal)";
	case '1': return "1(no-trade)";
	case '2': return "2(close-only)";
	default:  return "unknown(" + std::to_string(v) + ")";
	}
}

inline const char* MapEsunnyExchangeId(char ex)
{
	switch (ex)
	{
	case 'Z': return "CZCE";
	case 'S': return "SHFE";
	case 'I': return "INE";
	case 'C': return "CFFEX";
	case 'D': return "DCE";
	case 'F': return "GFEX";
	case 'G': return "SGE";
	default:  return "UNKNOWN";
	}
}

// SDK 定长字符数组可能满长无 NUL，必须按容量截断读取
inline std::string SdkText(const char* s, size_t n)
{
	if (s == nullptr || n == 0)
		return "";
	return std::string(s, strnlen(s, n));
}

template <size_t N>
inline void CopyField(char (&dst)[N], const std::string& src)
{
	static_assert(N > 0, "destination field must have room for NUL");
	const size_t len = src.size() < (N - 1) ? src.size() : (N - 1);
	if (len > 0)
		std::memcpy(dst, src.data(), len);
	dst[len] = '\0';
}

enum class ProbeMode
{
	ActiveProbe = 0,
	CheckOnly = 1
};

enum class MutatingVerb
{
	OrderInsert = 0,
	OrderDelete,
	QuoteInsert,
	QuoteAction,
	OfferInsert,
	OfferInsertNew,
	ForQuoteInsert,
	Count
};

inline const char* MutatingVerbName(MutatingVerb verb)
{
	switch (verb)
	{
	case MutatingVerb::OrderInsert:		return "ReqOrderInsert";
	case MutatingVerb::OrderDelete:		return "ReqOrderDelete/ReqOrderAction";
	case MutatingVerb::QuoteInsert:		return "ReqQuoteInsert";
	case MutatingVerb::QuoteAction:		return "ReqQuoteAction";
	case MutatingVerb::OfferInsert:		return "ReqOfferInsert";
	case MutatingVerb::OfferInsertNew:	return "ReqOfferInsertNew";
	case MutatingVerb::ForQuoteInsert:	return "ReqForQuoteInsert";
	default:							return "Unknown";
	}
}

inline bool IsMutatingVerbAllowed(ProbeMode mode, MutatingVerb /*verb*/)
{
	return mode != ProbeMode::CheckOnly;
}

class ProbeCheckOnlyGuard
{
public:
	explicit ProbeCheckOnlyGuard(ProbeMode mode = ProbeMode::CheckOnly) : _mode(mode) {}

	bool Check(MutatingVerb verb)
	{
		if (IsMutatingVerbAllowed(_mode, verb))
			return true;
		++_blockedAttempts;
		_lastBlocked = MutatingVerbName(verb);
		return false;
	}

	ProbeMode mode() const { return _mode; }
	uint64_t blockedAttempts() const { return _blockedAttempts; }
	const std::string& lastBlocked() const { return _lastBlocked; }

private:
	ProbeMode		_mode;
	uint64_t		_blockedAttempts = 0;
	std::string		_lastBlocked;
};

struct CheckOnlyReport
{
	std::string gateway;					// "CTP" / "Esunny"
	bool		loginOk = false;
	std::string tradeDate;
	std::string accountOrFront;
	bool		instrumentFound = false;
	std::string instrument;
	std::string exchange;
	double		priceTick = 0.0;
	int32_t		volumeMultiple = 0;
	double		limitUp = 0.0;
	double		limitDown = 0.0;

	// CTP TD 询价查询/推送观测
	int			qryForQuoteRet = -999;		// -999 = 未调用
	int			qryForQuoteRows = 0;
	uint64_t	tdForQuoteRspCount = 0;		// 只读监听窗口内 TD 通道收到的 OnRtnForQuoteRsp 次数

	// Esunny 合约/权限/快照/询价观测
	bool		hasTradeRightInfo = false;
	int32_t		buyTradeRight = -1;
	int32_t		sellTradeRight = -1;
	uint64_t	offerSnapshotCount = 0;
	uint64_t	enquiryCount = 0;
	std::string	sampleRfqId;
	std::string	sampleRfqCode;
	int32_t		sampleRfqDirect = 0;

	uint64_t	mutatingRequestsSent = 0;	// 交易变更请求（报单/撤单/报价/询价），CheckOnly 下恒为 0
	bool		settlementConfirmSent = false;	// CTP 会话握手写操作（结算单确认）显式列示
	uint64_t	blockedMutatingAttempts = 0;
	int			listenSec = 0;				// 实际监听秒数
};

inline std::string FormatCheckOnlyReport(const CheckOnlyReport& r)
{
	std::ostringstream os;
	os << "================ CHECK-ONLY REPORT (" << r.gateway << ") ================\n";
	os << "mode                        : CHECK-ONLY (read-only)\n";
	os << "mutating_requests_sent      : " << r.mutatingRequestsSent << " (trading mutations)\n";
	os << "session_write_requests      : " << (r.settlementConfirmSent ? "ReqSettlementInfoConfirm(1)" : "none") << "\n";
	os << "blocked_mutating_attempts   : " << r.blockedMutatingAttempts << "\n";
	os << "login_ok                    : " << (r.loginOk ? "YES" : "NO") << "\n";
	os << "trade_date                  : " << (r.tradeDate.empty() ? "-" : r.tradeDate) << "\n";
	os << "account_or_front            : " << (r.accountOrFront.empty() ? "-" : r.accountOrFront) << "\n";
	os << "instrument                  : " << r.exchange << "." << r.instrument << "\n";
	os << "instrument_found            : " << (r.instrumentFound ? "YES" : "NO") << "\n";
	if (r.instrumentFound)
	{
		os << "price_tick / vol_mult       : " << r.priceTick << " / " << r.volumeMultiple << "\n";
		os << "limit_up / limit_down       : " << r.limitUp << " / " << r.limitDown << "\n";
	}
	if (r.gateway == "CTP")
	{
		os << "td_qry_for_quote_ret        : " << r.qryForQuoteRet << "\n";
		os << "td_qry_for_quote_rows       : " << r.qryForQuoteRows << "\n";
		os << "td_for_quote_rsp_count      : " << r.tdForQuoteRspCount
			<< " (listen " << r.listenSec << "s; 0 不排除 MD 通道下发，需步骤 B 交易时段确认)\n";
	}
	if (r.gateway == "Esunny")
	{
		os << "trade_right_info            : " << (r.hasTradeRightInfo ? "YES" : "NO") << "\n";
		if (r.hasTradeRightInfo)
			os << "buy/sell_trade_right        : " << TradeRightName(r.buyTradeRight) << " / " << TradeRightName(r.sellTradeRight) << "\n";
		os << "offer_snapshot_count        : " << r.offerSnapshotCount << "\n";
		os << "enquiry_count               : " << r.enquiryCount
			<< " (listen " << r.listenSec << "s)\n";
		if (r.enquiryCount > 0)
			os << "sample_enquiry              : id=" << r.sampleRfqId
				<< " code=" << r.sampleRfqCode << " direct=" << (char)r.sampleRfqDirect << "\n";
	}
	os << "quote_permission_verified   : NO (SDK 无 CanQuote 字段，须券商线下确认或步骤 B 最小报价实测)\n";
	os << "====================================================================";
	return os.str();
}

} // namespace wt_probe
