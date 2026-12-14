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
typedef struct { u16 family; u16 port; u32 flowinfo; u8 addr[16]; u32 scope_id; } sockaddr_in6;
typedef struct { u32 fd_count; u32 pad; SOCKET fd_array[64]; } ws_fd_set;
typedef struct { int tv_sec, tv_usec; } timeval;
typedef struct addrinfo { int ai_flags, ai_family, ai_socktype, ai_protocol; u64 ai_addrlen; char *ai_canonname; sockaddr_in *ai_addr; struct addrinfo *ai_next; } addrinfo;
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
    CHECK(WSAStartup(0x0202, wsadata) == 0 && *(u16 *)wsadata == 0x0202 && !strcmp((char *)wsadata + 16, "Portals Core Winsock 2.2 (IPv4, IPv6)"),
          "WSAStartup 2.2 (Win64 WSADATA layout)");
    CHECK(htons(0x1234) == 0x3412 && inet_addr("10.0.2.15") == 0x0F02000A && !strcmp(inet_ntoa(0x0F02000A), "10.0.2.15"),
          "htons / inet_addr / inet_ntoa");
    CHECK(socket(17, 1, 0) == ~0ull && WSAGetLastError() == 10047, "AF_NETBIOS -> WSAEAFNOSUPPORT");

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

    /* ---- IPv6 ---------------------------------------------------------------------------- */
    WX(int, inet_pton, "inet_pton", int, const char *, void *);
    WX(const char *, inet_ntop, "inet_ntop", int, const void *, char *, u64);
    WX(int, InetPtonW, "InetPtonW", int, const u16 *, void *);
    WX(int, setsockopt, "setsockopt", SOCKET, int, int, const char *, int);
    WX(int, getnameinfo, "getnameinfo", const void *, int, char *, u32, char *, u32, int);
    WX(int, WSAAddressToStringA, "WSAAddressToStringA", void *, u32, void *, char *, u32 *);
    WX(int, WSAStringToAddressA, "WSAStringToAddressA", const char *, int, void *, void *, int *);
    WX(int, GetAddrInfoW, "GetAddrInfoW", const u16 *, const u16 *, const addrinfo *, addrinfo **);
    u8 a6[16];
    char txt[64];
    static const u8 db8[16] = { 0x20, 1, 0xd, 0xb8, [15] = 1 };
    CHECK(inet_pton(23, "2001:DB8::1", a6) == 1 && !memcmp(a6, db8, 16) && inet_ntop(23, a6, txt, sizeof txt) && !strcmp(txt, "2001:db8::1") &&
          inet_pton(23, "1::2::3", a6) == 0 && inet_pton(23, "::ffff:1.2.3.4", a6) == 1 && a6[15] == 4 &&
          inet_ntop(23, a6, txt, sizeof txt) && !strcmp(txt, "::ffff:1.2.3.4") && !inet_ntop(23, db8, txt, 5),
          "inet_pton / inet_ntop AF_INET6 (RFC 5952, v4-mapped, errors)");
    static const u16 wtxt[] = { 'f', 'e', '8', '0', ':', ':', '1', 0 };
    CHECK(InetPtonW(23, wtxt, a6) == 1 && a6[0] == 0xfe && a6[15] == 1, "InetPtonW");

    /* TCP over ::1: v6-only by default; a dual-stack listener takes IPv4 too */
    SOCKET l6 = socket(23, 1, 6), c6 = socket(23, 1, 6), c4 = socket(2, 1, 6);
    sockaddr_in6 sa6 = { 23, htons(8086), 0, { 0 }, 0 }, peer6;
    int v6only = -1, olen = 4;
    getsockopt(l6, 41, 27, (char *)&v6only, &olen);
    CHECK(l6 != ~0ull && v6only == 1, "AF_INET6 socket: IPV6_V6ONLY on by default (as Windows)");
    int off = 0;
    CHECK(setsockopt(l6, 41, 27, (const char *)&off, 4) == 0 && bind(l6, &sa6, sizeof sa6) == 0 && listen(l6, 4) == 0, "dual stack: IPV6_V6ONLY 0, bind [::]:8086, listen");
    sa6.addr[15] = 1;                                           /* ::1 */
    CHECK(connect(c6, &sa6, sizeof sa6) == 0, "connect [::1]:8086");
    int pl6 = sizeof peer6;
    SOCKET s6 = accept(l6, &peer6, &pl6);
    CHECK(s6 != ~0ull && pl6 == 28 && peer6.family == 23 && peer6.addr[15] == 1 && peer6.addr[0] == 0, "accept: sockaddr_in6 ::1");
    sockaddr_in a4 = { 2, htons(8086), inet_addr("127.0.0.1"), { 0 } };
    CHECK(connect(c4, &a4, sizeof a4) == 0, "an AF_INET client reaches the dual-stack listener");
    pl6 = sizeof peer6;
    SOCKET s4 = accept(l6, &peer6, &pl6);
    CHECK(s4 != ~0ull && peer6.family == 23 && peer6.addr[10] == 0xff && peer6.addr[11] == 0xff && peer6.addr[12] == 127,
          "accept: the IPv4 peer as ::ffff:127.0.0.1");
    n = send(c6, "six", 3, 0);
    char b6[8] = { 0 };
    CHECK(n == 3 && recv(s6, b6, sizeof b6, 0) == 3 && !memcmp(b6, "six", 3), "send / recv over IPv6");
    sockaddr_in6 me6;
    int ml6 = sizeof me6;
    CHECK(getsockname(c6, &me6, &ml6) == 0 && ml6 == 28 && me6.family == 23 && me6.addr[15] == 1 && me6.port != 0, "getsockname: sockaddr_in6");
    ml6 = 16;
    CHECK(getsockname(c6, &me6, &ml6) == -1 && WSAGetLastError() == 10014, "getsockname with a sockaddr_in-sized buffer: WSAEFAULT");
    closesocket(c6); closesocket(c4); closesocket(s6); closesocket(s4); closesocket(l6);
    l6 = socket(23, 1, 6);
    sa6.addr[15] = 0;
    sa6.port = htons(8087);
    bind(l6, &sa6, sizeof sa6); listen(l6, 1);
    c4 = socket(2, 1, 6);
    a4.port = htons(8087);
    CHECK(connect(c4, &a4, sizeof a4) == -1 && WSAGetLastError() == 10061, "a v6-only listener: IPv4 client refused");
    closesocket(c4); closesocket(l6);
    c6 = socket(23, 1, 6);
    sockaddr_in6 mapped = { 23, htons(80), 0, { [10] = 0xff, [11] = 0xff, [12] = 127, [15] = 1 }, 0 };
    CHECK(connect(c6, &mapped, sizeof mapped) == -1 && WSAGetLastError() == 10022, "v6-only socket: a v4-mapped address is refused");
    closesocket(c6);

    /* UDP over IPv6 */
    SOCKET u6a = socket(23, 2, 17), u6b = socket(23, 2, 17);
    sockaddr_in6 ua = { 23, htons(5354), 0, { [15] = 1 }, 0 }, from6;
    bind(u6a, &ua, sizeof ua);
    sendto(u6b, "dgram6", 6, 0, &ua, sizeof ua);
    int fl6 = sizeof from6;
    n = recvfrom(u6a, buf, sizeof buf, 0, &from6, &fl6);
    CHECK(n == 6 && !memcmp(buf, "dgram6", 6) && fl6 == 28 && from6.family == 23 && from6.addr[15] == 1, "UDP sendto / recvfrom over ::1");
    closesocket(u6a); closesocket(u6b);

    /* names */
    addrinfo h6 = { 0, 0, 1, 0, 0, 0, 0, 0 }, *r6 = NULL;
    CHECK(getaddrinfo("localhost", "80", &h6, &r6) == 0 && r6->ai_family == 23 && r6->ai_addrlen == 28 && r6->ai_next &&
          r6->ai_next->ai_family == 2, "getaddrinfo(localhost, AF_UNSPEC): ::1 first, then 127.0.0.1");
    freeaddrinfo(r6);
    CHECK(getaddrinfo("fe80::1%3", "443", &h6, &r6) == 0 && r6->ai_family == 23 && ((sockaddr_in6 *)r6->ai_addr)->scope_id == 3 &&
          ((sockaddr_in6 *)r6->ai_addr)->port == htons(443) && !r6->ai_next, "getaddrinfo: IPv6 literal with a scope id");
    freeaddrinfo(r6);
    h6.ai_family = 23; h6.ai_flags = 1;                         /* AI_PASSIVE */
    CHECK(getaddrinfo(NULL, "8080", &h6, &r6) == 0 && r6->ai_family == 23 && !((sockaddr_in6 *)r6->ai_addr)->addr[15] && !r6->ai_next,
          "getaddrinfo(NULL, AF_INET6, AI_PASSIVE): ::");
    freeaddrinfo(r6);
    h6.ai_flags = 0x800;                                        /* AI_V4MAPPED */
    CHECK(getaddrinfo("10.1.2.3", NULL, &h6, &r6) == 0 && r6->ai_family == 23 && ((sockaddr_in6 *)r6->ai_addr)->addr[11] == 0xff &&
          ((sockaddr_in6 *)r6->ai_addr)->addr[15] == 3, "getaddrinfo(AF_INET6, AI_V4MAPPED, IPv4 literal): ::ffff:10.1.2.3");
    freeaddrinfo(r6);
    h6.ai_flags = 4;                                            /* AI_NUMERICHOST */
    CHECK(getaddrinfo("example.com", NULL, &h6, &r6) == 11001, "AI_NUMERICHOST with a name: WSAHOST_NOT_FOUND");
    static const u16 wl[] = { 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0 }, w80[] = { '8', '0', 0 };
    h6.ai_flags = 0; h6.ai_family = 0;
    CHECK(GetAddrInfoW(wl, w80, &h6, &r6) == 0 && r6->ai_family == 23, "GetAddrInfoW");
    freeaddrinfo(r6);
    sockaddr_in6 ll6 = { 23, htons(80), 0, { 0xfe, 0x80, [15] = 1 }, 2 };
    char host[64], serv[16];
    CHECK(getnameinfo(&ll6, 28, host, sizeof host, serv, sizeof serv, 2) == 0 && !strcmp(host, "fe80::1%2") && !strcmp(serv, "http") &&
          getnameinfo(&ll6, 28, host, sizeof host, serv, sizeof serv, 2 | 8) == 0 && !strcmp(serv, "80") &&
          getnameinfo(&ll6, 28, host, sizeof host, NULL, 0, 4) == 11001, "getnameinfo: numeric host with scope, service names, NI_NAMEREQD");
    u32 tl = sizeof txt;
    CHECK(WSAAddressToStringA(&ll6, 28, NULL, txt, &tl) == 0 && !strcmp(txt, "[fe80::1%2]:80") && tl == 15, "WSAAddressToStringA: [fe80::1%%2]:80");
    sockaddr_in6 back;
    int bl = sizeof back;
    CHECK(WSAStringToAddressA("[2001:db8::1]:8080", 23, NULL, &back, &bl) == 0 && bl == 28 && back.port == htons(8080) && back.addr[15] == 1 &&
          WSAStringToAddressA("2001:db8::zz", 23, NULL, &back, &bl) == -1 && WSAGetLastError() == 10022,
          "WSAStringToAddressA: [v6]:port, errors");
    sockaddr_in back4;
    bl = sizeof back4;
    tl = sizeof txt;
    CHECK(WSAStringToAddressA("10.0.2.15:7", 2, NULL, &back4, &bl) == 0 && back4.port == htons(7) &&
          WSAAddressToStringA(&back4, 16, NULL, txt, &tl) == 0 && !strcmp(txt, "10.0.2.15:7"), "WSAStringToAddressA / WSAAddressToStringA for IPv4");

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
