// 2026-12-21 一次性账实对账工具 (SDK 直连, 独立于 WtUftRunner)
// 用法:
//   esunny_reconcile --query-only
//   esunny_reconcile --cancel-all --sell MA701 33 3320 C --sell MA705 10 2900 C --sell MA705 1 2900 O
#include "DstarTradeApi.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SellReq { std::string code; int qty; double price; char offset; };

static std::string trimCode(const char* s) { return std::string(s); }

class Reconciler : public IDstarTradeSpi {
public:
    IDstarTradeApi* api = nullptr;
    std::atomic<bool> logined{false};
    std::atomic<bool> posReady{false};
    uint32_t accountIndex = 0;
    uint32_t clientSeq = 1000;
    bool queryOnly = false;
    bool cancelAll = false;
    std::vector<SellReq> sells;
    std::map<std::string, std::pair<int,int>> positions; // code -> (long, short)
    std::vector<DstarApiOrderField> liveOrders;
    std::mutex mtx;

    void OnFrontDisconnected() override { fprintf(stderr, "[reconcile] OnFrontDisconnected\n"); }
    void OnRspError(DstarApiErrorCodeType e) override { fprintf(stderr, "[reconcile] OnRspError %d\n", e); }
    void OnRspUserLogin(const DstarApiRspLoginField* p) override {
        if (p->ErrorCode == 0) {
            accountIndex = p->AccountIndex;
            logined = true;
            printf("[reconcile] Login OK TradeDate=%s AccountIndex=%u\n", p->TradeDate, accountIndex);
        } else {
            fprintf(stderr, "[reconcile] Login FAIL ErrorCode=%u\n", p->ErrorCode);
        }
    }
    void OnRspPwdMod(const DstarApiRspPwdModField*) override {}
    void OnRspSubmitInfo(const DstarApiRspSubmitInfoField*) override {}
    std::map<std::string,int> contractIdx;
    void OnRspContract(const DstarApiContractField* p) override {
        if (p) { std::lock_guard<std::mutex> lk(mtx); contractIdx[p->ContractNo] = (int)p->ContractIndex; }
    }
    void OnRspCmbContract(const DstarApiCmbContractField*) override {}
    void OnRspSeat(const DstarApiSeatField*) override {}
    void OnRspTrdFeeParam(const DstarApiTrdFeeParamField*) override {}
    void OnRspTrdMarParam(const DstarApiTrdMarParamField*) override {}
    void OnRspTradeRight(const DstarApiTradeRightField*) override {}
    void OnRspAccountCommList(const DstarApiAccountCommListField*) override {}
    void OnRspTrdExchangeState(const DstarApiTrdExchangeStateField*) override {}
    void OnRspFund(const DstarApiFundField*) override {}
    void OnRspPrePosition(const DstarApiPrePositionField*) override {}
    void OnRspPosition(const DstarApiPositionField* p) override {
        if (!p) return;
        std::lock_guard<std::mutex> lk(mtx);
        auto& v = positions[p->ContractNo];
        v.first = (int)p->PreBuyQty + (int)p->TodayBuyQty;
        v.second = (int)p->PreSellQty + (int)p->TodaySellQty;
        printf("[reconcile] SNAP POS %s long=%d short=%d\n", p->ContractNo, v.first, v.second);
    }
    void OnRspOrder(const DstarApiOrderField* p) override {
        if (!p) return;
        char st = p->OrderState;
        if (st != '7' && st != '8' && st != 'B' && st != 'C' && st != 'D' && p->OrderQty > p->MatchQty) {
            std::lock_guard<std::mutex> lk(mtx);
            liveOrders.push_back(*p);
            printf("[reconcile] LIVE ORDER: %s OrderId=%lld dir=%c off=%c qty=%d match=%d px=%.1f\n",
                   p->ContractNo1, (long long)p->OrderId, p->Direct, p->Offset,
                   (int)p->OrderQty, (int)p->MatchQty, (double)p->OrderPrice);
        }
    }
    void OnRspOffer(const DstarApiOfferField*) override {}
    void OnRspMatch(const DstarApiMatchField*) override {}
    void OnRspCashInOut(const DstarApiCashInOutField*) override {}
    void OnApiReady(const DstarApiSerialIdType) override { printf("[reconcile] OnApiReady\n"); }
    void OnRspUdpAuth(const DstarApiRspUdpAuthField*) override {}
    void OnRspOrderInsert(const DstarApiRspOrderInsertField* p) override {
        printf("[reconcile] RspOrderInsert OrderId=%lld Err=%u Ref=%u\n",
               (long long)p->OrderId, p->ErrCode, (unsigned)p->Reference);
    }
    void OnRspOfferInsert(const DstarApiRspOfferInsertField*) override {}
    void OnRspOrderDelete(const DstarApiRspOrderDeleteField* p) override {
        printf("[reconcile] RspOrderDelete OrderId=%lld Err=%u\n", (long long)p->OrderId, p->ErrCode);
    }
    void OnRspLastReqId(const DstaApiRspLastReqIdField*) override {}
    void OnRtnPwdMod(const DstarApiPwdModField*) override {}
    void OnRtnOrder(const DstarApiOrderField*) override {}
    void OnRtnMatch(const DstarApiMatchField* p) override {
        if (p) printf("[reconcile] MATCH %s dir=%c off=%c qty=%d px=%.1f CloseProfit=%.1f\n",
                      p->ContractNo, p->Direct, p->Offset, (int)p->MatchQty, (double)p->MatchPrice, (double)p->CloseProfit);
    }
    void OnRtnCashInOut(const DstarApiCashInOutField*) override {}
    void OnRtnOffer(const DstarApiOfferField*) override {}
    void OnRtnEnquiry(const DstarApiEnquiryField*) override {}
    void OnRtnTrdExchangeState(const DstarApiTrdExchangeStateField*) override {}
    void OnRtnPosiProfit(const DstarApiPosiProfitField*) override {}
    void OnRtnSeat(const DstarApiSeatField*) override {}
    void OnRtnTradeRight(const DstarApiTradeRightField*) override {}
    void OnRtnTradeRightDel(const DstarApiTradeRightDelField*) override {}
    void OnRspQryPosition(const DstarApiPositionField* p, bool last) override {
        if (p) {
            std::lock_guard<std::mutex> lk(mtx);
            auto& v = positions[p->ContractNo];
            v.first = (int)p->PreBuyQty + (int)p->TodayBuyQty;
            v.second = (int)p->PreSellQty + (int)p->TodaySellQty;
        }
        if (last) posReady = true;
    }
    void OnRspQryFund(const DstarApiFundField*) override {}

    void dumpPositions(const char* tag) {
        std::lock_guard<std::mutex> lk(mtx);
        printf("=== %s ===\n", tag);
        for (auto& [code, v] : positions) {
            if (v.first == 0 && v.second == 0) continue;
            int net = v.first - v.second;
            printf("  %-8s long=%d short=%d net=%+d\n", code.c_str(), v.first, v.second, net);
        }
        printf("  (live orders tracked: %zu)\n", liveOrders.size());
    }
};

int main(int argc, char** argv) {
    Reconciler rec;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--query-only") rec.queryOnly = true;
        else if (a == "--cancel-all") rec.cancelAll = true;
        else if (a == "--sell" && i + 4 < argc) {
            rec.sells.push_back({argv[i+1], atoi(argv[i+2]), atof(argv[i+3]), argv[i+4][0]});
            i += 4;
        }
    }

    IDstarTradeApi* api = CreateDstarTradeApi();
    rec.api = api;
    api->RegisterSpi(&rec);
    const char* ip = "61.163.243.173";
    api->RegisterFrontAddress((char*)ip, 6668);
    api->SetApiLogPath((char*)"/tmp/esunny_reconcile_flow/");
    api->SetCpuId(0, 1);
    api->SetSubscribeStartId(-1);

    DstarApiReqLoginField login{};
    strncpy(login.AccountNo, "Q1071972620", sizeof(login.AccountNo)-1);
    strncpy(login.Password, "Hyzb@1234", sizeof(login.Password)-1);
    strncpy(login.AppId, "Demo_TestCollect", sizeof(login.AppId)-1);
    strncpy(login.LicenseNo, "Demo_TestCollect", sizeof(login.LicenseNo)-1);
    api->SetLoginInfo(&login);

    char sysinfo[1024] = {0}; int len = 1024; unsigned int ver = 0;
    if (api->GetSystemInfo(sysinfo, &len, &ver) == 0) {
        DstarApiSubmitInfoField si{};
        strncpy(si.AccountNo, login.AccountNo, sizeof(si.AccountNo)-1);
        si.AuthType = DSTAR_API_AUTHTYPE_DIRECT;
        si.AuthKeyVersion = ver;
        memcpy(si.SystemInfo, sysinfo, len);
        strncpy(si.LicenseNo, login.LicenseNo, sizeof(si.LicenseNo)-1);
        strncpy(si.ClientAppId, login.AppId, sizeof(si.ClientAppId)-1);
        api->SetSubmitInfo(&si);
    }

    int ret = api->Init();
    if (ret != 0) { fprintf(stderr, "Init failed %d\n", ret); return 2; }

    for (int i = 0; i < 100 && !rec.logined; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!rec.logined) { fprintf(stderr, "Login timeout\n"); return 3; }
    std::this_thread::sleep_for(std::chrono::seconds(4));

    rec.api->ReqQryPosition();
    for (int i = 0; i < 80 && !rec.posReady; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    rec.dumpPositions("BEFORE");

    if (!rec.queryOnly) {
        if (rec.cancelAll) {
            std::lock_guard<std::mutex> lk(rec.mtx);
            for (auto& o : rec.liveOrders) {
                DstarApiReqOrderDeleteField del{};
                del.AccountIndex = rec.accountIndex;
                del.ClientReqId = ++rec.clientSeq;
                del.SeatIndex = 0; // 0=报单席位轮询
                del.OrderId = o.OrderId;
                int r = rec.api->ReqOrderDelete(&del);
                printf("[reconcile] Cancel OrderId=%lld ret=%d\n", (long long)o.OrderId, r);
            }
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
        for (auto& s : rec.sells) {
            DstarApiReqOrderInsertField req{};
            req.Direct = DSTAR_API_DIRECT_SELL;
            req.Offset = (s.offset == 'C') ? DSTAR_API_OFFSET_CLOSE : DSTAR_API_OFFSET_OPEN;
            req.Hedge = DSTAR_API_HEDGE_SPECULATE;
            req.OrderType = DSTAR_API_ORDERTYPE_LIMIT;
            req.ValidType = DSTAR_API_VALID_IOC; // FAK
            req.SeatIndex = 0;
            req.AccountIndex = rec.accountIndex;
            { std::lock_guard<std::mutex> lk(rec.mtx);
              if (rec.contractIdx.count(s.code)) req.ContractIndex = rec.contractIdx[s.code];
              else { fprintf(stderr, "no contract index for %s\n", s.code.c_str()); continue; } }
            strncpy(req.ContractNo, s.code.c_str(), sizeof(req.ContractNo)-1);
            req.OrderQty = s.qty;
            req.MinQty = 0;
            req.OrderPrice = s.price;
            req.ClientReqId = ++rec.clientSeq;
            int r = rec.api->ReqOrderInsert(&req);
            printf("[reconcile] SELL %s qty=%d px=%.1f off=%c ret=%d\n", s.code.c_str(), s.qty, s.price, s.offset, r);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        std::this_thread::sleep_for(std::chrono::seconds(3));
        rec.posReady = false;
        rec.positions.clear();
        rec.api->ReqQryPosition();
        for (int i = 0; i < 80 && !rec.posReady; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rec.dumpPositions("AFTER");
    }

    rec.api->RegisterSpi(nullptr);
    FreeDstarTradeApi(api);
    return 0;
}
