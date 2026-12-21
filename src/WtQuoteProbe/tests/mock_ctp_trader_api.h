#pragma once
// Auto-generated mock of CThostFtdcTraderApi for probe SPI tests (no SDK .so required).
#include <string>
#include <vector>
#include "ThostFtdcTraderApi.h"

class MockCThostFtdcTraderApi : public CThostFtdcTraderApi
{
public:
    int mutatingCalls = 0;
    int settlementConfirmCalls = 0;
    std::vector<std::string> calls;
    void Release() override { return; }
    void Init() override { return; }
    int Join() override { return {}; }
    const char * GetTradingDay() override { return {}; }
    void RegisterFront(char *pszFrontAddress) override { return; }
    void RegisterNameServer(char *pszNsAddress) override { return; }
    void RegisterFensUserInfo(CThostFtdcFensUserInfoField * pFensUserInfo) override { return; }
    void RegisterSpi(CThostFtdcTraderSpi *pSpi) override { return; }
    void SubscribePrivateTopic(THOST_TE_RESUME_TYPE nResumeType) override { return; }
    void SubscribePublicTopic(THOST_TE_RESUME_TYPE nResumeType) override { return; }
    int ReqAuthenticate(CThostFtdcReqAuthenticateField *pReqAuthenticateField, int nRequestID) override { return {}; }
    int RegisterUserSystemInfo(CThostFtdcUserSystemInfoField *pUserSystemInfo) override { return {}; }
    int SubmitUserSystemInfo(CThostFtdcUserSystemInfoField *pUserSystemInfo) override { return {}; }
    int ReqUserLogin(CThostFtdcReqUserLoginField *pReqUserLoginField, int nRequestID) override { return {}; }
    int ReqUserLogout(CThostFtdcUserLogoutField *pUserLogout, int nRequestID) override { return {}; }
    int ReqUserPasswordUpdate(CThostFtdcUserPasswordUpdateField *pUserPasswordUpdate, int nRequestID) override { return {}; }
    int ReqTradingAccountPasswordUpdate(CThostFtdcTradingAccountPasswordUpdateField *pTradingAccountPasswordUpdate, int nRequestID) override { return {}; }
    int ReqUserAuthMethod(CThostFtdcReqUserAuthMethodField *pReqUserAuthMethod, int nRequestID) override { return {}; }
    int ReqGenUserCaptcha(CThostFtdcReqGenUserCaptchaField *pReqGenUserCaptcha, int nRequestID) override { return {}; }
    int ReqGenUserText(CThostFtdcReqGenUserTextField *pReqGenUserText, int nRequestID) override { return {}; }
    int ReqUserLoginWithCaptcha(CThostFtdcReqUserLoginWithCaptchaField *pReqUserLoginWithCaptcha, int nRequestID) override { return {}; }
    int ReqUserLoginWithText(CThostFtdcReqUserLoginWithTextField *pReqUserLoginWithText, int nRequestID) override { return {}; }
    int ReqUserLoginWithOTP(CThostFtdcReqUserLoginWithOTPField *pReqUserLoginWithOTP, int nRequestID) override { return {}; }
    int ReqOrderInsert(CThostFtdcInputOrderField *pInputOrder, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqOrderInsert"); return {}; }
    int ReqParkedOrderInsert(CThostFtdcParkedOrderField *pParkedOrder, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqParkedOrderInsert"); return {}; }
    int ReqParkedOrderAction(CThostFtdcParkedOrderActionField *pParkedOrderAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqParkedOrderAction"); return {}; }
    int ReqOrderAction(CThostFtdcInputOrderActionField *pInputOrderAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqOrderAction"); return {}; }
    int ReqQueryMaxOrderVolume(CThostFtdcQueryMaxOrderVolumeField *pQueryMaxOrderVolume, int nRequestID) override { return {}; }
    int ReqSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField *pSettlementInfoConfirm, int nRequestID) override { ++settlementConfirmCalls; calls.push_back("ReqSettlementInfoConfirm"); return {}; }
    int ReqRemoveParkedOrder(CThostFtdcRemoveParkedOrderField *pRemoveParkedOrder, int nRequestID) override { return {}; }
    int ReqRemoveParkedOrderAction(CThostFtdcRemoveParkedOrderActionField *pRemoveParkedOrderAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqRemoveParkedOrderAction"); return {}; }
    int ReqExecOrderInsert(CThostFtdcInputExecOrderField *pInputExecOrder, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqExecOrderInsert"); return {}; }
    int ReqExecOrderAction(CThostFtdcInputExecOrderActionField *pInputExecOrderAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqExecOrderAction"); return {}; }
    int ReqForQuoteInsert(CThostFtdcInputForQuoteField *pInputForQuote, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqForQuoteInsert"); return {}; }
    int ReqQuoteInsert(CThostFtdcInputQuoteField *pInputQuote, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqQuoteInsert"); return {}; }
    int ReqQuoteAction(CThostFtdcInputQuoteActionField *pInputQuoteAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqQuoteAction"); return {}; }
    int ReqBatchOrderAction(CThostFtdcInputBatchOrderActionField *pInputBatchOrderAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqBatchOrderAction"); return {}; }
    int ReqOptionSelfCloseInsert(CThostFtdcInputOptionSelfCloseField *pInputOptionSelfClose, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqOptionSelfCloseInsert"); return {}; }
    int ReqOptionSelfCloseAction(CThostFtdcInputOptionSelfCloseActionField *pInputOptionSelfCloseAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqOptionSelfCloseAction"); return {}; }
    int ReqCombActionInsert(CThostFtdcInputCombActionField *pInputCombAction, int nRequestID) override { ++mutatingCalls; calls.push_back("ReqCombActionInsert"); return {}; }
    int ReqQryOrder(CThostFtdcQryOrderField *pQryOrder, int nRequestID) override { return {}; }
    int ReqQryTrade(CThostFtdcQryTradeField *pQryTrade, int nRequestID) override { return {}; }
    int ReqQryInvestorPosition(CThostFtdcQryInvestorPositionField *pQryInvestorPosition, int nRequestID) override { return {}; }
    int ReqQryTradingAccount(CThostFtdcQryTradingAccountField *pQryTradingAccount, int nRequestID) override { return {}; }
    int ReqQryInvestor(CThostFtdcQryInvestorField *pQryInvestor, int nRequestID) override { return {}; }
    int ReqQryTradingCode(CThostFtdcQryTradingCodeField *pQryTradingCode, int nRequestID) override { return {}; }
    int ReqQryInstrumentMarginRate(CThostFtdcQryInstrumentMarginRateField *pQryInstrumentMarginRate, int nRequestID) override { return {}; }
    int ReqQryInstrumentCommissionRate(CThostFtdcQryInstrumentCommissionRateField *pQryInstrumentCommissionRate, int nRequestID) override { return {}; }
    int ReqQryExchange(CThostFtdcQryExchangeField *pQryExchange, int nRequestID) override { return {}; }
    int ReqQryProduct(CThostFtdcQryProductField *pQryProduct, int nRequestID) override { return {}; }
    int ReqQryInstrument(CThostFtdcQryInstrumentField *pQryInstrument, int nRequestID) override { return {}; }
    int ReqQryDepthMarketData(CThostFtdcQryDepthMarketDataField *pQryDepthMarketData, int nRequestID) override { return {}; }
    int ReqQrySettlementInfo(CThostFtdcQrySettlementInfoField *pQrySettlementInfo, int nRequestID) override { return {}; }
    int ReqQryTransferBank(CThostFtdcQryTransferBankField *pQryTransferBank, int nRequestID) override { return {}; }
    int ReqQryInvestorPositionDetail(CThostFtdcQryInvestorPositionDetailField *pQryInvestorPositionDetail, int nRequestID) override { return {}; }
    int ReqQryNotice(CThostFtdcQryNoticeField *pQryNotice, int nRequestID) override { return {}; }
    int ReqQrySettlementInfoConfirm(CThostFtdcQrySettlementInfoConfirmField *pQrySettlementInfoConfirm, int nRequestID) override { return {}; }
    int ReqQryInvestorPositionCombineDetail(CThostFtdcQryInvestorPositionCombineDetailField *pQryInvestorPositionCombineDetail, int nRequestID) override { return {}; }
    int ReqQryCFMMCTradingAccountKey(CThostFtdcQryCFMMCTradingAccountKeyField *pQryCFMMCTradingAccountKey, int nRequestID) override { return {}; }
    int ReqQryEWarrantOffset(CThostFtdcQryEWarrantOffsetField *pQryEWarrantOffset, int nRequestID) override { return {}; }
    int ReqQryInvestorProductGroupMargin(CThostFtdcQryInvestorProductGroupMarginField *pQryInvestorProductGroupMargin, int nRequestID) override { return {}; }
    int ReqQryExchangeMarginRate(CThostFtdcQryExchangeMarginRateField *pQryExchangeMarginRate, int nRequestID) override { return {}; }
    int ReqQryExchangeMarginRateAdjust(CThostFtdcQryExchangeMarginRateAdjustField *pQryExchangeMarginRateAdjust, int nRequestID) override { return {}; }
    int ReqQryExchangeRate(CThostFtdcQryExchangeRateField *pQryExchangeRate, int nRequestID) override { return {}; }
    int ReqQrySecAgentACIDMap(CThostFtdcQrySecAgentACIDMapField *pQrySecAgentACIDMap, int nRequestID) override { return {}; }
    int ReqQryProductExchRate(CThostFtdcQryProductExchRateField *pQryProductExchRate, int nRequestID) override { return {}; }
    int ReqQryProductGroup(CThostFtdcQryProductGroupField *pQryProductGroup, int nRequestID) override { return {}; }
    int ReqQryMMInstrumentCommissionRate(CThostFtdcQryMMInstrumentCommissionRateField *pQryMMInstrumentCommissionRate, int nRequestID) override { return {}; }
    int ReqQryMMOptionInstrCommRate(CThostFtdcQryMMOptionInstrCommRateField *pQryMMOptionInstrCommRate, int nRequestID) override { return {}; }
    int ReqQryInstrumentOrderCommRate(CThostFtdcQryInstrumentOrderCommRateField *pQryInstrumentOrderCommRate, int nRequestID) override { return {}; }
    int ReqQrySecAgentTradingAccount(CThostFtdcQryTradingAccountField *pQryTradingAccount, int nRequestID) override { return {}; }
    int ReqQrySecAgentCheckMode(CThostFtdcQrySecAgentCheckModeField *pQrySecAgentCheckMode, int nRequestID) override { return {}; }
    int ReqQrySecAgentTradeInfo(CThostFtdcQrySecAgentTradeInfoField *pQrySecAgentTradeInfo, int nRequestID) override { return {}; }
    int ReqQryOptionInstrTradeCost(CThostFtdcQryOptionInstrTradeCostField *pQryOptionInstrTradeCost, int nRequestID) override { return {}; }
    int ReqQryOptionInstrCommRate(CThostFtdcQryOptionInstrCommRateField *pQryOptionInstrCommRate, int nRequestID) override { return {}; }
    int ReqQryExecOrder(CThostFtdcQryExecOrderField *pQryExecOrder, int nRequestID) override { return {}; }
    int ReqQryForQuote(CThostFtdcQryForQuoteField *pQryForQuote, int nRequestID) override { return {}; }
    int ReqQryQuote(CThostFtdcQryQuoteField *pQryQuote, int nRequestID) override { return {}; }
    int ReqQryOptionSelfClose(CThostFtdcQryOptionSelfCloseField *pQryOptionSelfClose, int nRequestID) override { return {}; }
    int ReqQryInvestUnit(CThostFtdcQryInvestUnitField *pQryInvestUnit, int nRequestID) override { return {}; }
    int ReqQryCombInstrumentGuard(CThostFtdcQryCombInstrumentGuardField *pQryCombInstrumentGuard, int nRequestID) override { return {}; }
    int ReqQryCombAction(CThostFtdcQryCombActionField *pQryCombAction, int nRequestID) override { return {}; }
    int ReqQryTransferSerial(CThostFtdcQryTransferSerialField *pQryTransferSerial, int nRequestID) override { return {}; }
    int ReqQryAccountregister(CThostFtdcQryAccountregisterField *pQryAccountregister, int nRequestID) override { return {}; }
    int ReqQryContractBank(CThostFtdcQryContractBankField *pQryContractBank, int nRequestID) override { return {}; }
    int ReqQryParkedOrder(CThostFtdcQryParkedOrderField *pQryParkedOrder, int nRequestID) override { return {}; }
    int ReqQryParkedOrderAction(CThostFtdcQryParkedOrderActionField *pQryParkedOrderAction, int nRequestID) override { return {}; }
    int ReqQryTradingNotice(CThostFtdcQryTradingNoticeField *pQryTradingNotice, int nRequestID) override { return {}; }
    int ReqQryBrokerTradingParams(CThostFtdcQryBrokerTradingParamsField *pQryBrokerTradingParams, int nRequestID) override { return {}; }
    int ReqQryBrokerTradingAlgos(CThostFtdcQryBrokerTradingAlgosField *pQryBrokerTradingAlgos, int nRequestID) override { return {}; }
    int ReqQueryCFMMCTradingAccountToken(CThostFtdcQueryCFMMCTradingAccountTokenField *pQueryCFMMCTradingAccountToken, int nRequestID) override { return {}; }
    int ReqFromBankToFutureByFuture(CThostFtdcReqTransferField *pReqTransfer, int nRequestID) override { return {}; }
    int ReqFromFutureToBankByFuture(CThostFtdcReqTransferField *pReqTransfer, int nRequestID) override { return {}; }
    int ReqQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField *pReqQueryAccount, int nRequestID) override { return {}; }
};
