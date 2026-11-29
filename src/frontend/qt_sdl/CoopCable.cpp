/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include "SocketCompat.h"
#ifdef _WIN32
    #include <iphlpapi.h>
#else
    #include <ifaddrs.h>
    #include <net/if.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "CoopCable.h"

using namespace melonDS;

#if defined(_WIN32) && !defined(SIO_UDP_CONNRESET)
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace CoopCable
{
namespace
{

// Signalling payload: [version][kind][token u32][count][count x ([family][port u16][addr 4|16])]
const u8 kSigVersion = 1;
const u8 kSigCandidates = 1;
const size_t kMaxCands = 12;

const u16 kLanPort = 7064;                  // melonDS LAN host port (net/LAN.cpp)
const u32 kCheckWindowMs = 20000;           // checks at full rate, then report failure
const u32 kSilenceMs = 12000;               // connected, nothing from the peer: link lost
const u32 kSignalEveryMs = 2000;            // re-send our addresses until connected
const u32 kLanRetryMs = 3000;               // after a failed LAN start

// Direct-path datagram: [C B][type][flags][sender token u32][receiver token u32][payload]
const int kHdr = 12;
enum : u8 { P_PING = 1, P_PONG = 2, P_DATA = 3, P_KEEP = 4 };
const u8 F_LANHOST_UP = 1;                  // the sender's LAN host listens

struct Cand
{
    u8 family = 0;                          // 4 or 6
    u16 port = 0;                           // host order
    u8 addr[16] = {};                       // network order
};

// Shared between the bridge pump (emulation thread) and the worker; guarded
// by gMx except the atomics.
std::mutex gMx;
std::thread* gThread = nullptr;             // heap-held: a worker still running at
                                            // exit must not trip std::terminate
std::atomic<bool> gStop{false};
std::atomic<bool> gLanUp{false};
std::atomic<bool> gLanFailed{false};
bool gRunning = false;
State gState = State::Off;
int gRtt = 0;
std::deque<std::vector<u8>> gOutSignals;
std::vector<Cand> gPeerCands;
u32 gPeerToken = 0;
u32 gPeerGen = 0;                           // bumped on every peer signal
std::deque<LanRequest> gLanReqs;
std::deque<std::string> gMsgs;
std::deque<std::string> gLog;               // recent Log() lines

u32 nowMs()
{
    using namespace std::chrono;
    return (u32)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
u16 rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
void wr16(u8* p, u16 v) { p[0] = v & 0xFF; p[1] = v >> 8; }
void wr32(u8* p, u32 v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24; }
u16 be16(const u8* p) { return (u16)((p[0] << 8) | p[1]); }
u32 be32(const u8* p) { return ((u32)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

void say(const std::string& m)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (gMsgs.size() < 8) gMsgs.push_back(m);
}

void setState(State s, int rtt)
{
    std::lock_guard<std::mutex> lk(gMx);
    gState = s;
    gRtt = rtt;
}

void postLan(const LanRequest& r)
{
    std::lock_guard<std::mutex> lk(gMx);
    gLanReqs.push_back(r);
}

int toSockaddr(const Cand& c, sockaddr_storage& ss)
{
    memset(&ss, 0, sizeof(ss));
    if (c.family == 4)
    {
        sockaddr_in& a = (sockaddr_in&)ss;
        a.sin_family = AF_INET;
        a.sin_port = htons(c.port);
        memcpy(&a.sin_addr, c.addr, 4);
        return sizeof(sockaddr_in);
    }
    sockaddr_in6& a = (sockaddr_in6&)ss;
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(c.port);
    memcpy(&a.sin6_addr, c.addr, 16);
    return sizeof(sockaddr_in6);
}

std::string describe(const sockaddr_storage& ss)
{
    char host[64] = "?";
    if (ss.ss_family == AF_INET)
        inet_ntop(AF_INET, &((const sockaddr_in&)ss).sin_addr, host, sizeof(host));
    else
        inet_ntop(AF_INET6, &((const sockaddr_in6&)ss).sin6_addr, host, sizeof(host));
    return host;
}

SOCKET udpSocket(int family, bool loopback)
{
    SOCKET s = socket(family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    if (family == AF_INET6)
    {
        DWORD v6only = 1;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&v6only, sizeof(v6only));
    }
#ifdef _WIN32
    // Windows reports an ICMP "port unreachable" from an earlier send as an
    // error on the next receive.  For this traffic it is noise.
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
#endif
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    int len;
    if (family == AF_INET)
    {
        sockaddr_in& a = (sockaddr_in&)ss;
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = loopback ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
        len = sizeof(sockaddr_in);
    }
    else
    {
        sockaddr_in6& a = (sockaddr_in6&)ss;
        a.sin6_family = AF_INET6;
        a.sin6_addr = in6addr_any;
        len = sizeof(sockaddr_in6);
    }
    if (bind(s, (sockaddr*)&ss, len) != 0)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

u16 localPort(SOCKET s)
{
    if (s == INVALID_SOCKET) return 0;
    sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getsockname(s, (sockaddr*)&ss, &len) != 0) return 0;
    return ntohs(ss.ss_family == AF_INET ? ((sockaddr_in&)ss).sin_port : ((sockaddr_in6&)ss).sin6_port);
}

void addCand(std::vector<Cand>& v, const Cand& c)
{
    for (const Cand& o : v)
        if (o.family == c.family && o.port == c.port && !memcmp(o.addr, c.addr, c.family == 4 ? 4 : 16)) return;
    if (v.size() < kMaxCands) v.push_back(c);
}

// This machine's addresses: LAN IPv4 (same-network play, and this PC in
// tests) and routable IPv6 (no NAT to cross, only a stateful firewall).
#ifndef _WIN32
void gatherLocal(std::vector<Cand>& out, u16 p4, u16 p6)
{
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return;
    // IPv4 first: a Mac often has many IPv6 addresses, they must not take its place.
    for (int family : { AF_INET, AF_INET6 })
    {
        for (ifaddrs* a = list; a; a = a->ifa_next)
        {
            if (!a->ifa_addr || a->ifa_addr->sa_family != family) continue;
            if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING) || (a->ifa_flags & IFF_LOOPBACK)) continue;
            Cand c;
            if (family == AF_INET && p4)
            {
                const u8* ip = (const u8*)&((const sockaddr_in*)a->ifa_addr)->sin_addr;
                if (ip[0] == 127 || (ip[0] == 169 && ip[1] == 254)) continue;
                c.family = 4; c.port = p4; memcpy(c.addr, ip, 4);
            }
            else if (family == AF_INET6 && p6)
            {
                const u8* ip = ((const sockaddr_in6*)a->ifa_addr)->sin6_addr.s6_addr;
                bool global = (ip[0] & 0xE0) == 0x20;      // 2000::/3
                bool ula = (ip[0] & 0xFE) == 0xFC;         // fc00::/7
                if (!global && !ula) continue;
                c.family = 6; c.port = p6; memcpy(c.addr, ip, 16);
            }
            else continue;
            if (out.size() + 1 >= kMaxCands) { freeifaddrs(list); return; }   // keep room for the public IPv4
            addCand(out, c);
        }
    }
    freeifaddrs(list);
}
#else
void gatherLocal(std::vector<Cand>& out, u16 p4, u16 p6)
{
    ULONG size = 32768;
    std::vector<u8> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG r = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    if (r == ERROR_BUFFER_OVERFLOW)
    {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    }
    if (r != NO_ERROR) return;
    for (IP_ADAPTER_ADDRESSES* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next)
    {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next)
        {
            if (u->DadState != IpDadStatePreferred) continue;
            const sockaddr* sa = u->Address.lpSockaddr;
            Cand c;
            if (sa->sa_family == AF_INET && p4)
            {
                const u8* ip = (const u8*)&((const sockaddr_in*)sa)->sin_addr;
                if (ip[0] == 127 || (ip[0] == 169 && ip[1] == 254)) continue;
                c.family = 4; c.port = p4; memcpy(c.addr, ip, 4);
            }
            else if (sa->sa_family == AF_INET6 && p6)
            {
                const u8* ip = ((const sockaddr_in6*)sa)->sin6_addr.s6_addr;
                bool global = (ip[0] & 0xE0) == 0x20;      // 2000::/3
                bool ula = (ip[0] & 0xFE) == 0xFC;         // fc00::/7
                if (!global && !ula) continue;
                c.family = 6; c.port = p6; memcpy(c.addr, ip, 16);
            }
            else continue;
            if (out.size() + 1 >= kMaxCands) return;       // keep room for the public IPv4
            addCand(out, c);
        }
    }
}
#endif

// The public IPv4 address and port the router gave this socket (STUN, RFC 5389).
bool stunQuery(SOCKET s4, Cand& out)
{
    static const char* servers[][2] = {
        { "stun.l.google.com", "19302" },
        { "stun.cloudflare.com", "3478" },
        { "stun1.l.google.com", "19302" },
    };
    std::mt19937 rng((u32)nowMs() ^ (u32)(uintptr_t)&out);
    for (auto& sv : servers)
    {
        if (gStop) return false;
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(sv[0], sv[1], &hints, &res) != 0 || !res) continue;
        sockaddr_in srv;
        memcpy(&srv, res->ai_addr, sizeof(srv));
        freeaddrinfo(res);

        u8 req[20];
        req[0] = 0x00; req[1] = 0x01;              // Binding Request
        req[2] = 0x00; req[3] = 0x00;              // no attributes
        req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42;   // magic cookie
        for (int i = 8; i < 20; i++) req[i] = (u8)(rng() & 0xFF);

        for (int attempt = 0; attempt < 3 && !gStop; attempt++)
        {
            sendto(s4, (const char*)req, 20, 0, (const sockaddr*)&srv, sizeof(srv));
            u32 t0 = nowMs();
            while (nowMs() - t0 < 400 && !gStop)
            {
                fd_set rd;
                FD_ZERO(&rd);
                FD_SET(s4, &rd);
                timeval tv = { 0, 20000 };
                if (select((int)s4 + 1, &rd, nullptr, nullptr, &tv) <= 0) continue;
                u8 buf[576];
                sockaddr_storage from;
                socklen_t fl = sizeof(from);
                int n = recvfrom(s4, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
                if (n < 20 || be16(buf) != 0x0101 || be32(buf + 4) != 0x2112A442 || memcmp(buf + 8, req + 8, 12)) continue;
                int len = be16(buf + 2);
                for (int off = 20; off + 4 <= 20 + len && off + 4 <= n; )
                {
                    int type = be16(buf + off), alen = be16(buf + off + 2);
                    const u8* v = buf + off + 4;
                    if (off + 4 + alen > n) break;
                    // XOR-MAPPED-ADDRESS (or the legacy MAPPED-ADDRESS), IPv4
                    if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01)
                    {
                        u16 port = be16(v + 2);
                        u32 ip = be32(v + 4);
                        if (type == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442; }
                        out.family = 4;
                        out.port = port;
                        out.addr[0] = ip >> 24; out.addr[1] = (ip >> 16) & 0xFF;
                        out.addr[2] = (ip >> 8) & 0xFF; out.addr[3] = ip & 0xFF;
                        return true;
                    }
                    off += 4 + ((alen + 3) & ~3);
                }
            }
        }
    }
    return false;
}

std::vector<u8> encodeSignal(u32 token, const std::vector<Cand>& cands)
{
    std::vector<u8> s;
    s.push_back(kSigVersion);
    s.push_back(kSigCandidates);
    u8 t[4]; wr32(t, token); s.insert(s.end(), t, t + 4);
    s.push_back((u8)cands.size());
    for (const Cand& c : cands)
    {
        s.push_back(c.family);
        u8 p[2]; wr16(p, c.port); s.insert(s.end(), p, p + 2);
        s.insert(s.end(), c.addr, c.addr + (c.family == 4 ? 4 : 16));
    }
    return s;
}

struct Delayed
{
    u32 due;
    SOCKET s;
    sockaddr_storage to;
    int toLen;
    std::vector<u8> data;
};

class Worker
{
public:
    explicit Worker(bool host) : host(host) {}
    void run();

private:
    bool host;
    u32 myToken = 0, peerToken = 0;
    SOCKET s4 = INVALID_SOCKET, s6 = INVALID_SOCKET, lan = INVALID_SOCKET;
    std::vector<u8> mySignal;
    std::vector<Cand> peerCands;
    u32 peerGenSeen = 0;
    bool signalNow = true;

    bool connected = false;
    bool failedSaid = false;
    SOCKET pathSock = INVALID_SOCKET;
    sockaddr_storage pathAddr;
    int pathLen = 0;
    int srtt = 0;

    bool lanPosted = false;                 // a LAN start went out, not yet ended
    bool lanUpSent = false;                 // host: the LAN-up flag the peer last got
    bool peerLanUp = false;                 // joiner: the host's LAN host listens
    u32 lanRetryAt = 0;
    sockaddr_in lanPeer;                    // joiner: the local LAN client's endpoint
    bool haveLanPeer = false;

    u32 checkStart = 0, lastPing = 0, lastPeerRx = 0, lastTx = 0, lastSignal = 0, lastProbe = 0;
    u32 pingSeq = 0;
    u32 delayMs = 0;
    std::deque<Delayed> delayQ;

    void header(u8* b, u8 type)
    {
        b[0] = 'C'; b[1] = 'B'; b[2] = type;
        b[3] = (host && gLanUp) ? F_LANHOST_UP : 0;
        wr32(b + 4, myToken);
        wr32(b + 8, peerToken);
    }

    void sendRaw(SOCKET s, const sockaddr_storage& to, int toLen, const u8* data, int n)
    {
        if (s == INVALID_SOCKET) return;
        lastTx = nowMs();
        if (delayMs)
        {
            Delayed d;
            d.due = lastTx + delayMs;
            d.s = s; d.to = to; d.toLen = toLen;
            d.data.assign(data, data + n);
            delayQ.push_back(std::move(d));
            return;
        }
        sendto(s, (const char*)data, n, 0, (const sockaddr*)&to, toLen);
    }

    void flushDelayed()
    {
        while (!delayQ.empty() && (s32)(nowMs() - delayQ.front().due) >= 0)
        {
            Delayed& d = delayQ.front();
            sendto(d.s, (const char*)d.data.data(), (int)d.data.size(), 0, (const sockaddr*)&d.to, d.toLen);
            delayQ.pop_front();
        }
    }

    void postSignal()
    {
        std::lock_guard<std::mutex> lk(gMx);
        while (gOutSignals.size() >= 2) gOutSignals.pop_front();
        gOutSignals.push_back(mySignal);
    }

    void ping(SOCKET s, const sockaddr_storage& to, int toLen)
    {
        u8 b[kHdr + 8];
        header(b, P_PING);
        wr32(b + kHdr, nowMs());
        wr32(b + kHdr + 4, ++pingSeq);
        sendRaw(s, to, toLen, b, sizeof(b));
    }

    void pingCandidates()
    {
        for (const Cand& c : peerCands)
        {
            SOCKET s = (c.family == 4) ? s4 : s6;
            if (s == INVALID_SOCKET) continue;
            sockaddr_storage ss;
            int len = toSockaddr(c, ss);
            ping(s, ss, len);
        }
    }

    void keep()
    {
        u8 b[kHdr];
        header(b, P_KEEP);
        sendRaw(pathSock, pathAddr, pathLen, b, kHdr);
    }

    void endLan()
    {
        if (!lanPosted) return;
        LanRequest r;
        r.kind = 3;
        postLan(r);
        lanPosted = false;
    }

    void becomeConnected(SOCKET s, const sockaddr_storage& from, int fromLen, int rtt)
    {
        connected = true;
        pathSock = s;
        pathAddr = from;
        pathLen = fromLen;
        srtt = rtt > 0 ? rtt : 1;
        lastPeerRx = lastProbe = nowMs();
        failedSaid = false;
        haveLanPeer = false;
        peerLanUp = false;
        lanRetryAt = lastPeerRx;
        if (lan == INVALID_SOCKET) lan = udpSocket(AF_INET, true);
        setState(State::Connected, srtt);
        char m[128];
        snprintf(m, sizeof(m), "Liaison sans fil directe (%d ms) : Salle Union disponible", srtt);
        say(m);
        Log("connected via %s, rtt %d ms, lan socket %u", describe(from).c_str(), srtt, localPort(lan));
    }

    void dropLink(const char* msg)
    {
        connected = false;
        endLan();
        peerLanUp = false;
        haveLanPeer = false;
        checkStart = nowMs();
        failedSaid = false;
        signalNow = true;                   // the peer may have restarted: tell it again
        setState(State::Checking, 0);
        if (msg) say(msg);
        Log("link dropped");
    }

    // Starts the LAN session for the link: the host's at once, the joiner's
    // once the host's listens; a failed start is retried.
    void manageLan(u32 t)
    {
        if (gLanFailed.exchange(false))
        {
            lanPosted = false;
            lanRetryAt = t + kLanRetryMs;
        }
        bool want = host || peerLanUp;
        if (want && !lanPosted && (s32)(t - lanRetryAt) >= 0 && lan != INVALID_SOCKET)
        {
            LanRequest r;
            r.kind = host ? 1 : 2;
            if (!host) snprintf(r.connectTo, sizeof(r.connectTo), "127.0.0.1:%u", localPort(lan));
            postLan(r);
            lanPosted = true;
        }
        else if (!want && lanPosted)
            endLan();

        if (host && gLanUp != lanUpSent)
        {
            lanUpSent = gLanUp;
            keep();                         // carries the flag: no need to wait for traffic
        }
    }

    void onPeerPacket(SOCKET s, u8* buf, int n, const sockaddr_storage& from, int fromLen)
    {
        if (n < kHdr || buf[0] != 'C' || buf[1] != 'B') return;
        u8 type = buf[2], flags = buf[3];
        u32 sender = rd32(buf + 4), receiver = rd32(buf + 8);
        if (receiver != myToken) return;                    // not addressed to this session
        if (peerToken && sender != peerToken) return;       // not our peer
        if (!peerToken) peerToken = sender;                 // its signal is still on the way
        lastPeerRx = nowMs();
        if (!host && connected) peerLanUp = (flags & F_LANHOST_UP) != 0;

        switch (type)
        {
        case P_PING:
            if (n >= kHdr + 8)
            {
                u8 b[kHdr + 8];
                header(b, P_PONG);
                memcpy(b + kHdr, buf + kHdr, 8);            // echo its clock and sequence
                sendRaw(s, from, fromLen, b, sizeof(b));
            }
            break;
        case P_PONG:
            if (n >= kHdr + 8)
            {
                int rtt = (int)(nowMs() - rd32(buf + kHdr));
                if (rtt < 0) rtt = 0;
                if (!connected)
                    becomeConnected(s, from, fromLen, rtt);
                else
                {
                    srtt = (srtt * 7 + rtt + 4) / 8;
                    setState(State::Connected, srtt > 0 ? srtt : 1);
                }
            }
            break;
        case P_DATA:
            if (connected && lan != INVALID_SOCKET && n > kHdr)
            {
                if (host)
                {
                    sockaddr_in to;
                    memset(&to, 0, sizeof(to));
                    to.sin_family = AF_INET;
                    to.sin_port = htons(kLanPort);
                    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    sendto(lan, (const char*)buf + kHdr, n - kHdr, 0, (const sockaddr*)&to, sizeof(to));
                }
                else if (haveLanPeer)
                    sendto(lan, (const char*)buf + kHdr, n - kHdr, 0, (const sockaddr*)&lanPeer, sizeof(lanPeer));
            }
            break;
        default:
            break;
        }
    }

    void pumpPeer(SOCKET s)
    {
        if (s == INVALID_SOCKET) return;
        u8 buf[2048];
        for (int guard = 0; guard < 256; guard++)
        {
            sockaddr_storage from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(s, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
            if (n <= 0) break;
            onPeerPacket(s, buf, n, from, fl);
        }
    }

    void pumpLan()
    {
        if (lan == INVALID_SOCKET) return;
        u8 buf[kHdr + 2048];
        for (int guard = 0; guard < 256; guard++)
        {
            sockaddr_storage from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(lan, (char*)buf + kHdr, 2048, 0, (sockaddr*)&from, &fl);
            if (n <= 0) break;
            if (!connected || from.ss_family != AF_INET) continue;
            const sockaddr_in& f = (const sockaddr_in&)from;
            if (host)
            {
                if (ntohs(f.sin_port) != kLanPort) continue;   // only the local LAN host
            }
            else
            {
                lanPeer = f;                                    // the local LAN client
                haveLanPeer = true;
            }
            header(buf, P_DATA);
            sendRaw(pathSock, pathAddr, pathLen, buf, n + kHdr);
        }
    }
};

void Worker::run()
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
    {
        setState(State::Failed, 0);
        return;
    }
    std::mt19937 rng((u32)nowMs() ^ (u32)(uintptr_t)this);
    do myToken = rng(); while (!myToken);
    memset(&pathAddr, 0, sizeof(pathAddr));
    memset(&lanPeer, 0, sizeof(lanPeer));
    if (const char* d = getenv("MELONDS_CABLE_DELAY_MS")) delayMs = (u32)atoi(d);

    setState(State::Gathering, 0);
    s4 = udpSocket(AF_INET, false);
    s6 = udpSocket(AF_INET6, false);
    if (s4 == INVALID_SOCKET && s6 == INVALID_SOCKET)
    {
        setState(State::Failed, 0);
        say("Liaison sans fil directe impossible : pas de connexion");     // OSD font: ASCII only
        WSACleanup();
        return;
    }
    std::vector<Cand> mine;
    gatherLocal(mine, localPort(s4), localPort(s6));
    Cand pub;
    bool havePub = (s4 != INVALID_SOCKET) && stunQuery(s4, pub);
    if (havePub) addCand(mine, pub);
    mySignal = encodeSignal(myToken, mine);
    Log("%s, %u candidates (public IPv4 %s), token %08X, simulated delay %u ms", host ? "host" : "joiner",
        (unsigned)mine.size(), havePub ? "yes" : "no", myToken, delayMs);
    checkStart = nowMs();
    setState(State::Checking, 0);

    while (!gStop)
    {
        u32 t = nowMs();

        bool gotSignal = false;
        u32 tok = 0;
        std::vector<Cand> cands;
        {
            std::lock_guard<std::mutex> lk(gMx);
            if (gPeerGen != peerGenSeen)
            {
                peerGenSeen = gPeerGen;
                gotSignal = true;
                tok = gPeerToken;
                cands = gPeerCands;
            }
        }
        if (gotSignal)
        {
            if (tok != peerToken)
            {
                // First contact, or the peer restarted its side: forget the
                // old session and send our addresses back at once.
                if (connected) dropLink(nullptr);
                peerToken = tok;
                signalNow = true;
            }
            peerCands = cands;
            if (!connected) { checkStart = t; failedSaid = false; }
        }

        if (!connected)
        {
            if (signalNow || t - lastSignal >= kSignalEveryMs)
            {
                postSignal();
                lastSignal = t;
                signalNow = false;
            }
            if (!peerCands.empty())
            {
                // Full rate during the check window, then a slow retry so a
                // late peer (or a router that needed both sides) still links.
                bool window = (t - checkStart) < kCheckWindowMs;
                if (t - lastPing >= (window ? 25u : 1000u))
                {
                    pingCandidates();
                    lastPing = t;
                }
                if (!window && !failedSaid)
                {
                    failedSaid = true;
                    setState(State::Failed, 0);
                    say("Pas de liaison sans fil directe : Salle Union indisponible (voir LISEZMOI)");
                    Log("no direct path after %u ms", kCheckWindowMs);
                }
            }
        }
        else
        {
            if (t - lastProbe >= 1000)
            {
                ping(pathSock, pathAddr, pathLen);      // keeps the round trip measured
                lastProbe = t;
            }
            if (t - lastTx >= 500) keep();
            if (t - lastPeerRx > kSilenceMs)
                dropLink("Liaison sans fil directe perdue, nouvelle tentative...");
            else
                manageLan(t);
        }

        fd_set rd;
        FD_ZERO(&rd);
        if (s4 != INVALID_SOCKET) FD_SET(s4, &rd);
        if (s6 != INVALID_SOCKET) FD_SET(s6, &rd);
        if (lan != INVALID_SOCKET) FD_SET(lan, &rd);
        timeval tv = { 0, delayQ.empty() ? 2000 : 500 };
        int top = 0;                                // ignored by Winsock, highest fd + 1 on POSIX
        for (SOCKET fd : { s4, s6, lan })
            if (fd != INVALID_SOCKET && (int)fd >= top) top = (int)fd + 1;
        if (select(top, &rd, nullptr, nullptr, &tv) > 0)
        {
            if (s4 != INVALID_SOCKET && FD_ISSET(s4, &rd)) pumpPeer(s4);
            if (s6 != INVALID_SOCKET && FD_ISSET(s6, &rd)) pumpPeer(s6);
            if (lan != INVALID_SOCKET && FD_ISSET(lan, &rd)) pumpLan();
        }
        flushDelayed();
    }

    endLan();
    if (s4 != INVALID_SOCKET) closesocket(s4);
    if (s6 != INVALID_SOCKET) closesocket(s6);
    if (lan != INVALID_SOCKET) closesocket(lan);
    WSACleanup();
}

}

void Start(bool lanHost)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (gRunning) return;
    gRunning = true;
    gStop = false;
    gLanFailed = false;
    gState = State::Gathering;
    gRtt = 0;
    gOutSignals.clear();
    // A peer signal that came before us is kept: it is this session's.
    gThread = new std::thread([lanHost]() {
        Worker w(lanHost);
        w.run();
    });
}

void Stop()
{
    std::thread* t;
    {
        std::lock_guard<std::mutex> lk(gMx);
        if (!gRunning) return;
        gRunning = false;
        gStop = true;
        t = gThread;
        gThread = nullptr;
    }
    if (t)
    {
        t->join();
        delete t;
    }
    std::lock_guard<std::mutex> lk(gMx);
    gState = State::Off;
    gRtt = 0;
    gOutSignals.clear();
    gPeerCands.clear();
    gPeerToken = 0;
}

bool Running()
{
    std::lock_guard<std::mutex> lk(gMx);
    return gRunning;
}

int TakeSignal(u8* out, int max)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (gOutSignals.empty()) return 0;
    std::vector<u8> s = std::move(gOutSignals.front());
    gOutSignals.pop_front();
    if ((int)s.size() > max) return 0;
    memcpy(out, s.data(), s.size());
    return (int)s.size();
}

void OnSignal(const u8* data, int len)
{
    // Untrusted input: decode strictly, take it whole or not at all.
    if (len < 7 || data[0] != kSigVersion || data[1] != kSigCandidates) return;
    u32 token = rd32(data + 2);
    int count = data[6];
    if (!token || count > (int)kMaxCands) return;
    std::vector<Cand> cands;
    int off = 7;
    for (int i = 0; i < count; i++)
    {
        if (off + 3 > len) return;
        Cand c;
        c.family = data[off];
        c.port = rd16(data + off + 1);
        int alen = (c.family == 4) ? 4 : (c.family == 6) ? 16 : 0;
        if (!alen || !c.port || off + 3 + alen > len) return;
        memcpy(c.addr, data + off + 3, alen);
        off += 3 + alen;
        cands.push_back(c);
    }
    std::lock_guard<std::mutex> lk(gMx);
    gPeerToken = token;
    gPeerCands = cands;
    gPeerGen++;
}

bool TakeLanRequest(LanRequest* out)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (gLanReqs.empty()) return false;
    *out = gLanReqs.front();
    gLanReqs.pop_front();
    return true;
}

void LanStarted(bool ok)
{
    if (ok) gLanUp = true;
    else gLanFailed = true;
}

void LanEnded()
{
    gLanUp = false;
}

bool LanActive()
{
    return gLanUp;
}

bool TakeMessage(char* out, int max)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (gMsgs.empty() || max <= 0) return false;
    snprintf(out, max, "%s", gMsgs.front().c_str());
    gMsgs.pop_front();
    return true;
}

State GetState(int* rttMs)
{
    std::lock_guard<std::mutex> lk(gMx);
    if (rttMs) *rttMs = gRtt;
    return gState;
}

void Log(const char* fmt, ...)
{
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    printf("[CABLE] %s\n", line);
    fflush(stdout);
    std::lock_guard<std::mutex> lk(gMx);
    char stamped[280];
    snprintf(stamped, sizeof(stamped), "%u %s", nowMs() % 1000000, line);
    gLog.push_back(stamped);
    while (gLog.size() > 24) gLog.pop_front();
}

void DebugString(char* out, int max)
{
    static const char* names[] = { "off", "gathering", "checking", "connected", "failed" };
    std::lock_guard<std::mutex> lk(gMx);
    int p = snprintf(out, max, "cable state=%s rtt=%d running=%d lanUp=%d", names[(int)gState], gRtt,
        gRunning ? 1 : 0, gLanUp ? 1 : 0);
    for (const std::string& l : gLog)
    {
        if (p < 0 || p >= max) break;
        p += snprintf(out + p, max - p, "\n  %s", l.c_str());
    }
}

}
