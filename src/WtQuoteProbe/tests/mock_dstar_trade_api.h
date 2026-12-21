#pragma once
// Auto-generated mock of IDstarTradeApi for probe SPI tests (no SDK .so required).
#include <string>
#include <vector>
#include "DstarTradeApi.h"

class MockIDstarTradeApi : public IDstarTradeApi
{
public:
    int mutatingCalls = 0;
    int settlementConfirmCalls = 0;
    std::vector<std::string> calls;
    void RegisterSpi(IDstarTradeSpi *pSpi) override { return; }
    void RegisterFrontAddress(DstarApiIpType pIp, DstarApiPortType nPort) override { return; }
    void SetApiLogPath(DstarApiPathType pPath) override { return; }
    void SetLoginInfo(DstarApiReqLoginField *pLoginInfo) override { return; }
    void SetCpuId(DstarApiCpuIdType nRecvNoticeDataCpuId, DstarApiCpuIdType nLogCpuId) override { return; }
    void SetSubscribeStartId(DstarApiNoticeSubIdType nStartId) override { return; }
    void SetRealTimeDataFilter(DstarApiRealTimeDataFilterType nFilter) override { return; }
    void SetRunMode(DstarApiRunModeType nMode) override { return; }
    int GetSystemInfo(char* pSystemInfo, int *nLen, unsigned int *nAuthKeyVersion) override { return {}; }
    void SetSubmitInfo(DstarApiSubmitInfoField *pSubmitInfo) override { return; }
    void SetInitQryInfo(DstarApiInitQryInfoField *pInitQryInfo) override { return; }
    int Init() override { return {}; }
    int ReqLastClientReqId() override { return {}; }
    int ReqPwdMod(const DstarApiReqPwdModField *pReqPwdModField) override { return {}; }
    int ReqOrderInsert(const DstarApiReqOrderInsertField *pOrder) override { ++mutatingCalls; calls.push_back("ReqOrderInsert"); return {}; }
    int ReqOfferInsert(const DstarApiReqOfferInsertField *pOffer) override { ++mutatingCalls; calls.push_back("ReqOfferInsert"); return {}; }
    int ReqOfferInsertNew(const DstarApiReqOfferInsertNewField *pOffer) override { ++mutatingCalls; calls.push_back("ReqOfferInsertNew"); return {}; }
    int ReqOrderDelete(const DstarApiReqOrderDeleteField *pOrder) override { ++mutatingCalls; calls.push_back("ReqOrderDelete"); return {}; }
    int ReqCmbOrderInsert(const DstarApiReqCmbOrderInsertField *pCmbOrder) override { ++mutatingCalls; calls.push_back("ReqCmbOrderInsert"); return {}; }
    int ReqQryFund() override { return {}; }
    int ReqQryPosition() override { return {}; }
    const char * GetApiVersion() override { return "mock"; }
};
