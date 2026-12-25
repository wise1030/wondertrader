// Mock IDstarTradeApi plugin for TraderEsunny gateway unit tests (no network, no real SDK).
// Built as mockdstar.so next to test_gateway_audit_fixes and dlopen'd via esunnymodule="mockdstar".
#include "../../API/API_V1.0.1.19/DstarTradeApi.h"
#include "mock_dstar_stats.h"

#include <cstring>

static MockDstarStats g_stats = { 0 };

extern "C" __attribute__((visibility("default"))) MockDstarStats* MockGetStats()
{
	return &g_stats;
}

extern "C" __attribute__((visibility("default"))) void MockResetStats()
{
	const int created = g_stats.createdCount;
	const int destroyed = g_stats.destroyedCount;
	memset(&g_stats, 0, sizeof(g_stats));
	g_stats.cpuId = -999;
	g_stats.logCpuId = -999;
	g_stats.runMode = -999;
	g_stats.createdCount = created;
	g_stats.destroyedCount = destroyed;
}

class MockDstarApi : public IDstarTradeApi
{
public:
	MockDstarApi() : m_spi(NULL) {}

	void RegisterSpi(IDstarTradeSpi* pSpi) override { m_spi = pSpi; }
	void RegisterFrontAddress(DstarApiIpType pIp, DstarApiPortType nPort) override { (void)pIp; (void)nPort; }
	void SetApiLogPath(DstarApiPathType pPath) override { (void)pPath; }
	void SetLoginInfo(DstarApiReqLoginField* pLoginInfo) override { (void)pLoginInfo; }
	void SetCpuId(DstarApiCpuIdType nRecvNoticeDataCpuId, DstarApiCpuIdType nLogCpuId) override
	{
		g_stats.cpuId = nRecvNoticeDataCpuId;
		g_stats.logCpuId = nLogCpuId;
		g_stats.cpuSeq = ++g_stats.seqCounter;
	}
	void SetSubscribeStartId(DstarApiNoticeSubIdType nStartId) override { (void)nStartId; }
	void SetRealTimeDataFilter(DstarApiRealTimeDataFilterType nFilter) override { (void)nFilter; }
	void SetRunMode(DstarApiRunModeType nMode) override
	{
		g_stats.runMode = nMode;
		g_stats.runModeSeq = ++g_stats.seqCounter;
	}
	int GetSystemInfo(char* pSystemInfo, int* nLen, unsigned int* nAuthKeyVersion) override
	{
		if (pSystemInfo && nLen && *nLen > 0)
			pSystemInfo[0] = '\0';
		if (nLen) *nLen = 0;
		if (nAuthKeyVersion) *nAuthKeyVersion = 1;
		return 0;
	}
	void SetSubmitInfo(DstarApiSubmitInfoField* pSubmitInfo) override { (void)pSubmitInfo; }
	void SetInitQryInfo(DstarApiInitQryInfoField* pInitQryInfo) override { (void)pInitQryInfo; }
	int Init() override
	{
		if (g_stats.initCalls == 0)
			g_stats.firstInitSeq = g_stats.seqCounter + 1;
		g_stats.initCalls++;
		g_stats.seqCounter++;
		return g_stats.initRet;
	}
	int ReqLastClientReqId() override { return 0; }
	int ReqPwdMod(const DstarApiReqPwdModField* pReqPwdModField) override { (void)pReqPwdModField; return 0; }
	int ReqOrderInsert(const DstarApiReqOrderInsertField* pOrder) override
	{
		(void)pOrder;
		g_stats.orderInsertCount++;
		return 0;
	}
	int ReqOfferInsert(const DstarApiReqOfferInsertField* pOffer) override { (void)pOffer; return 0; }
	int ReqOfferInsertNew(const DstarApiReqOfferInsertNewField* pOffer) override
	{
		(void)pOffer;
		g_stats.offerInsertNewCount++;
		return g_stats.offerInsertRet;
	}
	int ReqOrderDelete(const DstarApiReqOrderDeleteField* pOrder) override
	{
		g_stats.orderDeleteCount++;
		if (pOrder)
			g_stats.lastDeleteOrderId = pOrder->OrderId;
		return g_stats.orderDeleteRet;
	}
	int ReqCmbOrderInsert(const DstarApiReqCmbOrderInsertField* pCmbOrder) override { (void)pCmbOrder; return 0; }
	int ReqQryFund() override
	{
		g_stats.reqQryFundCount++;
		return g_stats.qryFundRet;
	}
	int ReqQryPosition() override { return 0; }
	const char* GetApiVersion() override { return "mock-1.0.1.19"; }

private:
	IDstarTradeSpi* m_spi;
};

extern "C" __attribute__((visibility("default"))) IDstarTradeApi* CreateDstarTradeApi()
{
	g_stats.createdCount++;
	return new MockDstarApi();
}

extern "C" __attribute__((visibility("default"))) void FreeDstarTradeApi(IDstarTradeApi* pApi)
{
	g_stats.destroyedCount++;
	//IDstarTradeApi has no virtual destructor; cast back to concrete mock type before delete.
	delete static_cast<MockDstarApi*>(pApi);
}
