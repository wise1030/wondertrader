/*
 * esunny_cleanup.cpp — 易盛(Esunny)账户应急清场与对账工具（独立进程，离线维护窗口使用）
 *
 * 【安全铁律 — 必读】
 * 1. 严禁在 WtUftRunner 运行时运行本工具：同一 Esunny 账号多会话会互踢交易通道！
 *    运行前必须确认 Runner 已停止（推荐用配套 run_cleanup.sh 自动做停机/守护/重启门控）。
 * 2. 编译必须使用与线上 traders/libTraderEsunny.so 完全一致的基线头文件
 *    （默认 git ref 26f7b758，由同目录 build.sh 通过 git archive 隔离提取头文件编译）。
 *    切勿直接用含 RFQ 新增虚函数的开发分支 Includes/ITraderApi.h 编译（虚表错位会段错误/错调）。
 * 3. ITraderSpi::getBaseDataMgr() 必须返回非空桩（TraderEsunny 内 makePositionItem 等直接解引用 m_bdMgr）。
 * 4. WTSEntrustAction::createCancelAction 内部是裸 new —— 必须用 delete 释放，禁止调 ->release()
 *    （池回收接口会访问未初始化池锁导致 SIGSEGV）。WTSEntrust::create 是池分配，才用 ->release()。
 * 5. 下单 WTSEntrust 的 code 必须传交易所裸合约号（如 "MA701"），传 "CZCE.MA701" 会被
 *    getContractIdx 拒绝（ContractIndex not found）。
 * 6. 方向约定（与 TraderAdapter::closeLong/closeShort 一致）：
 *      平多: setDirection(WDT_LONG),  offset = WOT_CLOSE(平昨) / WOT_CLOSETODAY(平今) -> 实际发 SELL
 *      平空: setDirection(WDT_SHORT), offset = WOT_CLOSE(平昨) / WOT_CLOSETODAY(平今) -> 实际发 BUY
 *
 * 【用法】
 *   esunny_cleanup check
 *       只读登录查询持仓与在场挂单后退出（不开仓/撤单，但仍需 Runner 已停机）。
 *   esunny_cleanup cancel
 *       撤销账户内全部在场挂单直至为 0，打印最终持仓后退出。
 *   esunny_cleanup clean <EXCH.CODE:REF_PRICE:TARGET_NET> [更多规格...] [--band TICKS]
 *       1) 撤全账户在场挂单直至为 0（未清零则中止，绝不在有残留挂单时下平仓单）；
 *       2) 逐合约把柜台净持仓调到 TARGET_NET（正=多，负=空），只用纯平仓单（WOT_CLOSE / WOT_CLOSETODAY）；
 *       3) 每轮先撤掉目标合约自身未成交残单并等待持仓查询快照刷新后再计算差额，避免重复平仓超平拒单；
 *       4) 全部达标且无在场挂单时输出机器可读标志 CLEAN_OK 并以 0 退出，否则输出 CLEAN_FAILED 非零退出。
 *
 *   示例（把 MA701 净仓调到 0，参考价 3426）：
 *       esunny_cleanup clean CZCE.MA701:3426:0
 *   REF_PRICE 仅用于构造 ±band ticks 的激进限价保护（FAK 以对手最优价撮合），不保证成交价等于 REF_PRICE。
 */

#include "Includes/ITraderApi.h"
#include "Includes/IBaseDataMgr.h"
#include "Includes/WTSContractInfo.hpp"
#include "Includes/WTSVariant.hpp"
#include "Includes/WTSDataDef.hpp"
#include "Includes/WTSTradeDef.hpp"
#include "Includes/WTSError.hpp"

#include <dlfcn.h>
#include <execinfo.h>
#include <csignal>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <map>
#include <vector>
#include <mutex>
#include <atomic>
#include <chrono>
#include <thread>
#include <sstream>

using namespace wtp;

namespace {

std::string baseCode(const char* c) {
    std::string s = c ? c : "";
    size_t p = s.find('.');
    return p != std::string::npos ? s.substr(p + 1) : s;
}

struct PosInfo {
    double total = 0;
    double availPre = 0;
    double availNew = 0;
    double avgPrice = 0;
};

struct OrdInfo {
    std::string oid, eid, code, exchg, usertag;
    double volLeft = 0, vol = 0;
    int state = 0, dir = 0, off = 0;
};

struct TargetSpec {
    std::string exchg;   // e.g. "CZCE"
    std::string code;    // e.g. "MA701" (裸合约号)
    double refPrice = 0; // 限价保护锚定价
    double targetNet = 0;
};

std::mutex g_mtx;
std::map<std::string, PosInfo> g_pos; // key = shortCode + ":" + (int)dir (WDT_LONG='0'=48, WDT_SHORT='1'=49)
std::map<std::string, OrdInfo> g_ord;
std::atomic<uint64_t> g_posSeq{0};
std::atomic<uint64_t> g_ordSeq{0};
std::atomic<bool> g_loginOk{false};

std::string posKey(const std::string& code, WTSDirectionType dir) {
    return code + ":" + std::to_string((int)dir);
}

void segvHandler(int) {
    void* bt[32];
    int n = backtrace(bt, 32);
    const char msg[] = "SIGSEGV in esunny_cleanup, backtrace:\n";
    ssize_t unused = write(2, msg, sizeof(msg) - 1);
    (void)unused;
    backtrace_symbols_fd(bt, n, 2);
    _exit(139);
}

// 最小 IBaseDataMgr 桩：TraderEsunny 仅调用 getContract（全文件 9 处），惰性构造有效合约信息防 null 解引用
class MiniBDM : public IBaseDataMgr {
    std::mutex m_mtx;
    std::map<std::string, WTSContractInfo*> m_cts;
    std::map<std::string, WTSCommodityInfo*> m_coms;
public:
    WTSCommodityInfo* getCommodity(const char*) override { return nullptr; }
    WTSCommodityInfo* getCommodity(const char*, const char*) override { return nullptr; }
    WTSContractInfo* getContract(const char* code, const char* exchg = "", uint32_t = 0) override {
        if (!code) return nullptr;
        std::string c = baseCode(code);
        std::string ex = (exchg && *exchg) ? exchg : "CZCE";
        std::lock_guard<std::mutex> lk(m_mtx);
        if (m_cts.count(c)) return m_cts[c];
        std::string pid;
        for (char ch : c) { if (ch >= 'A' && ch <= 'Z') pid.push_back(ch + 32); else if (ch >= 'a' && ch <= 'z') pid.push_back(ch); else break; }
        if (pid.empty()) pid = "xx";
        uint32_t vs = (pid == "ec") ? 50 : 10;
        WTSCommodityInfo* ci = WTSCommodityInfo::create(pid.c_str(), pid.c_str(), ex.c_str(), "1", "1", "CNY");
        ci->setVolScale(vs);
        WTSContractInfo* ct = WTSContractInfo::create(c.c_str(), c.c_str(), ex.c_str(), pid.c_str());
        ct->setCommInfo(ci);
        m_cts[c] = ct;
        m_coms[pid] = ci;
        return ct;
    }
    WTSArray* getContracts(const char* = "", uint32_t = 0) override { return nullptr; }
    WTSSessionInfo* getSession(const char*) override { return nullptr; }
    WTSSessionInfo* getSessionByCode(const char*, const char* = "") override { return nullptr; }
    WTSArray* getAllSessions() override { return nullptr; }
    bool isHoliday(const char*, uint32_t, bool = false) override { return false; }
    uint32_t calcTradingDate(const char*, uint32_t, uint32_t, bool = false) override { return 0; }
    uint64_t getBoundaryTime(const char*, uint32_t, bool = false, bool = true) override { return 0; }
};

MiniBDM g_bdm;

class Spi : public ITraderSpi {
public:
    IBaseDataMgr* getBaseDataMgr() override { return &g_bdm; }
    void handleTraderLog(WTSLogLevel ll, const char* message) override {
        if (ll >= LL_WARN) {
            std::lock_guard<std::mutex> lk(g_mtx);
            printf("[TLOG %d] %s\n", (int)ll, message ? message : "");
        }
    }
    void handleEvent(WTSTraderEvent e, int32_t ec) override {
        printf("[EVENT] e=%d ec=%d\n", (int)e, ec);
        fflush(stdout);
    }
    void onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate) override {
        g_loginOk.store(bSucc);
        printf("[LOGIN] succ=%d msg=%s tdate=%u\n", (int)bSucc, msg ? msg : "", tradingdate);
        fflush(stdout);
    }
    void onRspPosition(const WTSArray* ay) override {
        if (!ay) return;
        std::lock_guard<std::mutex> lk(g_mtx);
        for (uint32_t i = 0; i < ay->size(); i++) {
            WTSPositionItem* p = const_cast<WTSArray*>(ay)->at<WTSPositionItem>(i);
            if (!p) continue;
            PosInfo& pi = g_pos[posKey(baseCode(p->getCode()), p->getDirection())];
            pi.total = p->getTotalPosition();
            pi.availPre = p->getAvailPrePos();
            pi.availNew = p->getAvailNewPos();
            pi.avgPrice = p->getAvgPrice();
        }
        g_posSeq.fetch_add(1);
    }
    void onRspOrders(const WTSArray* ay) override {
        if (!ay) return;
        std::lock_guard<std::mutex> lk(g_mtx);
        for (uint32_t i = 0; i < ay->size(); i++) {
            WTSOrderInfo* o = const_cast<WTSArray*>(ay)->at<WTSOrderInfo>(i);
            if (!o) continue;
            upsertOrderLocked(o);
        }
        g_ordSeq.fetch_add(1);
    }
    void onPushOrder(WTSOrderInfo* o) override {
        if (!o) return;
        std::lock_guard<std::mutex> lk(g_mtx);
        upsertOrderLocked(o);
        g_ordSeq.fetch_add(1);
    }
    void onPushTrade(WTSTradeInfo* t) override {
        if (!t) return;
        printf("[TRADE] %s dir=%d off=%d qty=%.1f price=%.2f\n",
               t->getCode(), (int)t->getDirection(), (int)t->getOffsetType(), t->getVolume(), t->getPrice());
        fflush(stdout);
    }
    void onRspEntrust(WTSEntrust*, WTSError* err) override {
        if (err) {
            printf("[ENTRUST_ERR] code=%d msg=%s\n", (int)err->getErrorCode(), err->getMessage());
            fflush(stdout);
        }
    }
    void onTraderError(WTSError* err, void* = nullptr) override {
        if (err) {
            printf("[TRADER_ERR] code=%d msg=%s\n", (int)err->getErrorCode(), err->getMessage());
            fflush(stdout);
        }
    }
private:
    static void upsertOrderLocked(WTSOrderInfo* o) {
        OrdInfo oi;
        oi.oid = o->getOrderID();
        oi.eid = o->getEntrustID();
        oi.code = baseCode(o->getCode());
        oi.exchg = o->getExchg();
        oi.usertag = o->getUserTag();
        oi.volLeft = o->getVolLeft();
        oi.vol = o->getVolume();
        oi.state = (int)o->getOrderState();
        oi.dir = (int)o->getDirection();
        oi.off = (int)o->getOffsetType();
        if (!oi.oid.empty()) g_ord[oi.oid] = oi;
    }
};

bool isWorking(const OrdInfo& o) {
    if (o.oid.find('#') != std::string::npos) return false; // 双边报价腿（本工具不下双边报价）
    if (o.volLeft <= 0.01) return false;
    return o.state == (int)WOS_NotTraded_Queuing || o.state == (int)WOS_PartTraded_Queuing
        || o.state == (int)WOS_NotTraded_NotQueuing || o.state == (int)WOS_Submitting;
}

std::vector<OrdInfo> workingOrders(const std::string& filterCode = "") {
    std::lock_guard<std::mutex> lk(g_mtx);
    std::vector<OrdInfo> out;
    for (const auto& kv : g_ord) {
        if (isWorking(kv.second) && (filterCode.empty() || kv.second.code == filterCode))
            out.push_back(kv.second);
    }
    return out;
}

void cancelList(ITraderApi* api, const std::vector<OrdInfo>& list) {
    for (const auto& o : list) {
        WTSEntrustAction* a = WTSEntrustAction::createCancelAction(o.eid.c_str(), o.oid.c_str());
        if (!a) continue;
        a->setActionFlag(WAF_CANCEL);
        int r = api->orderAction(a);
        printf("[CANCEL] oid=%s code=%s left=%.1f ret=%d\n", o.oid.c_str(), o.code.c_str(), o.volLeft, r);
        delete a; // createCancelAction 使用裸 new，禁止 ->release()
    }
    fflush(stdout);
}

void refreshPositions(ITraderApi* api) {
    uint64_t before = g_posSeq.load();
    api->queryPositions();
    for (int i = 0; i < 20; i++) { // 最多等 2s 等新快照
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (g_posSeq.load() != before) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // 留出尾随 position push
}

void printSnapshot(ITraderApi* api, const std::vector<TargetSpec>& targets) {
    refreshPositions(api);
    std::lock_guard<std::mutex> lk(g_mtx);
    printf("=== POSITIONS ===\n");
    for (const auto& kv : g_pos) {
        if (kv.second.total > 0.01)
            printf("  raw %s total=%.1f availPre=%.1f availNew=%.1f avg=%.2f\n",
                   kv.first.c_str(), kv.second.total, kv.second.availPre, kv.second.availNew, kv.second.avgPrice);
    }
    for (const auto& t : targets) {
        double l = 0, s = 0, lp = 0, ln = 0, sp = 0, sn = 0;
        auto il = g_pos.find(posKey(t.code, WDT_LONG));
        auto is = g_pos.find(posKey(t.code, WDT_SHORT));
        if (il != g_pos.end()) { l = il->second.total; lp = il->second.availPre; ln = il->second.availNew; }
        if (is != g_pos.end()) { s = is->second.total; sp = is->second.availPre; sn = is->second.availNew; }
        printf("  TARGET %s.%s: long=%.1f(pre=%.1f,new=%.1f) short=%.1f(pre=%.1f,new=%.1f) net=%.1f target=%.1f\n",
               t.exchg.c_str(), t.code.c_str(), l, lp, ln, s, sp, sn, l - s, t.targetNet);
    }
    fflush(stdout);
}

// 撤到全账户 0 在场挂单（默认撤全账户旧进程孤儿挂单）
bool cancelAllWorking(ITraderApi* api, int maxRounds = 6) {
    for (int round = 0; round < maxRounds; round++) {
        std::vector<OrdInfo> wo = workingOrders();
        printf("[CANCEL-ALL] round %d: %zu working orders\n", round, wo.size());
        fflush(stdout);
        if (wo.empty()) {
            api->queryOrders();
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            if (workingOrders().empty()) return true;
        }
        cancelList(api, wo);
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    }
    api->queryOrders();
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    return workingOrders().empty();
}

void sendClose(ITraderApi* api, const TargetSpec& t, bool closeLong, double qty, bool isToday, double band) {
    if (qty < 0.5) return;
    double px = closeLong ? (t.refPrice - band) : (t.refPrice + band);
    WTSEntrust* e = WTSEntrust::create(t.code.c_str(), qty, px, t.exchg.c_str()); // 裸合约号!
    e->setExchange(t.exchg.c_str());
    e->setDirection(closeLong ? WDT_LONG : WDT_SHORT); // closeLong -> SELL 平多; !closeLong -> BUY 平空
    e->setOffsetType(isToday ? WOT_CLOSETODAY : WOT_CLOSE);
    e->setPriceType(WPT_LIMITPRICE);
    e->setOrderFlag(WOF_FAK);
    char eid[64] = {0};
    api->makeEntrustID(eid, sizeof(eid));
    e->setEntrustID(eid);
    e->setUserTag("es_cleanup");
    int r = api->orderInsert(e);
    printf("[SEND] %s qty=%.0f %s(%s) px=%.1f ret=%d\n",
           t.code.c_str(), qty, closeLong ? "SELL_CLOSE" : "BUY_CLOSE", isToday ? "today" : "pre", px, r);
    fflush(stdout);
    e->release(); // WTSEntrust::create 为内存池分配，用 release()
}

bool parseSpec(const std::string& s, TargetSpec& out) {
    // 格式: EXCH.CODE:REF_PRICE:TARGET_NET
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t p = s.find(':', start);
        if (p == std::string::npos) { parts.push_back(s.substr(start)); break; }
        parts.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    if (parts.size() != 3) return false;
    size_t dot = parts[0].find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= parts[0].size()) return false;
    out.exchg = parts[0].substr(0, dot);
    out.code = parts[0].substr(dot + 1);
    out.refPrice = atof(parts[1].c_str());
    out.targetNet = atof(parts[2].c_str());
    return out.refPrice > 0;
}

void printUsage() {
    printf("Usage:\n"
           "  esunny_cleanup check\n"
           "  esunny_cleanup cancel\n"
           "  esunny_cleanup clean EXCH.CODE:REF_PRICE:TARGET_NET [...] [--band TICKS]\n"
           "Example:\n"
           "  esunny_cleanup clean CZCE.MA701:3426:0 CZCE.MA705:2988:0\n");
}

} // namespace

int main(int argc, char** argv) {
    signal(SIGSEGV, segvHandler);
    if (argc < 2) { printUsage(); return 2; }
    std::string mode = argv[1];

    double band = 40.0;
    std::vector<TargetSpec> targets;
    if (mode == "clean") {
        for (int i = 2; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--band" && i + 1 < argc) { band = atof(argv[++i]); continue; }
            TargetSpec t;
            if (!parseSpec(a, t)) { printf("Bad spec: %s\n", a.c_str()); printUsage(); return 2; }
            targets.push_back(t);
        }
        if (targets.empty()) { printf("clean mode requires at least one target spec\n"); printUsage(); return 2; }
    } else if (mode != "check" && mode != "cancel") {
        printUsage(); return 2;
    }

    // 加载远程同一份 libTraderEsunny.so（请在 Runner 部署目录下运行或由包装脚本指定 cwd）
    void* h = dlopen("traders/libTraderEsunny.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { printf("dlopen traders/libTraderEsunny.so failed: %s (cwd must be runner dist dir)\n", dlerror()); return 2; }
    typedef ITraderApi* (*CreateFn)();
    CreateFn cf = (CreateFn)dlsym(h, "createTrader");
    if (!cf) { printf("dlsym createTrader failed\n"); return 2; }
    ITraderApi* api = cf();

    WTSVariant* params = WTSVariant::createObject();
    params->append("port", (int32_t)6666);
    params->append("frontip", "61.163.243.173");
    params->append("frontport", (int32_t)6668);
    params->append("user", "Q1071972620");
    params->append("pass", "Hyzb@1234");
    params->append("appid", "Demo_TestCollect");
    params->append("licenseno", "Demo_TestCollect");
    params->append("broker", "esunny");
    params->append("flowdir", "/tmp/es_cleanup_flow/");
    params->append("logpath", "/tmp/es_cleanup_logs/");
    params->append("orderchannel", "TCP");
    params->append("seatindex", (uint32_t)0);
    params->append("esunnymodule", "");

    mkdir("/tmp/es_cleanup_flow", 0755);
    mkdir("/tmp/es_cleanup_logs", 0755);

    Spi spi;
    api->registerSpi(&spi);
    if (!api->init(params)) { printf("init failed\n"); return 2; }
    params->release();
    api->connect();

    bool ready = false;
    for (int i = 0; i < 40; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (g_loginOk.load() && api->queryPositions() >= 0) { ready = true; break; }
    }
    if (!ready) {
        printf("ESUNNY_NOT_READY loginOk=%d\n", (int)g_loginOk.load());
        fflush(stdout);
        api->logout();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        _exit(3);
    }

    api->queryOrders();
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    printSnapshot(api, targets);
    std::vector<OrdInfo> wo = workingOrders();
    printf("[INFO] initial working orders = %zu\n", wo.size());
    for (size_t i = 0; i < wo.size() && i < 30; i++) {
        printf("  work oid=%s code=%s dir=%d off=%d left=%.1f tag=%s\n",
               wo[i].oid.c_str(), wo[i].code.c_str(), wo[i].dir, wo[i].off, wo[i].volLeft, wo[i].usertag.c_str());
    }
    fflush(stdout);

    bool ok = true;
    if (mode == "cancel") {
        ok = cancelAllWorking(api);
        printSnapshot(api, targets);
        ok = ok && workingOrders().empty();
        printf(ok ? "CANCEL_OK\n" : "CANCEL_FAILED\n");
    } else if (mode == "clean") {
        ok = cancelAllWorking(api);
        if (!ok) {
            printf("CLEAN_FAILED reason=working_orders_not_cleared\n");
            fflush(stdout);
            api->logout();
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            _exit(4);
        }
        for (int round = 0; round < 8; round++) {
            // 本轮先撤掉目标合约任何未成交残单，确保持仓不被后续旧单成交改变
            for (const auto& t : targets) {
                std::vector<OrdInfo> cw = workingOrders(t.code);
                if (!cw.empty()) { cancelList(api, cw); std::this_thread::sleep_for(std::chrono::milliseconds(1500)); }
            }
            printSnapshot(api, targets);

            bool allDone = true;
            for (const auto& t : targets) {
                double need, avPre, avNew;
                {
                    std::lock_guard<std::mutex> lk(g_mtx);
                    double l = 0, s = 0;
                    auto il = g_pos.find(posKey(t.code, WDT_LONG));
                    auto is = g_pos.find(posKey(t.code, WDT_SHORT));
                    if (il != g_pos.end()) l = il->second.total;
                    if (is != g_pos.end()) s = is->second.total;
                    double diff = (l - s) - t.targetNet; // >0 多仓超目标需卖平; <0 空仓超目标需买平
                    if (std::abs(diff) < 0.5) continue;
                    allDone = false;
                    bool closeLong = diff > 0;
                    need = std::abs(diff);
                    std::string pk = posKey(t.code, closeLong ? WDT_LONG : WDT_SHORT);
                    avPre = g_pos.count(pk) ? g_pos[pk].availPre : 0;
                    avNew = g_pos.count(pk) ? g_pos[pk].availNew : 0;

                    double preQ = std::min(need, avPre);
                    double newQ = std::min(need - preQ, avNew); // 严格不超可平量
                    if (preQ + newQ < 0.5) {
                        // 若接口 avail 字段异常为 0 但 total 存在，保守只发 1 手试探平今/平昨以免超平
                        printf("  WARN %s availPre/availNew=0 while need=%.1f, skip round\n", t.code.c_str(), need);
                        continue;
                    }
                    sendClose(api, t, closeLong, preQ, false, band);
                    sendClose(api, t, closeLong, newQ, true, band);
                }
            }
            fflush(stdout);
            if (allDone) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        }
        // 收尾：撤掉本工具残留未成交单（FAK 理论不驻留，防御性清理目标合约挂单）并终检
        for (const auto& t : targets) {
            std::vector<OrdInfo> cw = workingOrders(t.code);
            if (!cw.empty()) { cancelList(api, cw); std::this_thread::sleep_for(std::chrono::milliseconds(1500)); }
        }
        printSnapshot(api, targets);
        bool allMet = workingOrders().empty();
        for (const auto& t : targets) {
            double l = 0, s = 0;
            std::lock_guard<std::mutex> lk(g_mtx);
            auto il = g_pos.find(posKey(t.code, WDT_LONG));
            auto is = g_pos.find(posKey(t.code, WDT_SHORT));
            if (il != g_pos.end()) l = il->second.total;
            if (is != g_pos.end()) s = is->second.total;
            if (std::abs((l - s) - t.targetNet) >= 0.5) allMet = false;
        }
        ok = allMet;
        printf(ok ? "CLEAN_OK\n" : "CLEAN_FAILED reason=targets_not_met\n");
    } else {
        printf("CHECK_DONE\n");
    }

    fflush(stdout);
    api->logout();
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    fflush(stdout);
    _exit(ok ? 0 : 5);
}
