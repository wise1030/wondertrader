// 2026-12-21 P0: Mock SPI vtable 拦截测试（替代对 dlopen 架构无效的 nm 符号核验）
// 直接驱动真实 QuoteProbeSpi / EsunnyProbeSpi，无需加载任何柜台 SDK 动态库。
#include "../API/CTP6.3.15/ThostFtdcTraderApi.h"
#include "../API/API_V1.0.1.19/DstarTradeApi.h"
#include "../API/API_V1.0.1.19/DstarTradeApiStruct.h"
#include "../API/API_V1.0.1.19/DstarTradeApiError.h"
#include "../Share/DLLHelper.hpp"
#include "mock_ctp_trader_api.h"
#include "mock_dstar_trade_api.h"
#include "../ProbeCheckOnly.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define WT_PROBE_TEST_NO_MAIN
namespace ctp_probe {
#include "../QuoteProbe.cpp"
}
namespace esunny_probe {
#include "../EsunnyQuoteProbe.cpp"
}
#undef WT_PROBE_TEST_NO_MAIN

namespace
{
void test_ctp_check_only_spi_zero_mutations()
{
    ctp_probe::g_cfg.mode = wt_probe::ProbeMode::CheckOnly;
    ctp_probe::g_cfg.broker = "9999";
    ctp_probe::g_cfg.user = "test_acct";
    ctp_probe::g_cfg.pass = "test_pass";
    ctp_probe::g_cfg.appid = "test_app";
    ctp_probe::g_cfg.authcode = "test_auth";
    ctp_probe::g_cfg.instrument = "cu2701C70000";
    ctp_probe::g_cfg.exchange = "SHFE";
    ctp_probe::g_cfg.listenSec = 1;

    MockCThostFtdcTraderApi api;
    ctp_probe::QuoteProbeSpi spi;
    spi.m_api = &api;

    CThostFtdcRspInfoField ok{};
    spi.OnFrontConnected();
    spi.OnRspAuthenticate(nullptr, &ok, 1, true);

    CThostFtdcRspUserLoginField login{};
    login.FrontID = 1;
    login.SessionID = 2;
    std::strcpy(login.TradingDay, "20261221");
    spi.OnRspUserLogin(&login, &ok, 2, true);

    spi.OnRspSettlementInfoConfirm(nullptr, &ok, 3, true);

    CThostFtdcInstrumentField inst{};
    std::strcpy(inst.InstrumentID, "cu2701C70000");
    inst.PriceTick = 0.02;
    inst.VolumeMultiple = 5;
    spi.OnRspQryInstrument(&inst, &ok, 4, true);

    CThostFtdcDepthMarketDataField md{};
    md.LastPrice = 70000.0;
    md.UpperLimitPrice = 80000.0;
    md.LowerLimitPrice = 60000.0;
    spi.OnRspQryDepthMarketData(&md, &ok, 5, true);

    assert(api.mutatingCalls == 0);
    assert(api.settlementConfirmCalls == 1);
    assert(spi.m_logged.load());
    assert(spi.m_qryForQuoteSent.load());
    assert(!spi.m_done.load());

    // 即使控制流误入主动函数，Guard 也必须全部拦截
    spi.sendOrder();
    spi.sendQuote();
    spi.sendQuoteAction();
    assert(api.mutatingCalls == 0);
    assert(spi.m_done.load());
    std::cout << "  PASS test_ctp_check_only_spi_zero_mutations" << std::endl;
}

void test_ctp_login_failure_finishes_immediately()
{
    ctp_probe::g_cfg.mode = wt_probe::ProbeMode::CheckOnly;
    MockCThostFtdcTraderApi api;
    ctp_probe::QuoteProbeSpi spi;
    spi.m_api = &api;
    spi.OnFrontConnected();
    CThostFtdcRspInfoField err{};
    err.ErrorID = 3;
    std::strcpy(err.ErrorMsg, "bad credential");
    spi.OnRspUserLogin(nullptr, &err, 1, true);
    assert(spi.m_done.load());
    assert(spi.m_loginFailed.load());
    assert(!spi.m_logged.load());
    std::cout << "  PASS test_ctp_login_failure_finishes_immediately" << std::endl;
}

void test_esunny_check_only_spi_mappings_and_concurrent_callbacks()
{
    esunny_probe::g_cfg.contract = "MA701";
    esunny_probe::g_cfg.listenSec = 1;
    MockIDstarTradeApi api;
    esunny_probe::EsunnyProbeSpi spi;
    spi.api = &api;
    spi.targetUpper = "MA701";

    DstarApiRspLoginField login{};
    login.AccountIndex = 3;
    login.ErrorCode = 0;
    std::memset(login.AccountNo, 'A', sizeof(login.AccountNo));	// 满长无 NUL
    std::memcpy(login.TradeDate, "20261221", 8);
    spi.OnRspUserLogin(&login);

    DstarApiContractField c{};
    std::strcpy(c.ContractNo, "MA701");
    c.ExchangeId = 'F';	// GFEX（旧实现未知所一律误标 GFEX，现验证 'F' 正确映射且 'S' 不混淆）
    c.ContractTickSize = 1.0;
    c.ContractSize = 10;
    c.LimitUpPrice = 3000.0;
    c.LimitDownPrice = 2000.0;
    spi.OnRspContract(&c);

    DstarApiContractField shfe{};
    std::strcpy(shfe.ContractNo, "MA701");
    shfe.ExchangeId = 'S';
    spi.OnRspContract(&shfe);

    DstarApiTradeRightField emptyComm{};
    emptyComm.BuyTradeRight = '1';
    spi.OnRspTradeRight(&emptyComm);	// 空 CommodityNo 必须忽略

    DstarApiTradeRightField tr{};
    std::strcpy(tr.CommodityNo, "MA");
    tr.BuyTradeRight = '0';
    tr.SellTradeRight = '2';
    spi.OnRspTradeRight(&tr);

    DstarApiEnquiryField enq{};
    std::memset(enq.EnquiryNo, 'E', sizeof(enq.EnquiryNo));	// 满长无 NUL
    std::strcpy(enq.ContractNo, "MA701");
    enq.Direct = 'B';

    // 并发回调 + 主线程输出报告，验证互斥快照无数据竞争
    std::thread writer([&]() {
        for (int i = 0; i < 200; ++i)
            spi.OnRtnEnquiry(&enq);
    });
    spi.OnApiReady(100);
    spi.dumpReport(1);
    writer.join();
    spi.dumpReport(1);	// 幂等

    {
        std::lock_guard<std::mutex> lk(spi.reportMtx);
        assert(spi.report.instrumentFound);
        assert(spi.report.exchange == "SHFE");	// 最后一次匹配回报为 'S'
        assert(spi.report.volumeMultiple == 10);
        assert(spi.report.hasTradeRightInfo);
        assert(spi.report.buyTradeRight == '0');
        assert(spi.report.sellTradeRight == '2');
        assert(spi.report.sampleRfqId.size() == sizeof(enq.EnquiryNo));
        assert(spi.report.accountOrFront.find("UdpAuthCode") == std::string::npos);
        assert(spi.report.enquiryCount == 200);
    }
    assert(api.mutatingCalls == 0);
    std::cout << "  PASS test_esunny_check_only_spi_mappings_and_concurrent_callbacks" << std::endl;
}
}

int main()
{
    std::cout << "Probe SPI mock tests:" << std::endl;
    test_ctp_check_only_spi_zero_mutations();
    test_ctp_login_failure_finishes_immediately();
    test_esunny_check_only_spi_mappings_and_concurrent_callbacks();
    std::cout << "All Probe SPI mock tests passed" << std::endl;
    return 0;
}
