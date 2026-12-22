/*
 * netio_win.c - the sockets of http.c in Portals: Winsock (ws2_32.dll, part
 * of portals.dll) looked up by name: getaddrinfo (A and AAAA, the system's
 * order), connect to each address until one answers, send/recv with
 * SO_RCVTIMEO / SO_SNDTIMEO.
 */
#include "http.h"

typedef struct addrinfo_ {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    char *ai_canonname;
    void *ai_addr;
    struct addrinfo_ *ai_next;
} addrinfo_;
#define WS(name, ret, args) typedef ret (WINAPI *name##_t) args; \
    static name##_t ws_##name(void) { static name##_t f; if (!f) f = (name##_t)find_export(find_dll("ws2_32.dll"), #name); return f; }
WS(WSAStartup, int, (u16, void *))
WS(getaddrinfo, int, (const char *, const char *, const addrinfo_ *, addrinfo_ **))
WS(freeaddrinfo, void, (addrinfo_ *))
WS(socket, u64, (int, int, int))
WS(connect, int, (u64, const void *, int))
WS(send, int, (u64, const char *, int, int))
WS(recv, int, (u64, char *, int, int))
WS(closesocket, int, (u64))
WS(setsockopt, int, (u64, int, int, const char *, int))
WS(WSAGetLastError, int, (void))
WS(inet_ntop, const char *, (int, const void *, char *, size_t))

static void startup(void)
{
    static int done;
    if (!done) { u8 wsa[512]; ws_WSAStartup()(0x0202, wsa); done = 1; }
}

int netio_connect(const char *host, u16 port, int timeout_ms, netsock *out, char *addr, size_t addrmax)
{
    (void)timeout_ms;
    startup();
    char ps[8];
    fmt_snprintf(ps, sizeof ps, "%u", port);
    addrinfo_ hints, *list = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = 1;                       /* SOCK_STREAM */
    if (ws_getaddrinfo()(host, ps, &hints, &list) || !list) return HTTP_E_RESOLVE;
    int r = HTTP_E_CONNECT;
    for (addrinfo_ *a = list; a; a = a->ai_next) {
        u64 s = ws_socket()(a->ai_family, 1, 6);
        if (s == ~0ull) continue;
        if (!ws_connect()(s, a->ai_addr, (int)a->ai_addrlen)) {
            *out = (netsock)s;
            if (addr && addrmax) {
                const u8 *sa = a->ai_addr;
                addr[0] = 0;
                ws_inet_ntop()(a->ai_family, a->ai_family == 23 ? sa + 8 : sa + 4, addr, addrmax);
            }
            r = 0;
            break;
        }
        if (ws_WSAGetLastError()() == 10060) r = HTTP_E_TIMEOUT;   /* WSAETIMEDOUT */
        ws_closesocket()(s);
    }
    ws_freeaddrinfo()(list);
    return r;
}

int netio_send(netsock s, const void *p, int n)
{
    int r = ws_send()((u64)s, p, n, 0);
    return r < 0 ? HTTP_E_SEND : r;
}

int netio_recv(netsock s, void *p, int n)
{
    int r = ws_recv()((u64)s, p, n, 0);
    if (r >= 0) return r;
    return ws_WSAGetLastError()() == 10060 ? HTTP_E_TIMEOUT : HTTP_E_CLOSED;
}

void netio_set_timeouts(netsock s, int recv_ms, int send_ms)
{
    u32 r = (u32)recv_ms, w = (u32)send_ms;
    ws_setsockopt()((u64)s, 0xFFFF, 0x1006, (const char *)&r, 4);   /* SOL_SOCKET, SO_RCVTIMEO */
    ws_setsockopt()((u64)s, 0xFFFF, 0x1005, (const char *)&w, 4);   /* SO_SNDTIMEO */
}

void netio_close(netsock s) { ws_closesocket()((u64)s); }
