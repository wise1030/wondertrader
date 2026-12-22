#include "FutuUiBridge.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace rj = rapidjson;

namespace futu
{

namespace
{
inline double safeD(double v) { return std::isfinite(v) ? v : 0.0; }

void copyStr(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

bool setNonBlock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) >= 0;
}

void writeK(rj::Writer<rj::StringBuffer>& w, const char* k) { w.Key(k); }

constexpr size_t MAX_CLIENT_OUT = 256 * 1024;
constexpr size_t MAX_CLIENT_IN = 64 * 1024;
constexpr size_t MAX_CLIENTS = 8;
} // namespace

FutuUiBridge::~FutuUiBridge()
{
    stop();
}

const char* FutuUiBridge::phaseStr(int p)
{
    switch (p) { case 0: return "QUOTING"; case 1: return "CLOSEOUT"; default: return "UNKNOWN"; }
}

const char* FutuUiBridge::qphaseStr(int q)
{
    switch (q)
    {
        case 0: return "NORMAL";
        case 1: return "TOXICITY";
        case 2: return "MARKET";
        case 3: return "ERROR";
        case 4: return "RISK_HALTED";
        default: return "UNKNOWN";
    }
}

const char* FutuUiBridge::closeoutStr(int c)
{
    switch (c)
    {
        case 0: return "IDLE";
        case 1: return "TRIGGERED";
        case 2: return "DRAINING";
        case 3: return "ASSESSING";
        case 4: return "EXECUTING";
        case 5: return "COMPLETED";
        case 6: return "FAILED";
        case 7: return "RETRYING";
        default: return "UNKNOWN";
    }
}

const char* FutuUiBridge::haltCategoryStr(int c)
{
    return c == 1 ? "IRREVERSIBLE" : "REVERSIBLE";
}

uint64_t FutuUiBridge::wallMsNow()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

uint64_t FutuUiBridge::steadyMsNow()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool FutuUiBridge::start(const Config& cfg)
{
    stop();
    if (!cfg.enabled)
        return false;

    _cfg = cfg;
    if (_cfg.interval_ms < 500) _cfg.interval_ms = 500;
    if (_cfg.interval_ms > 5000) _cfg.interval_ms = 5000;

    _ring.reset(new EventCell[RING_CAP]);
    for (uint64_t i = 0; i < RING_CAP; ++i)
        _ring[i].seq.store(i, std::memory_order_relaxed);
    _enqPos.store(0, std::memory_order_relaxed);
    _deqPos.store(0, std::memory_order_relaxed);
    _dropped.store(0, std::memory_order_relaxed);
    _evtNoClient.store(0, std::memory_order_relaxed);
    _coalesced.store(0, std::memory_order_relaxed);
    _clientDrops.store(0, std::memory_order_relaxed);
    _hasLastPub = false;

    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0)
        return false;

    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (!setNonBlock(lfd))
    {
        ::close(lfd);
        return false;
    }

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(_cfg.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 强制仅回环

    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(lfd, 16) != 0)
    {
        ::close(lfd);
        return false;
    }

    if (_cfg.port == 0)
    {
        socklen_t slen = sizeof(addr);
        if (getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &slen) == 0)
            _boundPort = ntohs(addr.sin_port);
    }
    else
        _boundPort = _cfg.port;

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0)
    {
        ::close(lfd);
        return false;
    }
    setNonBlock(pfd[0]);
    setNonBlock(pfd[1]);
    _wakeR = pfd[0];
    _wakeW = pfd[1];
    _listenFd = lfd;

    _stop.store(false, std::memory_order_release);
    _running.store(true, std::memory_order_release);
    _io = std::thread(&FutuUiBridge::ioLoop, this);
    return true;
}

void FutuUiBridge::stop()
{
    bool wasRunning = _running.exchange(false, std::memory_order_acq_rel);
    _stop.store(true, std::memory_order_release);
    if (wasRunning && _wakeW >= 0)
    {
        char b = 1;
        ssize_t unused = ::write(_wakeW, &b, 1);
        (void)unused;
    }
    if (_io.joinable())
        _io.join();

    if (_listenFd >= 0) { ::close(_listenFd); _listenFd = -1; }
    if (_wakeR >= 0) { ::close(_wakeR); _wakeR = -1; }
    if (_wakeW >= 0) { ::close(_wakeW); _wakeW = -1; }
    for (auto& c : _clients)
        if (c.fd >= 0) ::close(c.fd);
    _clients.clear();
}

// ---------------- 无锁 MPMC 队列 (Vyukov) ----------------

bool FutuUiBridge::enqueueEvent(FutuUiEvent&& ev)
{
    if (!_ring)
        return false;
    EventCell* cell = nullptr;
    uint64_t pos = _enqPos.load(std::memory_order_relaxed);
    while (true)
    {
        cell = &_ring[pos & (RING_CAP - 1)];
        uint64_t seq = cell->seq.load(std::memory_order_acquire);
        intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
        if (dif == 0)
        {
            if (_enqPos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                break;
        }
        else if (dif < 0)
        {
            return false; // 满：绝不等待
        }
        else
        {
            pos = _enqPos.load(std::memory_order_relaxed);
        }
    }
    cell->ev = ev;
    cell->seq.store(pos + 1, std::memory_order_release);
    return true;
}

bool FutuUiBridge::dequeueEvent(FutuUiEvent& ev)
{
    if (!_ring)
        return false;
    EventCell* cell = nullptr;
    uint64_t pos = _deqPos.load(std::memory_order_relaxed);
    while (true)
    {
        cell = &_ring[pos & (RING_CAP - 1)];
        uint64_t seq = cell->seq.load(std::memory_order_acquire);
        intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos + 1);
        if (dif == 0)
        {
            if (_deqPos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
        }
        else if (dif < 0)
        {
            return false; // 空
        }
        else
        {
            pos = _deqPos.load(std::memory_order_relaxed);
        }
    }
    ev = cell->ev;
    cell->seq.store(pos + RING_CAP, std::memory_order_release);
    return true;
}

bool FutuUiBridge::pushEvent(const char* type, const char* code, double v1, double v2, const char* text)
{
    if (!isEnabled())
        return false;
    FutuUiEvent ev;
    ev.wall_ms = wallMsNow();
    copyStr(ev.type, sizeof(ev.type), type);
    copyStr(ev.code, sizeof(ev.code), code);
    ev.v1 = safeD(v1);
    ev.v2 = safeD(v2);
    copyStr(ev.text, sizeof(ev.text), text);
    if (!enqueueEvent(std::move(ev)))
    {
        _dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void FutuUiBridge::pushTrade(const char* code, bool isLong, bool isOpen, double price, double qty)
{
    if (!isEnabled())
        return;
    const bool isBuy = (isLong == isOpen);
    char txt[128];
    std::snprintf(txt, sizeof(txt), "%s_%s %.0f@%.2f",
                  isBuy ? "BUY" : "SELL", isOpen ? "OPEN" : "CLOSE", qty, price);
    FutuUiEvent ev;
    ev.wall_ms = wallMsNow();
    copyStr(ev.type, sizeof(ev.type), "trade");
    copyStr(ev.code, sizeof(ev.code), code);
    ev.v1 = safeD(qty);
    ev.v2 = safeD(price);
    copyStr(ev.text, sizeof(ev.text), txt);
    if (!enqueueEvent(std::move(ev)))
        _dropped.fetch_add(1, std::memory_order_relaxed);
}

void FutuUiBridge::emitDiffEvents(const FutuUiSnapshotData& s)
{
    if (_hasLastPub)
    {
        auto fmtChange = [](const char* a, const char* b) {
            std::string r(a);
            r += "->";
            r += b;
            return r;
        };
        if (s.qphase != _lastPub.qphase)
        {
            std::string t = fmtChange(qphaseStr(_lastPub.qphase), qphaseStr(s.qphase));
            pushEvent("phase_change", nullptr, _lastPub.qphase, s.qphase, t.c_str());
        }
        if (s.halted != _lastPub.halted || s.halt_category != _lastPub.halt_category)
        {
            std::string t = s.halted
                ? (std::string("HALTED(") + haltCategoryStr(s.halt_category) + ")")
                : std::string("RESUMED");
            pushEvent("halt_change", nullptr, s.halted, s.halt_category, t.c_str());
        }
        if (s.closeout_sub != _lastPub.closeout_sub)
        {
            std::string t = fmtChange(closeoutStr(_lastPub.closeout_sub), closeoutStr(s.closeout_sub));
            pushEvent("closeout", nullptr, _lastPub.closeout_sub, s.closeout_sub, t.c_str());
        }
        if (s.backlog_level != _lastPub.backlog_level)
        {
            char t[64];
            std::snprintf(t, sizeof(t), "backlog %d->%d", _lastPub.backlog_level, s.backlog_level);
            pushEvent("backlog", nullptr, _lastPub.backlog_level, s.backlog_level, t);
        }
        if (s.close_basis_valid != _lastPub.close_basis_valid)
        {
            pushEvent("basis_change", nullptr, _lastPub.close_basis_valid, s.close_basis_valid,
                      s.close_basis_valid ? "close_basis -> valid" : "close_basis -> missing/degraded");
        }
    }
    std::memcpy(&_lastPub, &s, sizeof(_lastPub));
    _hasLastPub = true;
}

// ---------------- SeqLock 快照页 ----------------

void FutuUiBridge::publishSnapshot(const FutuUiSnapshotData& snap)
{
    if (!isEnabled())
        return;

    uint64_t s = _seqLock.load(std::memory_order_relaxed);
    _seqLock.store(s + 1, std::memory_order_relaxed); // 奇数 = 写中
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(&_page, &snap, sizeof(snap));
    std::atomic_thread_fence(std::memory_order_release);
    _seqLock.store(s + 2, std::memory_order_release); // 偶数 = 稳定

    emitDiffEvents(snap);
}

bool FutuUiBridge::readSnapshot(FutuUiSnapshotData& out) const
{
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        uint64_t s1 = _seqLock.load(std::memory_order_acquire);
        if (s1 & 1)
        {
            std::this_thread::yield();
            continue;
        }
        std::memcpy(&out, &_page, sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t s2 = _seqLock.load(std::memory_order_acquire);
        if (s1 == s2 && out.wall_ms != 0)
            return true;
    }
    return false;
}

// ---------------- JSON 序列化（仅在 IO 线程或单测调用） ----------------

std::string FutuUiBridge::snapshotToJson(const FutuUiSnapshotData& s, uint64_t dropped, uint64_t snapSeq, int clients,
                                         uint64_t noClientEvts)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);

    w.StartObject();
    writeK(w, "type"); w.String("snapshot");
    writeK(w, "seq"); w.Uint64(snapSeq);
    writeK(w, "ts"); w.Uint64(s.wall_ms);
    writeK(w, "tdate"); w.Uint64(s.tdate);
    writeK(w, "sid"); w.String(s.sid);
    writeK(w, "readonly"); w.Bool(true);

    writeK(w, "engine");
    w.StartObject();
    writeK(w, "phase"); w.Int(s.phase);
    writeK(w, "phase_str"); w.String(phaseStr(s.phase));
    writeK(w, "qphase"); w.Int(s.qphase);
    writeK(w, "qphase_str"); w.String(qphaseStr(s.qphase));
    writeK(w, "halted"); w.Bool(s.halted != 0);
    writeK(w, "halt_category"); w.Int(s.halt_category);
    writeK(w, "halt_category_str"); w.String(s.halted ? haltCategoryStr(s.halt_category) : "");
    writeK(w, "closeout_sub"); w.Int(s.closeout_sub);
    writeK(w, "closeout_str"); w.String(closeoutStr(s.closeout_sub));
    writeK(w, "close_basis_valid"); w.Bool(s.close_basis_valid != 0);
    writeK(w, "cost_basis_stale"); w.Bool(s.cost_basis_stale != 0);
    writeK(w, "backlog_level"); w.Int(s.backlog_level);
    writeK(w, "anchor_code"); w.String(s.anchor_code);
    writeK(w, "tick_count"); w.Uint64(s.tick_count);
    w.EndObject();

    writeK(w, "portfolio");
    w.StartObject();
    const double lossUtil = (s.max_loss > 0) ? (std::max(0.0, -s.daily_pnl) / s.max_loss) : 0.0;
    const double deltaUtil = (s.max_delta_soft > 0) ? (std::abs(s.total_delta) / s.max_delta_soft) : 0.0;
    writeK(w, "daily_pnl"); w.Double(safeD(s.daily_pnl));
    writeK(w, "daily_pnl_basis"); w.String(s.close_basis_valid ? "close" : "mirror");
    writeK(w, "unrealized_pnl"); w.Double(safeD(s.unrealized_pnl));
    writeK(w, "total_delta"); w.Double(safeD(s.total_delta));
    writeK(w, "net_delta"); w.Double(safeD(s.net_delta));
    writeK(w, "gross_exposure"); w.Double(safeD(s.gross_exposure));
    writeK(w, "max_loss"); w.Double(safeD(s.max_loss));
    writeK(w, "max_delta_soft"); w.Double(safeD(s.max_delta_soft));
    writeK(w, "loss_util"); w.Double(safeD(lossUtil));
    writeK(w, "delta_util"); w.Double(safeD(deltaUtil));
    w.EndObject();

    writeK(w, "contracts");
    w.StartArray();
    uint32_t n = std::min<uint32_t>(s.contract_count, UI_MAX_CONTRACTS);
    for (uint32_t i = 0; i < n; ++i)
    {
        const FutuUiContractItem& c = s.contracts[i];
        w.StartObject();
        writeK(w, "code"); w.String(c.code);
        writeK(w, "last_price"); w.Double(safeD(c.last_price));
        writeK(w, "bid1"); w.Double(safeD(c.bid1));
        writeK(w, "ask1"); w.Double(safeD(c.ask1));
        writeK(w, "preclose"); w.Double(safeD(c.preclose));
        writeK(w, "multiplier"); w.Double(safeD(c.multiplier));
        writeK(w, "tick_size"); w.Double(safeD(c.tick_size));
        writeK(w, "position"); w.Double(safeD(c.position));
        writeK(w, "shadow_net"); w.Double(safeD(c.shadow_net));
        writeK(w, "pos_bod"); w.Double(safeD(c.pos_bod));
        writeK(w, "max_position"); w.Double(safeD(c.max_position));
        writeK(w, "daily_pnl"); w.Double(safeD(c.daily_pnl));
        writeK(w, "realized_pnl"); w.Double(safeD(c.realized_pnl));
        writeK(w, "unrealized_pnl"); w.Double(safeD(c.unrealized_pnl));
        writeK(w, "base_spread"); w.Double(safeD(c.base_spread));
        writeK(w, "base_spread_src"); w.String(c.bs_src);
        writeK(w, "base_qty"); w.Double(safeD(c.base_qty));
        writeK(w, "base_qty_src"); w.String(c.bq_src);
        writeK(w, "close_basis_ok"); w.Bool(c.close_basis_ok != 0);
        writeK(w, "shadow_stale"); w.Bool(c.shadow_stale != 0);
        writeK(w, "is_active"); w.Bool(c.is_active != 0);
        if (c.last_tick_wall_ms > 0 && s.wall_ms >= c.last_tick_wall_ms)
            writeK(w, "md_age_ms"), w.Uint64(s.wall_ms - c.last_tick_wall_ms);
        else
            writeK(w, "md_age_ms"), w.Int(-1);
        w.EndObject();
    }
    w.EndArray();

    writeK(w, "ui_health");
    w.StartObject();
    writeK(w, "evt_dropped"); w.Uint64(dropped);
    writeK(w, "evt_no_client"); w.Uint64(noClientEvts);
    writeK(w, "active_clients"); w.Int(clients);
    writeK(w, "published_ms"); w.Uint64(s.wall_ms);
    w.EndObject();

    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

std::string FutuUiBridge::eventsToJson(const std::vector<FutuUiEvent>& evs)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "type"); w.String("events");
    writeK(w, "items");
    w.StartArray();
    for (const auto& e : evs)
    {
        w.StartObject();
        writeK(w, "seq"); w.Uint64(e.seq);
        writeK(w, "ts"); w.Uint64(e.wall_ms);
        writeK(w, "etype"); w.String(e.type);
        if (e.code[0]) { writeK(w, "code"); w.String(e.code); }
        writeK(w, "v1"); w.Double(safeD(e.v1));
        writeK(w, "v2"); w.Double(safeD(e.v2));
        writeK(w, "text"); w.String(e.text);
        w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

std::string FutuUiBridge::makeHelloJson() const
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "type"); w.String("hello");
    writeK(w, "sid"); w.String(_cfg.sid.c_str());
    writeK(w, "readonly"); w.Bool(true);
    writeK(w, "auth_required"); w.Bool(!_cfg.token.empty());
    writeK(w, "interval_ms"); w.Uint64(_cfg.interval_ms);
    writeK(w, "ts"); w.Uint64(wallMsNow());
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

// ---------------- IO 线程（独占 socket） ----------------

void FutuUiBridge::ioLoop()
{
    auto queueLine = [](Client& c, const std::string& line) -> bool {
        if (c.dead) return false;
        if (c.outbuf.size() > MAX_CLIENT_OUT) { c.dead = true; return false; }
        c.outbuf.append(line);
        c.outbuf.push_back('\n');
        return true;
    };

    auto flushClient = [](Client& c) -> bool {
        while (!c.outbuf.empty())
        {
            ssize_t n = ::send(c.fd, c.outbuf.data(), c.outbuf.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) { c.outbuf.erase(0, static_cast<size_t>(n)); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            return false;
        }
        return true;
    };

    auto sendCurrentSnapshot = [&](Client& c) -> bool {
        if (!c.authed || c.dead) return true;
        FutuUiSnapshotData snap;
        if (!readSnapshot(snap)) return true;
        int cnt = 0;
        for (const auto& x : _clients) if (x.authed && !x.dead) cnt++;
        if (!queueLine(c, snapshotToJson(snap, droppedEvents(), ++_ioSnapSeq, cnt, noClientEvents())) || !flushClient(c))
        {
            c.dead = true;
            return false;
        }
        return true;
    };

    // 非握手期超时回收（5s 未完成认证的空闲连接不占满 8 个客户端名额）
    auto reapIdleUnauth = [&]() {
        uint64_t now = steadyMsNow();
        bool marked = false;
        for (auto& c : _clients)
        {
            if (!c.authed && !c.dead && now >= c.connect_ms + 5000)
            {
                c.dead = true;
                marked = true;
            }
        }
        if (marked)
        {
            for (size_t i = _clients.size(); i > 0; --i)
            {
                size_t idx = i - 1;
                if (_clients[idx].dead)
                {
                    if (_clients[idx].fd >= 0) ::close(_clients[idx].fd);
                    _clients[idx].fd = -1;
                    _clientDrops.fetch_add(1, std::memory_order_relaxed);
                    _clients.erase(_clients.begin() + static_cast<long>(idx));
                }
            }
        }
    };

    auto reapDead = [this]() {
        for (size_t i = _clients.size(); i > 0; --i)
        {
            size_t idx = i - 1;
            if (_clients[idx].dead || _clients[idx].fd < 0)
            {
                if (_clients[idx].fd >= 0) ::close(_clients[idx].fd);
                _clients[idx].fd = -1;
                _clientDrops.fetch_add(1, std::memory_order_relaxed);
                _clients.erase(_clients.begin() + static_cast<long>(idx));
            }
        }
    };

    uint64_t lastSnapMs = 0;
    std::vector<pollfd> pfds;

    while (!_stop.load(std::memory_order_acquire))
    {
        reapIdleUnauth();
        pfds.clear();
        pfds.push_back({ _listenFd, POLLIN, 0 });
        pfds.push_back({ _wakeR, POLLIN, 0 });
        for (size_t i = 0; i < _clients.size(); ++i)
        {
            short ev = POLLIN;
            if (!_clients[i].outbuf.empty()) ev |= POLLOUT;
            pfds.push_back({ _clients[i].fd, ev, 0 });
        }

        int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
        if (pr < 0 && errno != EINTR)
            break;

        if (pr > 0)
        {
            if (pfds[0].revents & POLLIN)
            {
                while (true)
                {
                    int cfd = ::accept4(_listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    if (_clients.size() >= MAX_CLIENTS)
                    {
                        ::close(cfd);
                        continue;
                    }
                    int one = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    setsockopt(cfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
                    Client c;
                    c.fd = cfd;
                    c.connect_ms = steadyMsNow();
                    c.authed = _cfg.token.empty();
                    queueLine(c, makeHelloJson());
                    _clients.push_back(std::move(c));
                }
            }

            if (pfds[1].revents & POLLIN)
            {
                char buf[64];
                while (::read(_wakeR, buf, sizeof(buf)) > 0) { }
            }

            for (size_t p = 2; p < pfds.size(); ++p)
            {
                int cfd = pfds[p].fd;
                short rev = pfds[p].revents;
                Client* cp = nullptr;
                for (auto& c : _clients)
                    if (c.fd == cfd) { cp = &c; break; }
                if (!cp || cp->dead) continue;
                Client& c = *cp;

                if (rev & (POLLERR | POLLNVAL)) { c.dead = true; continue; }

                bool peerClosed = false;
                if (rev & (POLLIN | POLLHUP))
                {
                    char buf[4096];
                    while (true)
                    {
                        ssize_t n = ::recv(c.fd, buf, sizeof(buf), MSG_DONTWAIT);
                        if (n > 0)
                        {
                            c.inbuf.append(buf, static_cast<size_t>(n));
                            if (c.inbuf.size() > MAX_CLIENT_IN) { c.dead = true; peerClosed = true; break; }
                        }
                        else if (n == 0) { peerClosed = true; break; } // 读完缓冲数据再关（先处理缓冲行）
                        else
                        {
                            if (errno == EINTR) continue;
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            peerClosed = true;
                            break;
                        }
                    }

                    while (!c.dead)
                    {
                        size_t nl = c.inbuf.find('\n');
                        if (nl == std::string::npos) break;
                        std::string line = c.inbuf.substr(0, nl);
                        c.inbuf.erase(0, nl + 1);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (line.empty()) continue;

                        rj::Document d;
                        d.Parse(line.c_str(), line.size());
                        if (!c.authed)
                        {
                            bool ok = false;
                            if (d.IsObject() && d.HasMember("cmd") && d["cmd"].IsString() &&
                                std::strcmp(d["cmd"].GetString(), "auth") == 0 &&
                                d.HasMember("token") && d["token"].IsString() &&
                                _cfg.token == d["token"].GetString())
                                ok = true;
                            if (ok)
                            {
                                c.authed = true;
                                queueLine(c, "{\"type\":\"authed\",\"ok\":true}");
                                sendCurrentSnapshot(c);
                            }
                            else
                            {
                                queueLine(c, "{\"type\":\"authed\",\"ok\":false}");
                                flushClient(c);
                                c.dead = true;
                                break;
                            }
                            continue;
                        }

                        if (d.IsObject() && d.HasMember("cmd") && d["cmd"].IsString())
                        {
                            const char* cmd = d["cmd"].GetString();
                            if (std::strcmp(cmd, "ping") == 0)
                                queueLine(c, "{\"type\":\"pong\",\"ts\":" + std::to_string(wallMsNow()) + "}");
                            else if (std::strcmp(cmd, "refresh") == 0)
                                sendCurrentSnapshot(c);
                            else
                                queueLine(c, "{\"type\":\"error\",\"msg\":\"readonly bridge: write commands disabled\"}");
                        }
                    }
                }

                if (peerClosed) c.dead = true;

                if (!c.dead && (rev & POLLOUT || !c.outbuf.empty()))
                {
                    if (!flushClient(c)) c.dead = true;
                }
            }
        }
        reapDead();

        uint64_t now = steadyMsNow();
        if (now - lastSnapMs >= _cfg.interval_ms)
        {
            lastSnapMs = now;
            bool anyAuthed = false;
            for (const auto& c : _clients) if (c.authed && !c.dead) anyAuthed = true;
            if (anyAuthed)
            {
                FutuUiSnapshotData snap;
                if (readSnapshot(snap))
                {
                    int cnt = 0;
                    for (const auto& c : _clients) if (c.authed && !c.dead) cnt++;
                    std::string js = snapshotToJson(snap, droppedEvents(), ++_ioSnapSeq, cnt, noClientEvents());
                    for (auto& c : _clients)
                    {
                        if (!c.authed || c.dead) continue;
                        if (c.outbuf.size() > MAX_CLIENT_OUT / 4)
                        {
                            _coalesced.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        queueLine(c, js);
                        if (!flushClient(c)) c.dead = true;
                    }
                }
            }
        }

        {
            std::vector<FutuUiEvent> evs;
            evs.reserve(64);
            FutuUiEvent ev;
            while (evs.size() < 256 && dequeueEvent(ev))
            {
                ev.seq = ++_ioEvtSeq;
                evs.push_back(ev);
            }
            if (!evs.empty())
            {
                bool anyAuthed = false;
                for (const auto& c : _clients)
                    if (c.authed && !c.dead) { anyAuthed = true; break; }
                if (!anyAuthed)
                {
                    // 无客户端在线：事件已被消费丢弃，显式计数并在快照暴露（不假装 0 丢失），且不构造 JSON
                    _evtNoClient.fetch_add(static_cast<uint64_t>(evs.size()), std::memory_order_relaxed);
                    continue;
                }
                std::string js = eventsToJson(evs);
                for (auto& c : _clients)
                {
                    if (!c.authed || c.dead) continue;
                    if (c.outbuf.size() > MAX_CLIENT_OUT / 2)
                    {
                        _coalesced.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    queueLine(c, js);
                    if (!flushClient(c)) c.dead = true;
                }
            }
        }
        reapDead();
    }

    for (auto& c : _clients)
        if (c.fd >= 0) ::close(c.fd);
    _clients.clear();
}

} // namespace futu
