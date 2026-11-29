// LAIKA 64 - online play: consoles talking directly (see xb_p2p.h).

#include <xtl.h>
#include <winsockx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../core/common/h64_log.h"
#include "xb_net.h"
#include "xb_p2p.h"

extern "C" VOID XeCryptRandom(PBYTE pb, DWORD cb);   // xboxkrnl export

#define SO_MARKINSECURE 0x5801      // RGH homebrew: this socket outside Xbox Live (as xb_net.cpp)
#define P2P_MAGIC 0x4C363450u       // "L64P"
#define P2P_STUN_MS 1500            // the STUN servers' answers waited for at most
#define P2P_MSGS 12                 // messages in one packet at most
#define P2P_QUEUE 512               // messages received and not read yet
#define P2P_HEARD_MS 1000           // a console heard this lately: "heard" in the packets (probes go every 100 ms)

// A packet: the header, then `count` messages of 16 bytes.
struct P2pHead { u32 magic, token; u8 port, kind, heard, count; };   // kind 0: probe, 1: messages, 2: passed on
// P2P_RELAY: another console's messages the sender (the game's host, P2pRelay) passes on to one that does not reach it:
// each message's first byte (its type's high byte) is the port it comes from.
enum { P2P_PROBE = 0, P2P_DATA, P2P_RELAY };

// The STUN servers asked at once: the first answer is the address told to the others; two answers with different ports
// mean a router that maps each destination apart ("hard": the direct way between two of them rarely opens).
static const struct { const char *host; u_short port; const char *name; } s_stun[] = {
    { "stun.cloudflare.com", 3478, "Cloudflare" },
    { "stun.l.google.com", 19302, "Google" },
};
#define P2P_STUNS (int)(sizeof(s_stun) / sizeof(s_stun[0]))
static int s_natHard;   // P2pNatHard
static int s_drop;      // P2pSetDrop

struct P2pPeerAddr
{
    sockaddr_in cand[2];   // public, local (sin_port 0: none)
    sockaddr_in addr;      // where its packets come from (the way that works), once heard
    int heard;             // its packets arrive
    int hearsMe;           // its packets say mine arrive
    DWORD lastHeard;
};

static SOCKET s_sock = INVALID_SOCKET;
static u32 s_token;
static int s_myPort;
static P2pPeerAddr s_peer[P2P_PLAYERS + 1];
static u8 s_queue[P2P_QUEUE][17];   // port, then the message
static int s_qHead, s_qTail;
static DWORD s_probeAt;

static int addr_parse(const char *text, sockaddr_in *out)
{
    char ip[24];
    const char *colon = strchr(text, ':');
    memset(out, 0, sizeof(*out));
    if (!colon || colon - text >= (int)sizeof(ip)) return 0;
    memcpy(ip, text, colon - text);
    ip[colon - text] = 0;
    out->sin_family = AF_INET;
    out->sin_addr.s_addr = inet_addr(ip);
    out->sin_port = htons((u_short)atoi(colon + 1));
    return out->sin_addr.s_addr != INADDR_NONE && out->sin_port != 0;
}

static void addr_text(const sockaddr_in *a, char *out, size_t size)
{
    const u8 *ip = (const u8 *)&a->sin_addr;
    _snprintf(out, size - 1, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], (unsigned)ntohs(a->sin_port));
    out[size - 1] = 0;
}

// The address the internet sees this socket at (STUN Binding, RFC 5389's XOR-MAPPED-ADDRESS), asked of every server in
// s_stun at once: 1 when one answered (*mapped: the first answer). With two answers, s_natHard: their ports differ.
static int stun_parse(const u8 *buf, int n, const u8 *req, sockaddr_in *mapped)
{
    int at = 20, len;
    if (n < 20 || buf[0] != 0x01 || buf[1] != 0x01 || memcmp(buf + 4, req + 4, 16)) return 0;   // a Binding Success for this request
    len = (buf[2] << 8) | buf[3];
    if (len > n - 20) len = n - 20;
    while (at + 4 <= 20 + len)
    {
        const int type = (buf[at] << 8) | buf[at + 1], alen = (buf[at + 2] << 8) | buf[at + 3];
        const u8 *v = buf + at + 4;
        if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01)   // XOR-MAPPED-ADDRESS (or MAPPED-ADDRESS), IPv4
        {
            const int x = type == 0x0020;
            u8 *ipb = (u8 *)&mapped->sin_addr;
            memset(mapped, 0, sizeof(*mapped));
            mapped->sin_family = AF_INET;
            mapped->sin_port = htons((u_short)((((v[2] << 8) | v[3]) ^ (x ? 0x2112 : 0)) & 0xFFFF));
            ipb[0] = (u8)(v[4] ^ (x ? 0x21 : 0)); ipb[1] = (u8)(v[5] ^ (x ? 0x12 : 0));
            ipb[2] = (u8)(v[6] ^ (x ? 0xA4 : 0)); ipb[3] = (u8)(v[7] ^ (x ? 0x42 : 0));
            return 1;
        }
        at += 4 + ((alen + 3) & ~3);
    }
    return 0;
}

static int stun_ask(sockaddr_in *mapped)
{
    u8 req[P2P_STUNS][20], buf[512];
    sockaddr_in sa[P2P_STUNS], got[P2P_STUNS];
    int have[P2P_STUNS], k, answers = 0, first = -1;
    DWORD t0, sentAt = 0;
    char text[P2P_STUNS][32];
    s_natHard = 0;
    for (k = 0; k < P2P_STUNS; k++)
    {
        unsigned long ip = 0;
        have[k] = 0;
        memset(req[k], 0, sizeof(req[k]));
        req[k][1] = 0x01;                                                   // Binding Request, no attributes
        req[k][4] = 0x21; req[k][5] = 0x12; req[k][6] = 0xA4; req[k][7] = 0x42;   // the magic cookie
        XeCryptRandom(req[k] + 8, 12);                                      // the transaction id
        memset(&sa[k], 0, sizeof(sa[k]));
        if (!NetResolve(s_stun[k].host, &ip)) { have[k] = -1; continue; }   // (not reached: not asked)
        sa[k].sin_family = AF_INET;
        sa[k].sin_port = htons(s_stun[k].port);
        sa[k].sin_addr.s_addr = ip;
    }
    for (t0 = GetTickCount(); GetTickCount() - t0 < P2P_STUN_MS;)
    {
        sockaddr_in from;
        int fl = sizeof(from), n, waiting = 0;
        for (k = 0; k < P2P_STUNS; k++)
            if (!have[k]) waiting = 1;
        if (!waiting) break;
        if (GetTickCount() - sentAt >= 400)
        {
            for (k = 0; k < P2P_STUNS; k++)
                if (!have[k]) sendto(s_sock, (const char *)req[k], sizeof(req[k]), 0, (const sockaddr *)&sa[k], sizeof(sa[k]));
            sentAt = GetTickCount();
        }
        n = recvfrom(s_sock, (char *)buf, sizeof(buf), 0, (sockaddr *)&from, &fl);
        if (n < 20) { Sleep(10); continue; }
        for (k = 0; k < P2P_STUNS; k++)
            if (!have[k] && stun_parse(buf, n, req[k], &got[k]))
            {
                have[k] = 1;
                answers++;
                if (first < 0) first = k;
            }
    }
    for (k = 0; k < P2P_STUNS; k++)
        if (have[k] == 1) addr_text(&got[k], text[k], sizeof(text[k]));
        else strcpy(text[k], have[k] < 0 ? "not found" : "no answer");
    if (answers >= 2) s_natHard = got[0].sin_port != got[1].sin_port || got[0].sin_addr.s_addr != got[1].sin_addr.s_addr;
    H64_INFO("[p2p] STUN: %s %s, %s %s -> %s", s_stun[0].name, text[0], s_stun[1].name, text[1],
             answers >= 2 ? (s_natHard ? "router maps each address apart (hard)" : "same address for both (easy)") : answers ? "one answer" : "none");
    if (first < 0) return 0;
    *mapped = got[first];
    return 1;
}

int P2pNatHard(void) { return s_natHard; }
void P2pSetDrop(int port) { s_drop = port; }

int P2pOpen(u32 token, int myPort, char *cand, size_t size)
{
    sockaddr_in sa, mapped, local;
    BOOL one = TRUE;
    u_long nb = 1;
    XNADDR xna;
    char pub[32] = "-", lan[32];
    int fl = sizeof(local);
    P2pClose();
    if (myPort < 1 || myPort > P2P_PLAYERS || !NetStart(0)) return 0;
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock == INVALID_SOCKET) { H64_INFO("[p2p] no UDP socket (%d)", WSAGetLastError()); return 0; }
    setsockopt(s_sock, SOL_SOCKET, SO_MARKINSECURE, (const char *)&one, sizeof(one));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    if (bind(s_sock, (const sockaddr *)&sa, sizeof(sa)) != 0) { H64_INFO("[p2p] bind failed (%d)", WSAGetLastError()); P2pClose(); return 0; }
    ioctlsocket(s_sock, FIONBIO, &nb);
    s_token = token;
    s_myPort = myPort;
    memset(s_peer, 0, sizeof(s_peer));
    s_qHead = s_qTail = 0;
    s_probeAt = 0;
    // The local address: the console's own on the network, the socket's port.
    memset(&local, 0, sizeof(local));
    getsockname(s_sock, (sockaddr *)&local, &fl);
    while (XNetGetTitleXnAddr(&xna) == XNET_GET_XNADDR_PENDING) Sleep(10);
    local.sin_addr = xna.ina;
    addr_text(&local, lan, sizeof(lan));
    if (stun_ask(&mapped)) addr_text(&mapped, pub, sizeof(pub));
    _snprintf(cand, size - 1, "%s %s", pub, lan);
    cand[size - 1] = 0;
    H64_INFO("[p2p] port %d: public %s, local %s", myPort, pub, lan);
    return 1;
}

void P2pPeer(int port, const char *cand)
{
    char pub[32] = "", lan[32] = "";
    if (port < 1 || port > P2P_PLAYERS || port == s_myPort) return;
    sscanf(cand, "%31s %31s", pub, lan);
    addr_parse(pub, &s_peer[port].cand[0]);
    addr_parse(lan, &s_peer[port].cand[1]);
    H64_INFO("[p2p] port %d is at %s (local %s)", port, pub, lan);
}

// The consoles heard lately (not once): a way that went quiet one way only (its packets no longer coming here)
// is told to the other end, whose P2pReached drops - it took the direct way again on its own, sent its inputs only
// there and the game waited for them forever (3 consoles, Mario Kart 2026-11-27).
static u8 heard_mask(void)
{
    const DWORD now = GetTickCount();
    int p;
    u8 m = 0;
    for (p = 1; p <= P2P_PLAYERS; p++)
        if (s_peer[p].heard && now - s_peer[p].lastHeard < P2P_HEARD_MS) m |= (u8)(1u << p);
    return m;
}

static void send_to(int port, const void *pkt, int len)
{
    P2pPeerAddr *pe = &s_peer[port];
    int k;
    if (pe->heard) { sendto(s_sock, (const char *)pkt, len, 0, (const sockaddr *)&pe->addr, sizeof(pe->addr)); return; }
    for (k = 0; k < 2; k++)   // not heard yet: every address it gave
        if (pe->cand[k].sin_port) sendto(s_sock, (const char *)pkt, len, 0, (const sockaddr *)&pe->cand[k], sizeof(pe->cand[k]));
}

// The packets waiting on the socket: their messages queued, the senders' addresses learned.
static void read_packets(void)
{
    u8 buf[sizeof(P2pHead) + P2P_MSGS * 16 + 16];
    for (;;)
    {
        sockaddr_in from;
        int fl = sizeof(from), n = recvfrom(s_sock, (char *)buf, sizeof(buf), 0, (sockaddr *)&from, &fl), k;
        P2pHead h;
        P2pPeerAddr *pe;
        if (n < (int)sizeof(P2pHead)) { if (n < 0) return; continue; }
        memcpy(&h, buf, sizeof(h));
        if (h.magic != P2P_MAGIC || h.token != s_token || h.port < 1 || h.port > P2P_PLAYERS || h.port == s_myPort) continue;
        if (h.port == s_drop) continue;   // (laika64dev.ini p2pdrop)
        pe = &s_peer[h.port];
        pe->addr = from;   // the way its packets come is the way back
        pe->heard = 1;
        pe->hearsMe = (h.heard >> s_myPort) & 1;
        pe->lastHeard = GetTickCount();
        if (h.kind != P2P_DATA && h.kind != P2P_RELAY) continue;
        for (k = 0; k < h.count && (int)sizeof(P2pHead) + (k + 1) * 16 <= n; k++)
        {
            const int next = (s_qTail + 1) % P2P_QUEUE;
            const u8 *m = buf + sizeof(P2pHead) + k * 16;
            int from = h.port;
            if (h.kind == P2P_RELAY)
            {
                // Passed on by the host: the port it comes from in its first byte; that console heard now (through it).
                from = m[0];
                if (from < 1 || from > P2P_PLAYERS || from == s_myPort) continue;
                s_peer[from].lastHeard = GetTickCount();
            }
            if (next == s_qHead) break;   // full: the rest is lost (the next packets repeat the inputs)
            s_queue[s_qTail][0] = (u8)from;
            memcpy(s_queue[s_qTail] + 1, m, 16);
            s_qTail = next;
        }
    }
}

int P2pPunch(int ms)
{
    const DWORD t0 = GetTickCount();
    int p, mask = 0;
    if (s_sock == INVALID_SOCKET) return 0;
    do
    {
        if (GetTickCount() - s_probeAt >= 100)
        {
            P2pHead h;
            h.magic = P2P_MAGIC;
            h.token = s_token;
            h.port = (u8)s_myPort;
            h.kind = P2P_PROBE;
            h.heard = heard_mask();
            h.count = 0;
            for (p = 1; p <= P2P_PLAYERS; p++)
                if (p != s_myPort && (s_peer[p].cand[0].sin_port || s_peer[p].cand[1].sin_port || s_peer[p].heard)) send_to(p, &h, sizeof(h));
            s_probeAt = GetTickCount();
        }
        read_packets();
        if (GetTickCount() - t0 < (DWORD)ms) Sleep(5);
    } while (GetTickCount() - t0 < (DWORD)ms);
    for (p = 1; p <= P2P_PLAYERS; p++)
        if (P2pReached(p)) mask |= 1 << p;
    return mask;
}

int P2pReached(int port) { return port >= 1 && port <= P2P_PLAYERS && s_peer[port].heard && s_peer[port].hearsMe; }

void P2pSend(const void *msgs, int count)
{
    u8 pkt[sizeof(P2pHead) + P2P_MSGS * 16];
    P2pHead h;
    int p;
    if (s_sock == INVALID_SOCKET) return;
    if (count > P2P_MSGS) count = P2P_MSGS;
    h.magic = P2P_MAGIC;
    h.token = s_token;
    h.port = (u8)s_myPort;
    h.kind = P2P_DATA;
    h.heard = heard_mask();
    h.count = (u8)count;
    memcpy(pkt, &h, sizeof(h));
    memcpy(pkt + sizeof(h), msgs, count * 16);
    for (p = 1; p <= P2P_PLAYERS; p++)
        if (p != s_myPort && s_peer[p].heard) send_to(p, pkt, sizeof(h) + count * 16);
}

void P2pRelay(int toPort, const void *msgs, int count)
{
    u8 pkt[sizeof(P2pHead) + P2P_MSGS * 16];
    P2pHead h;
    if (s_sock == INVALID_SOCKET || toPort < 1 || toPort > P2P_PLAYERS || toPort == s_myPort || !s_peer[toPort].heard || count <= 0) return;
    if (count > P2P_MSGS) count = P2P_MSGS;
    h.magic = P2P_MAGIC;
    h.token = s_token;
    h.port = (u8)s_myPort;
    h.kind = P2P_RELAY;
    h.heard = heard_mask();
    h.count = (u8)count;
    memcpy(pkt, &h, sizeof(h));
    memcpy(pkt + sizeof(h), msgs, count * 16);
    send_to(toPort, pkt, sizeof(h) + count * 16);
}

int P2pRecv(void *msg, int *port)
{
    if (s_sock == INVALID_SOCKET) return 0;
    if (s_qHead == s_qTail) read_packets();
    if (s_qHead == s_qTail) return 0;
    *port = s_queue[s_qHead][0];
    memcpy(msg, s_queue[s_qHead] + 1, 16);
    s_qHead = (s_qHead + 1) % P2P_QUEUE;
    return 1;
}

u32 P2pLastHeard(int port) { return port >= 1 && port <= P2P_PLAYERS ? s_peer[port].lastHeard : 0; }

void P2pClose(void)
{
    if (s_sock != INVALID_SOCKET) closesocket(s_sock);
    s_sock = INVALID_SOCKET;
    memset(s_peer, 0, sizeof(s_peer));
    s_qHead = s_qTail = 0;
}
