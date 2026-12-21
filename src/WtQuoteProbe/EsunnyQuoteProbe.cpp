// ============================================================================
// EsunnyQuoteProbe — 易盛 V10 (DstarTradeApi) 只读可达性预检工具（2026-12-21，P0）
// ============================================================================
// 安全约束：
//   1. 本工具仅实现只读预检（--check-only）：登录、合约快照、交易权限、报价快照计数、
//      监听 OnRtnEnquiry；源码中不包含任何报单/撤单/报价/询价请求调用；
//   2. 凭据一律从环境变量读取（ESUNNY_USER / ESUNNY_PASS / ESUNNY_APPID / ESUNNY_LICENSE），
//      不在源码或日志中落盘明文密码；
//   3. SDK 无 CanQuote 字段，报价权限须券商线下确认或步骤 B 最小报价实测。
//
// 用法:
//   ESUNNY_USER=<acct> ESUNNY_PASS=<pwd> \
//   ./EsunnyQuoteProbe --check-only --contract MA701 --front-ip 61.163.243.173 --front-port 6668
// ============================================================================

#include "../API/API_V1.0.1.19/DstarTradeApi.h"
#include "../API/API_V1.0.1.19/DstarTradeApiStruct.h"
#include "../API/API_V1.0.1.19/DstarTradeApiError.h"
#include "../Share/DLLHelper.hpp"
#include "ProbeCheckOnly.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace
{
	struct EsunnyProbeConfig
	{
		std::string frontIp = "61.163.243.173";
		int			frontPort = 6668;
		std::string contract;
		std::string user;
		std::string pass;
		std::string appId = "Demo_TestCollect";
		std::string licenseNo = "Demo_TestCollect";
		std::string logPath = "./EsunnyProbeLog/";
		std::string sdkPath = "../API/API_V1.0.1.19/linux/libdstartradeapi.so";
		int			listenSec = 10;
	};

	static EsunnyProbeConfig g_cfg;
	static std::mutex g_logMtx;

	static void elog(const char* tag, const std::string& msg)
	{
		std::lock_guard<std::mutex> lk(g_logMtx);
		std::fprintf(stdout, "[EsunnyProbe][%-20s] %s\n", tag, msg.c_str());
		std::fflush(stdout);
	}

	#define ELOG(tag, fmt, ...) do { \
		char buf[2048]; std::snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
		elog(tag, buf); \
	} while (0)

	static std::string upper(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::toupper(c); });
		return s;
	}

	class EsunnyProbeSpi : public IDstarTradeSpi
	{
	public:
		IDstarTradeApi* api = nullptr;
		wt_probe::ProbeCheckOnlyGuard guard{ wt_probe::ProbeMode::CheckOnly };
		std::mutex reportMtx;
		wt_probe::CheckOnlyReport report;
		std::atomic<bool> logged{ false };
		std::atomic<bool> ready{ false };
		std::atomic<bool> done{ false };
		std::chrono::steady_clock::time_point readyAt{};
		bool reportPrinted = false;
		std::string targetUpper;

		void dumpReport(int actualListenSec)
		{
			wt_probe::CheckOnlyReport snap;
			{
				std::lock_guard<std::mutex> lk(reportMtx);
				if (reportPrinted) return;
				reportPrinted = true;
				report.gateway = "Esunny";
				report.loginOk = logged.load();
				report.instrument = g_cfg.contract;
				report.mutatingRequestsSent = 0;
				report.settlementConfirmSent = false;
				report.blockedMutatingAttempts = guard.blockedAttempts();
				report.listenSec = actualListenSec;
				snap = report;
			}
			ELOG("CHECK-ONLY", "\n%s", wt_probe::FormatCheckOnlyReport(snap).c_str());
		}

		void OnFrontDisconnected() override
		{
			ELOG("OnFrontDisconnected", "trading front disconnected");
		}

		void OnRspError(DstarApiErrorCodeType nErrorCode) override
		{
			ELOG("OnRspError", "ErrCode=%u", (unsigned)nErrorCode);
		}

		void OnRspUserLogin(const DstarApiRspLoginField* pRspUserLogin) override
		{
			if (pRspUserLogin == nullptr) return;
			const std::string acctNo = wt_probe::SdkText(pRspUserLogin->AccountNo, sizeof(pRspUserLogin->AccountNo));
			const std::string tdate = wt_probe::SdkText(pRspUserLogin->TradeDate, sizeof(pRspUserLogin->TradeDate));
			ELOG("OnRspUserLogin", "AccountIndex=%u AccountNo=%s TradeDate=%s ErrCode=%u",
				pRspUserLogin->AccountIndex, acctNo.c_str(), tdate.c_str(), pRspUserLogin->ErrorCode);
			if (pRspUserLogin->ErrorCode != 0)
			{
				done = true;
				return;
			}
			logged = true;
			std::lock_guard<std::mutex> lk(reportMtx);
			report.tradeDate = tdate;
			char acct[64];
			// P0 修正：UdpAuthCode 为 UDP 会话凭证，不落盘
			std::snprintf(acct, sizeof(acct), "AccountIndex=%u", pRspUserLogin->AccountIndex);
			report.accountOrFront = acct;
		}

		void OnRspPwdMod(const DstarApiRspPwdModField*) override {}

		void OnRspSubmitInfo(const DstarApiRspSubmitInfoField* pRspSubmitInfo) override
		{
			if (pRspSubmitInfo)
				ELOG("OnRspSubmitInfo", "ErrCode=%u", pRspSubmitInfo->ErrorCode);
		}

		void OnRspContract(const DstarApiContractField* pContract) override
		{
			if (pContract == nullptr || targetUpper.empty()) return;
			if (upper(wt_probe::SdkText(pContract->ContractNo, sizeof(pContract->ContractNo))) == targetUpper)
			{
				std::lock_guard<std::mutex> lk(reportMtx);
				report.instrumentFound = true;
				report.exchange = wt_probe::MapEsunnyExchangeId(pContract->ExchangeId);
				report.priceTick = pContract->ContractTickSize;
				report.volumeMultiple = (int32_t)pContract->ContractSize;
				report.limitUp = pContract->LimitUpPrice;
				report.limitDown = pContract->LimitDownPrice;
				ELOG("OnRspContract", "FOUND %s exch=%c(%s) idx=%u tick=%.4f mult=%.0f up=%.2f down=%.2f",
					pContract->ContractNo, pContract->ExchangeId, report.exchange.c_str(), pContract->ContractIndex,
					pContract->ContractTickSize, (double)pContract->ContractSize, pContract->LimitUpPrice, pContract->LimitDownPrice);
			}
		}

		void OnRspCmbContract(const DstarApiCmbContractField*) override {}
		void OnRspSeat(const DstarApiSeatField*) override {}
		void OnRspTrdFeeParam(const DstarApiTrdFeeParamField*) override {}
		void OnRspTrdMarParam(const DstarApiTrdMarParamField*) override {}

		void OnRspTradeRight(const DstarApiTradeRightField* pTradeRight) override
		{
			if (pTradeRight == nullptr || targetUpper.empty()) return;
			const std::string comm = upper(wt_probe::SdkText(pTradeRight->CommodityNo, sizeof(pTradeRight->CommodityNo)));
			if (comm.empty()) return;
			const size_t alphaEnd = targetUpper.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ");
			const std::string prod = targetUpper.substr(0, alphaEnd);
			if (comm == prod)
			{
				std::lock_guard<std::mutex> lk(reportMtx);
				report.hasTradeRightInfo = true;
				report.buyTradeRight = (int32_t)pTradeRight->BuyTradeRight;
				report.sellTradeRight = (int32_t)pTradeRight->SellTradeRight;
				ELOG("OnRspTradeRight", "comm=%s buy=%s sell=%s (SDK 无报价权限字段)",
					comm.c_str(), wt_probe::TradeRightName(report.buyTradeRight).c_str(),
					wt_probe::TradeRightName(report.sellTradeRight).c_str());
			}
		}

		void OnRspAccountCommList(const DstarApiAccountCommListField*) override {}
		void OnRspTrdExchangeState(const DstarApiTrdExchangeStateField*) override {}
		void OnRspFund(const DstarApiFundField*) override {}
		void OnRspPrePosition(const DstarApiPrePositionField*) override {}
		void OnRspPosition(const DstarApiPositionField*) override {}
		void OnRspOrder(const DstarApiOrderField*) override {}

		void OnRspOffer(const DstarApiOfferField* pOffer) override
		{
			if (pOffer == nullptr) return;
			{
				std::lock_guard<std::mutex> lk(reportMtx);
				++report.offerSnapshotCount;
			}
			if (upper(wt_probe::SdkText(pOffer->ContractNo, sizeof(pOffer->ContractNo))) == targetUpper)
			{
				ELOG("OnRspOffer", "code=%s OrderId=%llu State=%c Err=%u",
					pOffer->ContractNo, (unsigned long long)pOffer->OrderId,
					pOffer->OrderState, pOffer->ErrCode);
			}
		}

		void OnRspMatch(const DstarApiMatchField*) override {}
		void OnRspCashInOut(const DstarApiCashInOutField*) override {}

		void OnApiReady(const DstarApiSerialIdType nSerialId) override
		{
			ELOG("OnApiReady", "snapshot ready SerialId=%lld, listening %ds for OnRtnEnquiry (read-only)",
				(long long)nSerialId, g_cfg.listenSec);
			// P0 修正：仅记录首次就绪时间，由主线程统一计时并输出报告，不派生 detached 线程
			if (!ready.exchange(true))
				readyAt = std::chrono::steady_clock::now();
		}

		void OnRspUdpAuth(const DstarApiRspUdpAuthField*) override {}
		void OnRspOrderInsert(const DstarApiRspOrderInsertField*) override {}
		void OnRspOfferInsert(const DstarApiRspOfferInsertField*) override {}
		void OnRspOrderDelete(const DstarApiRspOrderDeleteField*) override {}
		void OnRspLastReqId(const DstaApiRspLastReqIdField*) override {}
		void OnRtnPwdMod(const DstarApiPwdModField*) override {}
		void OnRtnOrder(const DstarApiOrderField*) override {}
		void OnRtnMatch(const DstarApiMatchField*) override {}
		void OnRtnCashInOut(const DstarApiCashInOutField*) override {}
		void OnRtnOffer(const DstarApiOfferField*) override {}

		void OnRtnEnquiry(const DstarApiEnquiryField* pEnquiry) override
		{
			if (pEnquiry == nullptr) return;
			const std::string id = wt_probe::SdkText(pEnquiry->EnquiryNo, sizeof(pEnquiry->EnquiryNo));
			const std::string code = wt_probe::SdkText(pEnquiry->ContractNo, sizeof(pEnquiry->ContractNo));
			{
				std::lock_guard<std::mutex> lk(reportMtx);
				++report.enquiryCount;
				if (report.sampleRfqId.empty())
				{
					report.sampleRfqId = id;
					report.sampleRfqCode = code;
					report.sampleRfqDirect = pEnquiry->Direct;
				}
			}
			ELOG("OnRtnEnquiry", "id=%s code=%s direct=%c", id.c_str(), code.c_str(), pEnquiry->Direct);
		}

		void OnRtnTrdExchangeState(const DstarApiTrdExchangeStateField*) override {}
		void OnRtnPosiProfit(const DstarApiPosiProfitField*) override {}
		void OnRtnSeat(const DstarApiSeatField*) override {}
		void OnRtnTradeRight(const DstarApiTradeRightField*) override {}
		void OnRtnTradeRightDel(const DstarApiTradeRightDelField*) override {}
		void OnRspQryPosition(const DstarApiPositionField*, bool) override {}
		void OnRspQryFund(const DstarApiFundField*) override {}
	};

	static void usage(const char* prog)
	{
		std::fprintf(stderr,
			"Usage: ESUNNY_USER=<acct> ESUNNY_PASS=<pwd> %s --check-only [options]\n"
			"Options:\n"
			"  --check-only        只读预检（本工具唯一模式，零报单/撤单/报价/询价请求）\n"
			"  --contract CODE     目标合约（易盛全大写格式，如 MA701 / CU2701C70000）\n"
			"  --front-ip IP       交易前置 IP（默认 61.163.243.173）\n"
			"  --front-port PORT   交易前置端口（默认 6668）\n"
			"  --listen-sec N      OnApiReady 后监听 OnRtnEnquiry 秒数（默认 10）\n"
			"  --sdk-path PATH     libdstartradeapi.so 路径\n"
			"  --logpath DIR       SDK 日志目录（默认 ./EsunnyProbeLog/）\n"
			"  --help              显示帮助\n", prog);
	}
}

#ifndef WT_PROBE_TEST_NO_MAIN
int main(int argc, char** argv)
{
	if (const char* e = std::getenv("ESUNNY_USER")) g_cfg.user = e;
	if (const char* e = std::getenv("ESUNNY_PASS")) g_cfg.pass = e;
	if (const char* e = std::getenv("ESUNNY_APPID")) g_cfg.appId = e;
	if (const char* e = std::getenv("ESUNNY_LICENSE")) g_cfg.licenseNo = e;

	for (int i = 1; i < argc; ++i)
	{
		const std::string a = argv[i];
		auto next = [&](const char* name) -> std::string {
			if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", name); std::exit(2); }
			return argv[++i];
		};
		if (a == "--check-only") { /* 唯一模式 */ }
		else if (a == "--contract") g_cfg.contract = next("--contract");
		else if (a == "--front-ip") g_cfg.frontIp = next("--front-ip");
		else if (a == "--front-port") g_cfg.frontPort = std::atoi(next("--front-port").c_str());
		else if (a == "--listen-sec") g_cfg.listenSec = std::max(1, std::atoi(next("--listen-sec").c_str()));
		else if (a == "--sdk-path") g_cfg.sdkPath = next("--sdk-path");
		else if (a == "--logpath") g_cfg.logPath = next("--logpath");
		else if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
		else { std::fprintf(stderr, "unknown arg: %s\n", a.c_str()); usage(argv[0]); return 2; }
	}

	if (g_cfg.user.empty() || g_cfg.pass.empty())
	{
		std::fprintf(stderr, "ERROR: ESUNNY_USER / ESUNNY_PASS env required\n");
		return 2;
	}

	DllHandle hInst = DLLHelper::load_library(g_cfg.sdkPath.c_str());
	if (hInst == nullptr)
	{
		std::fprintf(stderr, "ERROR: load %s failed\n", g_cfg.sdkPath.c_str());
		return 1;
	}
	auto creator = (IDstarTradeApi* (*)())DLLHelper::get_symbol(hInst, "CreateDstarTradeApi");
	auto destroyer = (void (*)(IDstarTradeApi*))DLLHelper::get_symbol(hInst, "FreeDstarTradeApi");
	if (creator == nullptr || destroyer == nullptr)
	{
		std::fprintf(stderr, "ERROR: CreateDstarTradeApi / FreeDstarTradeApi symbol not found\n");
		return 1;
	}

	IDstarTradeApi* api = creator();
	if (api == nullptr)
	{
		std::fprintf(stderr, "ERROR: CreateDstarTradeApi returned null\n");
		return 1;
	}

	EsunnyProbeSpi spi;
	spi.api = api;
	spi.targetUpper = upper(g_cfg.contract);
	ELOG("main", "=== EsunnyQuoteProbe CHECK-ONLY start (front=%s:%d contract=%s user=%s) ===",
		g_cfg.frontIp.c_str(), g_cfg.frontPort, g_cfg.contract.c_str(), g_cfg.user.c_str());

	DstarApiReqLoginField loginReq{};
	std::strncpy(loginReq.AccountNo, g_cfg.user.c_str(), sizeof(loginReq.AccountNo) - 1);
	std::strncpy(loginReq.Password, g_cfg.pass.c_str(), sizeof(loginReq.Password) - 1);
	std::strncpy(loginReq.AppId, g_cfg.appId.c_str(), sizeof(loginReq.AppId) - 1);
	std::strncpy(loginReq.LicenseNo, g_cfg.licenseNo.c_str(), sizeof(loginReq.LicenseNo) - 1);

	api->RegisterSpi(&spi);
	api->RegisterFrontAddress(const_cast<char*>(g_cfg.frontIp.c_str()), g_cfg.frontPort);
	api->SetApiLogPath(const_cast<char*>(g_cfg.logPath.c_str()));
	api->SetLoginInfo(&loginReq);
	api->SetCpuId(-1, -1);
	api->SetSubscribeStartId(-1);

	// 与 TraderEsunny::DoLogin 一致的只读系统信息采集与上报（非交易请求）
	char systemInfo[1024] = { 0 };
	int nLen = 1024;
	unsigned int nVersion = 0;
	if (api->GetSystemInfo(systemInfo, &nLen, &nVersion) == 0)
	{
		DstarApiSubmitInfoField submitInfo{};
		std::strncpy(submitInfo.AccountNo, loginReq.AccountNo, sizeof(submitInfo.AccountNo) - 1);
		submitInfo.AuthType = DSTAR_API_AUTHTYPE_DIRECT;
		submitInfo.AuthKeyVersion = nVersion;
		if (nLen > sizeof(submitInfo.SystemInfo)) nLen = sizeof(submitInfo.SystemInfo);
		std::memcpy(submitInfo.SystemInfo, systemInfo, nLen);
		std::strncpy(submitInfo.LicenseNo, loginReq.LicenseNo, sizeof(submitInfo.LicenseNo) - 1);
		std::strncpy(submitInfo.ClientAppId, loginReq.AppId, sizeof(submitInfo.ClientAppId) - 1);
		api->SetSubmitInfo(&submitInfo);
	}

	const int initRet = api->Init();
	ELOG("main", "Init ret=%d (SDK=%s)", initRet, api->GetApiVersion());

	// P0 修正：主线程统一计时（登录/快照最长 60s；OnApiReady 后监听 listenSec），无线程 UAF
	const auto start = std::chrono::steady_clock::now();
	int actualListen = 0;
	while (!spi.done.load())
	{
		const auto now = std::chrono::steady_clock::now();
		if (spi.ready.load())
		{
			actualListen = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - spi.readyAt).count());
			if (actualListen >= g_cfg.listenSec)
			{
				spi.dumpReport(actualListen);
				spi.done = true;
				break;
			}
		}
		else if (std::chrono::duration_cast<std::chrono::seconds>(now - start).count() >= 60)
		{
			ELOG("main", "TIMEOUT after 60s waiting for OnApiReady");
			spi.dumpReport(0);
			spi.done = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	ELOG("main", "=== EsunnyQuoteProbe end ===");
	api->RegisterSpi(nullptr);
	destroyer(api);
	DLLHelper::free_library(hInst);
	return spi.logged ? 0 : 1;
}
#endif // WT_PROBE_TEST_NO_MAIN
