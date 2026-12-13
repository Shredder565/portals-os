/*
 * test_ws2.c - ws2_32 (the user-mode half, net/ws2_32.c) end to end on the
 * host: Winsock calls -> "system calls" (direct calls here) -> sock_sys.c ->
 * sockets -> TCP/UDP over loopback, with the fake clock of host_glue.c.
 * Functions are looked up by name in ws2_32_exports, as the program loader
 * would, and called with the Microsoft x64 ABI.
 */
#include "../../net/net.h"
#include "../../net/sock_sys.h"

#define WSAAPI __attribute__((ms_abi))
typedef u64 SOCKET;
typedef struct { u16 family; u16 port; u32 addr; u8 zero[8]; } sockaddr_in;
typedef struct { u32 fd_count; u32 pad; SOCKET fd_array[64]; } ws_fd_set;
typedef struct { int tv_sec, tv_usec; } timeval;
typedef struct { int ai_flags, ai_family, ai_socktype, ai_protocol; u64 ai_addrlen; char *ai_canonname; sockaddr_in *ai_addr; void *ai_next; } addrinfo;
typedef struct { char *h_name; char **h_aliases; short h_addrtype, h_length; char **h_addr_list; } hostent;

typedef struct { const char *name; void *addr; } export_t;
extern const export_t ws2_32_exports[];
const char *ws2_32_ordinal_name(u16 ordinal);
static int failures;
#define CHECK(cond, ...) do { if (cond) printf("PASS " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

static void *fn(const char *name)
{
    for (int i = 0; ws2_32_exports[i].name; i++) if (!strcmp(ws2_32_exports[i].name, name)) return ws2_32_exports[i].addr;
    printf("FAIL export %s missing\n", name);
    exit(1);
}
#define W(ret, name, ...) ret (WSAAPI *name)(__VA_ARGS__) = fn(#name)
#define WX(ret, var, name, ...) ret (WSAAPI *var)(__VA_ARGS__) = fn(name)

int main(void)
{
    net_init();
    W(int, WSAStartup, u16, void *);
    W(int, WSAGetLastError, void);
    WX(SOCKET, socket, "socket", int, int, int);
    WX(int, bind, "bind", SOCKET, const void *, int);
    WX(int, listen, "listen", SOCKET, int);
    WX(SOCKET, accept, "accept", SOCKET, void *, int *);
    WX(int, connect, "connect", SOCKET, const void *, int);
    WX(int, send, "send", SOCKET, const char *, int, int);
    WX(int, recv, "recv", SOCKET, char *, int, int);
    WX(int, sendto, "sendto", SOCKET, const char *, int, int, const void *, int);
    WX(int, recvfrom, "recvfrom", SOCKET, char *, int, int, void *, int *);
    WX(int, closesocket, "closesocket", SOCKET);
    WX(int, ioctlsocket, "ioctlsocket", SOCKET, int, u32 *);
    WX(int, select, "select", int, ws_fd_set *, ws_fd_set *, ws_fd_set *, const timeval *);
    WX(int, fdisset, "__WSAFDIsSet", SOCKET, ws_fd_set *);
    WX(u16, htons, "htons", u16);
    WX(u32, inet_addr, "inet_addr", const char *);
    WX(char *, inet_ntoa, "inet_ntoa", u32);
    WX(int, getaddrinfo, "getaddrinfo", const char *, const char *, const addrinfo *, addrinfo **);
    WX(void, freeaddrinfo, "freeaddrinfo", addrinfo *);
    WX(hostent *, gethostbyname, "gethostbyname", const char *);
    WX(int, getsockname, "getsockname", SOCKET, void *, int *);
    WX(int, getpeername, "getpeername", SOCKET, void *, int *);
    WX(int, getsockopt, "getsockopt", SOCKET, int, int, char *, int *);

    u8 wsadata[408];
    CHECK(WSAStartup(0x0202, wsadata) == 0 && *(u16 *)wsadata == 0x0202 && !strcmp((char *)wsadata + 16, "Portals Core Winsock 2.2 (IPv4)"),
          "WSAStartup 2.2 (Win64 WSADATA layout)");
    CHECK(htons(0x1234) == 0x3412 && inet_addr("10.0.2.15") == 0x0F02000A && !strcmp(inet_ntoa(0x0F02000A), "10.0.2.15"),
          "htons / inet_addr / inet_ntoa");
    CHECK(socket(23, 1, 0) == ~0ull && WSAGetLastError() == 10047, "AF_INET6 -> WSAEAFNOSUPPORT");

    /* TCP over loopback: listen, non-blocking connect + select, accept, send/recv */
    SOCKET l = socket(2, 1, 6), c = socket(2, 1, 6);
    sockaddr_in a = { 2, htons(8080), 0, { 0 } };
    CHECK(l != ~0ull && bind(l, &a, sizeof a) == 0 && listen(l, 4) == 0, "socket/bind/listen");
    u32 on = 1;
    ioctlsocket(c, (int)0x8004667E, &on);                       /* FIONBIO */
    a.addr = inet_addr("127.0.0.1");
    int r = connect(c, &a, sizeof a);
    CHECK(r == -1 && WSAGetLastError() == 10035, "non-blocking connect -> WSAEWOULDBLOCK");
    ws_fd_set wr = { 1, 0, { c } }, rd = { 1, 0, { l } };
    timeval tv = { 2, 0 };
    r = select(0, NULL, &wr, NULL, &tv);
    int r2 = select(0, &rd, NULL, NULL, &tv);
    CHECK(r == 1 && fdisset(c, &wr) && r2 == 1 && fdisset(l, &rd), "select: connecting socket writable, listener readable");
    sockaddr_in peer;
    int plen = sizeof peer;
    SOCKET s = accept(l, &peer, &plen);
    CHECK(s != ~0ull && peer.addr == inet_addr("127.0.0.1") && plen == 16, "accept + peer address");
    on = 0;
    ioctlsocket(c, (int)0x8004667E, &on);
    static char big[100000], got[100000];
    for (int i = 0; i < (int)sizeof big; i++) big[i] = (char)(i * 7 + 3);
    int sent = send(c, big, sizeof big, 0);
    int n = 0;
    while (n < (int)sizeof got) { int k = recv(s, got + n, sizeof got - n, 0); if (k <= 0) break; n += k; }
    CHECK(sent == (int)sizeof big && n == (int)sizeof got && !memcmp(big, got, sizeof big), "send/recv 100 KB through the system call layer");
    sockaddr_in me;
    int mlen = sizeof me;
    CHECK(getsockname(c, &me, &mlen) == 0 && me.addr == inet_addr("127.0.0.1") && me.port != 0 &&
          getpeername(c, &me, &mlen) == 0 && me.port == htons(8080), "getsockname / getpeername");
    closesocket(c);
    CHECK(recv(s, got, 10, 0) == 0, "recv returns 0 after the peer closes");
    closesocket(s);
    closesocket(l);

    /* connection refused */
    c = socket(2, 1, 0);
    a.port = htons(8081);
    r = connect(c, &a, sizeof a);
    int err = 0, elen = 4;
    CHECK(r == -1 && WSAGetLastError() == 10061, "connect to a closed port -> WSAECONNREFUSED");
    getsockopt(c, 0xFFFF, 0x1008, (char *)&err, &elen);
    CHECK(err == 1, "getsockopt SO_TYPE = SOCK_STREAM");
    closesocket(c);

    /* UDP */
    SOCKET u1 = socket(2, 2, 17), u2 = socket(2, 2, 17);
    a.port = htons(5353);
    bind(u1, &a, sizeof a);
    sendto(u2, "dgram", 5, 0, &a, sizeof a);
    char buf[32];
    sockaddr_in from;
    int flen = sizeof from;
    n = recvfrom(u1, buf, sizeof buf, 0, &from, &flen);
    CHECK(n == 5 && !memcmp(buf, "dgram", 5) && from.addr == inet_addr("127.0.0.1"), "UDP sendto / recvfrom");
    closesocket(u1); closesocket(u2);

    /* names */
    addrinfo hints = { 0, 2, 1, 0, 0, 0, 0, 0 }, *res = NULL;
    CHECK(getaddrinfo("localhost", "http", &hints, &res) == 0 && res->ai_addr->addr == inet_addr("127.0.0.1") &&
          res->ai_addr->port == htons(80), "getaddrinfo(localhost, http)");
    freeaddrinfo(res);
    hostent *h = gethostbyname("10.1.2.3");
    CHECK(h && h->h_length == 4 && *(u32 *)h->h_addr_list[0] == inet_addr("10.1.2.3"), "gethostbyname(numeric)");
    CHECK(gethostbyname("no.such.name") == NULL && WSAGetLastError() == 11001, "gethostbyname without DNS -> WSAHOST_NOT_FOUND");
    CHECK(!strcmp(ws2_32_ordinal_name(115), "WSAStartup") && !strcmp(ws2_32_ordinal_name(23), "socket"), "ordinal table");

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
