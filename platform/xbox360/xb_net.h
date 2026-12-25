// LAIKA 64 - HTTPS downloads from the console (the update check, box art and
// game information).
//
// The Xbox 360 libraries speak no modern TLS: BearSSL (third_party/bearssl,
// MIT) does TLS 1.2. Server certificates are not checked against root
// certificates (the console has none to give BearSSL), so a download can only
// be trusted as much as the network: callers use what they fetch as data
// (version numbers, pictures, text), never as code, and check it as such.
// Sockets to the internet need XNET_STARTUP_BYPASS_SECURITY and the
// "insecure" socket option, which RGH/JTAG kernels honour.
//
// Calls block (DNS, connection, transfer; 10 s time-outs): use them from a
// worker thread, never from the UI thread. Several threads may download at
// the same time (each call has its own TLS state).
#ifndef XB_NET_H
#define XB_NET_H

#include <stdio.h>
#include "../../core/common/h64_types.h"

// Starts the network stack (first call) and waits up to 15 s for a link and
// an address. Returns 1 when online. Later calls return the first answer
// at once (no new wait) unless `retry` is set.
int NetStart(int retry);

// Check key netblackhole=1: names still resolve, but every connection goes to an
// address that never answers (each one gives up after its connect time).
void NetSetBlackhole(int on);
// The host whose connections are timed, and the last one's time to connect (ms, 0 none yet).
void NetTimeHost(const char *host);
int NetHostConnectMs(void);

// GET https://host/path over HTTP/1.1. Redirects are followed (up to 4) when
// `follow` is set; otherwise a redirect's Location goes to `location`. With
// `body` NULL only the headers are read. The body (Content-Length, chunked or
// up to the end of the connection) is malloc'd with a NUL after it; answers
// longer than `maxLen` fail.
// Returns the HTTP status (200, 404...), or 0 when the server could not be
// reached (no DNS answer, no connection, TLS failure, time-out).
int NetGet(const char *host, const char *path, int follow, u8 **body, u32 *len, u32 maxLen, char *location, int locSize);
// NetGet (redirects followed) sending `headers` too: whole lines, each ending in "\r\n".
int NetGetHeaders(const char *host, const char *path, const char *headers, u8 **body, u32 *len, u32 maxLen);

// How far a download is (NetGetEx), read from another thread: the body's bytes
// so far and its Content-Length (0 while unknown, or chunked).
struct NetProgress { volatile long got, total; };
// NetGet that keeps `progress` up to date as the body arrives (NULL: none).
int NetGetEx(const char *host, const char *path, int follow, u8 **body, u32 *len, u32 maxLen, char *location, int locSize,
             NetProgress *progress);
// GET into `file` (redirects followed) as the body arrives, its size known
// (Content-Length): for files too big to hold in memory. `cancel` set (any
// thread) stops it. Returns the HTTP status, or 0 (also when stopped or cut).
int NetDownload(const char *host, const char *path, FILE *file, u32 *len, NetProgress *progress, volatile long *cancel);
// The same for the bytes from..to only (a Range: 206 when the server sends that part), written where `file` is.
int NetDownloadRange(const char *host, const char *path, FILE *file, u32 from, u32 to, u32 *len, NetProgress *progress, volatile long *cancel);

// A host name or a dotted address as an IPv4 address in network order (in_addr's s_addr): 1 when found.
// For the plain sockets of the online play (xb_online.cpp); blocks like the rest (DNS).
int NetResolve(const char *host, unsigned long *ipv4);

// ---- WebSocket over TLS (wss://host/path), for the online play's rooms and their games ----
// Opening blocks (DNS, connection, TLS, the upgrade); after that nothing waits unless asked to.
// Messages are small (up to 1024 bytes sent, 4096 received).
struct NetWs;
NetWs *NetWsOpen(const char *host, const char *path);   // NULL when it could not be opened
int NetWsLastStatus(void);   // the last NetWsOpen's answer: 101 opened, else its HTTP status (0: none)
// One message (binary; `text`: a text one): 1 when sent, 0 when the connection is over.
int NetWsSend(NetWs *w, const void *data, int len, int text = 0);
// The next message into `buf` (at most `max` bytes of it): its length; 0 when none came within `ms`
// (0: do not wait); -1 when the connection is over. *text (may be NULL): 1 for a text message.
int NetWsRecv(NetWs *w, void *buf, int max, int ms, int *text);
// Why the connection is over (a socket error, the server's close and its code, a message refused): for the log.
const char *NetWsWhy(const NetWs *w);
void NetWsClose(NetWs *w);

#endif
