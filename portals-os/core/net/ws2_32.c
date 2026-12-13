/*
 * ws2_32.c - Winsock 2 (ws2_32.dll) for Windows programs: USER-MODE code.
 *
 * Belongs in the user library portals.dll (ring 3; build.sh links every .c
 * under core/win32/NAME/user into it, so core/win32/ws2_32/user/ws2_32.c is a
 * one-line #include of this file). Every socket operation
 * is a system call into the kernel's sockets (sock_sys.h / sock_sys.c);
 * this file only translates Winsock types and errors. IPv4 only: AF_INET6
 * gives WSAEAFNOSUPPORT.
 *   - SOCKET = kernel socket number + 0x100 (never 0, never INVALID_SOCKET).
 *   - Errors go to the thread's last error (TEB LastErrorValue, gs:[0x68]),
 *     which WSAGetLastError and GetLastError both read, as on Windows.
 *   - getaddrinfo/gethostbyname results live in a small static pool (no
 *     heap needed): 16 addrinfo at a time, one hostent per process.
 * Built with -DWS2_HOST (tests/net/test_ws2.c), system calls are direct
 * calls into sock_sys.c and the last error is a plain variable.
 */
#include "sock_sys.h"

#ifdef WS2_HOST
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long s64;
typedef struct { const char *name; void *addr; } export_t;
#else
#include "../src/user/user.h"                             /* export_t, USER_DLL, teb() */
#endif
typedef u64 SOCKET;
#define WSAAPI __attribute__((ms_abi))
#define NULL_ ((void *)0)

#define INVALID_SOCKET (~(SOCKET)0)
#define SOCKET_ERROR   (-1)
#define SOCK_BASE      0x100
#define SOCK_COUNT     64
#define AF_INET        2
#define FIONBIO        0x8004667Eu
#define FIONREAD       0x4004667Fu
#define SOL_SOCKET     0xFFFF
#define SO_SNDTIMEO    0x1005
#define SO_RCVTIMEO    0x1006
#define SO_ERROR       0x1007
#define SO_TYPE        0x1008
#define AI_PASSIVE     1

/* Winsock error codes */
#define WSAEFAULT          10014
#define WSAEINVAL          10022
#define WSAEWOULDBLOCK     10035
#define WSAEALREADY        10037
#define WSAENOTSOCK        10038
#define WSAEMSGSIZE        10040
#define WSAEAFNOSUPPORT    10047
#define WSAEADDRINUSE      10048
#define WSAENETUNREACH     10051
#define WSAECONNRESET      10054
#define WSAENOBUFS         10055
#define WSAEISCONN         10056
#define WSAENOTCONN        10057
#define WSAETIMEDOUT       10060
#define WSAECONNREFUSED    10061
#define WSAEHOSTUNREACH    10065
#define WSATYPE_NOT_FOUND  10109
#define WSAHOST_NOT_FOUND  11001
#define WSATRY_AGAIN       11002

typedef struct { u16 family; u16 port; u32 addr; u8 zero[8]; } sockaddr_in;   /* network byte order */
typedef struct { u32 fd_count; u32 pad; SOCKET fd_array[64]; } fd_set;        /* Win64 layout */
typedef struct { int tv_sec, tv_usec; } timeval;                               /* long = 32 bits on Windows */
typedef struct {
    u16 wVersion, wHighVersion, iMaxSockets, iMaxUdpDg;                       /* Win64 order */
    char *lpVendorInfo;
    char szDescription[257], szSystemStatus[129];
} WSADATA;
typedef struct { char *h_name; char **h_aliases; short h_addrtype, h_length; char **h_addr_list; } hostent;
typedef struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    u64 ai_addrlen;
    char *ai_canonname;                                   /* Windows order: canonname before addr */
    sockaddr_in *ai_addr;
    struct addrinfo *ai_next;
} addrinfo;

/* ---- system calls and the last error --------------------------------------- */
#ifdef WS2_HOST
static u32 last_error;
static void set_err(int e) { last_error = (u32)e; }
static int get_err(void) { return (int)last_error; }
static s64 sys(u32 nr, u64 a, u64 b, u64 c, u64 d) { return (s64)net_syscall(nr, a, b, c, d); }
#else
static void set_err(int e) { TEB_LAST_ERROR(teb()) = (u32)e; }
static int get_err(void) { return (int)TEB_LAST_ERROR(teb()); }
static s64 sys(u32 nr, u64 a, u64 b, u64 c, u64 d)
{
    register u64 r10 __asm__("r10") = a, rdx __asm__("rdx") = b, r8 __asm__("r8") = c, r9 __asm__("r9") = d;
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"((u64)(NET_SYS_BASE + nr)) : "rcx", "r11", "memory");
    return (s64)ret;
}
#endif

static int wsa_error(s64 err)                            /* negative errno -> WSAE* */
{
    switch (-err) {
    case 11: case 115: return WSAEWOULDBLOCK;            /* EAGAIN, EINPROGRESS (Winsock says WOULDBLOCK) */
    case 114: return WSAEALREADY;
    case 90:  return WSAEMSGSIZE;
    case 98:  return WSAEADDRINUSE;
    case 101: return WSAENETUNREACH;
    case 104: return WSAECONNRESET;
    case 12:  return WSAENOBUFS;
    case 106: return WSAEISCONN;
    case 107: return WSAENOTCONN;
    case 110: return WSAETIMEDOUT;
    case 111: return WSAECONNREFUSED;
    case 113: return WSAEHOSTUNREACH;
    default:  return WSAEINVAL;
    }
}

static int fail(s64 r) { set_err(wsa_error(r)); return SOCKET_ERROR; }
static u16 swap16(u16 v) { return (u16)(v << 8 | v >> 8); }
static u32 swap32(u32 v) { return v >> 24 | (v >> 8 & 0xFF00) | (v << 8 & 0xFF0000) | v << 24; }
static s64 sd(SOCKET s) { return (s >= SOCK_BASE && s < SOCK_BASE + SOCK_COUNT) ? (s64)(s - SOCK_BASE) : -1; }
#define GET_SD(s) s64 k_ = sd(s); if (k_ < 0) { set_err(WSAENOTSOCK); return SOCKET_ERROR; }

static int read_addr(const void *name, int len, u64 *addr)
{
    const sockaddr_in *a = name;
    if (!a || len < (int)sizeof *a) { set_err(WSAEFAULT); return -1; }
    if (a->family != AF_INET) { set_err(WSAEAFNOSUPPORT); return -1; }
    *addr = (u64)swap32(a->addr) << 16 | swap16(a->port);
    return 0;
}

static void write_addr(void *name, int *len, u64 addr)
{
    if (!name || !len || *len < (int)sizeof(sockaddr_in)) return;
    sockaddr_in *a = name;
    for (int i = 0; i < 8; i++) a->zero[i] = 0;
    a->family = AF_INET; a->port = swap16((u16)addr); a->addr = swap32((u32)(addr >> 16));
    *len = sizeof *a;
}

static void copy_str(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }

static int parse_ip(const char *s, u32 *ip)              /* dotted quad, host byte order */
{
    u32 v = 0;
    for (int part = 0; part < 4; part++) {
        u32 n = 0; int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 4) { n = n * 10 + (u32)(*s++ - '0'); digits++; }
        if (!digits || n > 255 || (part < 3 && *s++ != '.')) return 0;
        v = v << 8 | n;
    }
    if (*s) return 0;
    *ip = v;
    return 1;
}

/* ---- startup and errors --------------------------------------------------------- */
static int WSAAPI WSAStartup(u16 ver, WSADATA *d)
{
    if (!d) return WSAEFAULT;
    char *p = (char *)d;
    for (unsigned i = 0; i < sizeof *d; i++) p[i] = 0;
    d->wVersion = ver < 0x0202 ? ver : 0x0202;
    d->wHighVersion = 0x0202;
    d->iMaxSockets = SOCK_COUNT;
    d->iMaxUdpDg = 1472;
    copy_str(d->szDescription, "Portals Core Winsock 2.2 (IPv4)", 257);
    copy_str(d->szSystemStatus, "Running", 129);
    return 0;
}
static int WSAAPI WSACleanup(void) { return 0; }
static int WSAAPI WSAGetLastError(void) { return get_err(); }
static void WSAAPI WSASetLastError(int e) { set_err(e); }

/* ---- sockets ------------------------------------------------------------------- */
static SOCKET WSAAPI ws_socket(int af, int type, int proto)
{
    (void)proto;
    if (af != AF_INET) { set_err(WSAEAFNOSUPPORT); return INVALID_SOCKET; }
    s64 r = sys(NET_SYS_SOCKET, (u64)type, 0, 0, 0);
    if (r < 0) { fail(r); return INVALID_SOCKET; }
    return (SOCKET)r + SOCK_BASE;
}

static int WSAAPI ws_closesocket(SOCKET s) { GET_SD(s); s64 r = sys(NET_SYS_CLOSE, (u64)k_, 0, 0, 0); return r < 0 ? fail(r) : 0; }

static int WSAAPI ws_bind(SOCKET s, const void *name, int len)
{
    GET_SD(s);
    u64 a;
    if (read_addr(name, len, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_BIND, (u64)k_, a, 0, 0);
    return r < 0 ? fail(r) : 0;
}

static int WSAAPI ws_listen(SOCKET s, int backlog) { GET_SD(s); s64 r = sys(NET_SYS_LISTEN, (u64)k_, (u64)backlog, 0, 0); return r < 0 ? fail(r) : 0; }

static SOCKET WSAAPI ws_accept(SOCKET s, void *addr, int *len)
{
    s64 k = sd(s);
    if (k < 0) { set_err(WSAENOTSOCK); return INVALID_SOCKET; }
    u64 a = 0;
    s64 r = sys(NET_SYS_ACCEPT, (u64)k, (u64)&a, 0, 0);
    if (r < 0) { fail(r); return INVALID_SOCKET; }
    write_addr(addr, len, a);
    return (SOCKET)r + SOCK_BASE;
}

static int WSAAPI ws_connect(SOCKET s, const void *name, int len)
{
    GET_SD(s);
    u64 a;
    if (read_addr(name, len, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_CONNECT, (u64)k_, a, 0, 0);
    return r < 0 ? fail(r) : 0;
}

static int WSAAPI ws_send(SOCKET s, const char *buf, int len, int flags)
{
    (void)flags;
    GET_SD(s);
    s64 r = sys(NET_SYS_SENDTO, (u64)k_, (u64)buf, (u64)(len < 0 ? 0 : len), 0);
    return r < 0 ? fail(r) : (int)r;
}

static int WSAAPI ws_recv(SOCKET s, char *buf, int len, int flags)
{
    (void)flags;                                          /* MSG_PEEK / MSG_WAITALL: not yet */
    GET_SD(s);
    s64 r = sys(NET_SYS_RECVFROM, (u64)k_, (u64)buf, (u64)(len < 0 ? 0 : len), 0);
    return r < 0 ? fail(r) : (int)r;
}

static int WSAAPI ws_sendto(SOCKET s, const char *buf, int len, int flags, const void *to, int tolen)
{
    (void)flags;
    GET_SD(s);
    u64 a = 0;
    if (to && read_addr(to, tolen, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_SENDTO, (u64)k_, (u64)buf, (u64)(len < 0 ? 0 : len), a);
    return r < 0 ? fail(r) : (int)r;
}

static int WSAAPI ws_recvfrom(SOCKET s, char *buf, int len, int flags, void *from, int *fromlen)
{
    (void)flags;
    GET_SD(s);
    u64 a = 0;
    s64 r = sys(NET_SYS_RECVFROM, (u64)k_, (u64)buf, (u64)(len < 0 ? 0 : len), (u64)&a);
    if (r < 0) return fail(r);
    write_addr(from, fromlen, a);
    return (int)r;
}

static int WSAAPI ws_shutdown(SOCKET s, int how) { GET_SD(s); s64 r = sys(NET_SYS_SHUTDOWN, (u64)k_, (u64)how, 0, 0); return r < 0 ? fail(r) : 0; }

static int WSAAPI ws_ioctlsocket(SOCKET s, int cmd, u32 *arg)
{
    GET_SD(s);
    if (!arg) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    if ((u32)cmd == FIONBIO) { s64 r = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_NONBLOCK, *arg != 0, 0); return r < 0 ? fail(r) : 0; }
    if ((u32)cmd == FIONREAD) { s64 r = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_NREAD, 0, 0); if (r < 0) return fail(r); *arg = (u32)r; return 0; }
    set_err(WSAEINVAL);
    return SOCKET_ERROR;
}

static int WSAAPI ws_setsockopt(SOCKET s, int level, int opt, const char *val, int len)
{
    GET_SD(s);
    if (level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO) && val && len >= 4)
        sys(NET_SYS_OPTION, (u64)k_, opt == SO_RCVTIMEO ? NET_OPT_RCVTIMEO : NET_OPT_SNDTIMEO, *(const u32 *)val, 0);
    return 0;                                             /* SO_REUSEADDR, TCP_NODELAY, buffers...: accepted */
}

static int WSAAPI ws_getsockopt(SOCKET s, int level, int opt, char *val, int *len)
{
    GET_SD(s);
    if (!val || !len || *len < 4) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    int v = 0;
    if (level == SOL_SOCKET && opt == SO_ERROR) { s64 e = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_ERROR, 0, 0); v = e > 0 ? wsa_error(-e) : 0; }
    else if (level == SOL_SOCKET && opt == SO_TYPE) v = (int)sys(NET_SYS_OPTION, (u64)k_, NET_OPT_TYPE, 0, 0);
    *(int *)val = v;
    *len = 4;
    return 0;
}

static int getname(SOCKET s, int peer, void *name, int *len)
{
    GET_SD(s);
    u64 a;
    s64 r = sys(NET_SYS_GETNAME, (u64)k_, (u64)peer, (u64)&a, 0);
    if (r < 0) return fail(r);
    write_addr(name, len, a);
    return 0;
}
static int WSAAPI ws_getsockname(SOCKET s, void *name, int *len) { return getname(s, 0, name, len); }
static int WSAAPI ws_getpeername(SOCKET s, void *name, int *len) { return getname(s, 1, name, len); }

/* select: read / write / except sets, up to 64 sockets in all */
static int WSAAPI ws_select(int nfds, fd_set *rd, fd_set *wr, fd_set *ex, const timeval *tv)
{
    (void)nfds;
    u32 arr[2 * SOCK_COUNT];
    int n = 0;
    fd_set *sets[3] = { rd, wr, ex };
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        for (u32 i = 0; i < sets[k]->fd_count && i < 64; i++) {
            s64 s = sd(sets[k]->fd_array[i]);
            if (s < 0) { set_err(WSAENOTSOCK); return SOCKET_ERROR; }
            int j = 0;
            while (j < n && arr[2 * j] != (u32)s) j++;
            if (j == n) { if (n == SOCK_COUNT) break; arr[2 * n] = (u32)s; arr[2 * n + 1] = 0; n++; }
            arr[2 * j + 1] |= 1u << k;                        /* 1 read, 2 write, 4 except: as sock.h */
        }
    }
    s64 timeout = tv ? (s64)tv->tv_sec * 1000 + tv->tv_usec / 1000 : -1;
    s64 r = sys(NET_SYS_POLL, (u64)arr, (u64)n, (u64)timeout, 0);
    if (r < 0) return fail(r);
    int total = 0;
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        u32 out = 0;
        for (u32 i = 0; i < sets[k]->fd_count; i++)
            for (int j = 0; j < n; j++)
                if (arr[2 * j] == (u32)sd(sets[k]->fd_array[i]) && (arr[2 * j + 1] & (1u << k))) {
                    sets[k]->fd_array[out++] = sets[k]->fd_array[i];
                    break;
                }
        sets[k]->fd_count = out;
        total += (int)out;
    }
    return total;
}

static int WSAAPI ws_fdisset(SOCKET s, fd_set *set)
{
    for (u32 i = 0; set && i < set->fd_count; i++) if (set->fd_array[i] == s) return 1;
    return 0;
}

/* ---- byte order, addresses, names ------------------------------------------------- */
static u16 WSAAPI ws_htons(u16 v) { return swap16(v); }
static u32 WSAAPI ws_htonl(u32 v) { return swap32(v); }
static u32 WSAAPI ws_inet_addr(const char *s) { u32 ip; return s && parse_ip(s, &ip) ? swap32(ip) : 0xFFFFFFFF; }

static char *ip_text(u32 ip, char *b)                     /* host order -> "a.b.c.d" */
{
    char *p = b;
    for (int i = 3; i >= 0; i--) {
        u32 v = (ip >> (8 * i)) & 255;
        if (v >= 100) *p++ = (char)('0' + v / 100);
        if (v >= 10) *p++ = (char)('0' + v / 10 % 10);
        *p++ = (char)('0' + v % 10);
        if (i) *p++ = '.';
    }
    *p = 0;
    return b;
}
static char *WSAAPI ws_inet_ntoa(u32 a) { static char b[16]; return ip_text(swap32(a), b); }

static int WSAAPI ws_inet_pton(int af, const char *s, void *dst)
{
    u32 ip;
    if (af != AF_INET) { set_err(WSAEAFNOSUPPORT); return -1; }
    if (!parse_ip(s, &ip)) return 0;
    *(u32 *)dst = swap32(ip);
    return 1;
}

static const char *WSAAPI ws_inet_ntop(int af, const void *src, char *dst, u64 size)
{
    if (af != AF_INET || size < 16) { set_err(WSAEINVAL); return NULL_; }
    return ip_text(swap32(*(const u32 *)src), dst);
}

static int WSAAPI ws_gethostname(char *name, int len)
{
    if (!name || len < 8) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    copy_str(name, "portals", len);
    return 0;
}

static int lookup(const char *name, u32 *ip)
{
    if (parse_ip(name, ip)) return 0;
    s64 r = sys(NET_SYS_RESOLVE, (u64)name, (u64)ip, 0, 0);
    if (r == 0) return 0;
    int e = r == -110 ? WSATRY_AGAIN : WSAHOST_NOT_FOUND;
    set_err(e);
    return e;
}

static hostent *WSAAPI ws_gethostbyname(const char *name)
{
    static hostent h;
    static char hname[256], *aliases[1], *addrs[2];
    static u32 addr;
    u32 ip;
    if (!name || lookup(name, &ip)) return NULL_;
    copy_str(hname, name, sizeof hname);
    addr = swap32(ip);
    addrs[0] = (char *)&addr; addrs[1] = NULL_; aliases[0] = NULL_;
    h.h_name = hname; h.h_aliases = aliases; h.h_addrtype = AF_INET; h.h_length = 4; h.h_addr_list = addrs;
    return &h;
}

static struct { addrinfo ai; sockaddr_in sa; int used; } ai_pool[16];

static int WSAAPI ws_getaddrinfo(const char *node, const char *service, const addrinfo *hints, addrinfo **res)
{
    if (!res) return WSAEINVAL;
    if (hints && hints->ai_family != 0 && hints->ai_family != AF_INET) return WSAEAFNOSUPPORT;
    u32 ip = 0;
    if (node) { int e = lookup(node, &ip); if (e) return e; }
    else ip = (hints && (hints->ai_flags & AI_PASSIVE)) ? 0 : 0x7F000001;
    u32 port = 0;
    if (service) {
        const char *p = service;
        while (*p >= '0' && *p <= '9') port = port * 10 + (u32)(*p++ - '0');
        if (*p || p == service) {                         /* a few service names */
            static const char *const names[] = { "http", "https", "domain", "ftp", "smtp" };
            static const u32 ports[] = { 80, 443, 53, 21, 25 };
            port = 0;
            for (int i = 0; i < 5 && !port; i++) {
                const char *a = names[i], *b = service;
                while (*a && *a == *b) a++, b++;
                if (!*a && !*b) port = ports[i];
            }
            if (!port) return WSATYPE_NOT_FOUND;
        }
    }
    int i = 0;
    while (i < 16 && ai_pool[i].used) i++;
    if (i == 16) return WSAENOBUFS;
    ai_pool[i].used = 1;
    addrinfo *ai = &ai_pool[i].ai;
    sockaddr_in *sa = &ai_pool[i].sa;
    ai->ai_flags = 0; ai->ai_family = AF_INET;
    ai->ai_socktype = hints && hints->ai_socktype ? hints->ai_socktype : 1;
    ai->ai_protocol = hints ? hints->ai_protocol : 0;
    ai->ai_addrlen = sizeof *sa; ai->ai_canonname = NULL_; ai->ai_addr = sa; ai->ai_next = NULL_;
    for (int k = 0; k < 8; k++) sa->zero[k] = 0;
    sa->family = AF_INET; sa->port = swap16((u16)port); sa->addr = swap32(ip);
    *res = ai;
    return 0;
}

static void WSAAPI ws_freeaddrinfo(addrinfo *ai)
{
    for (; ai; ai = ai->ai_next)
        for (int i = 0; i < 16; i++) if (&ai_pool[i].ai == ai) ai_pool[i].used = 0;
}

/* ---- exports (same layout as the kernel's export_t: name, address) ------------ */
const export_t ws2_32_exports[] = {
    { "WSACleanup", (void *)WSACleanup }, { "WSAGetLastError", (void *)WSAGetLastError },
    { "WSASetLastError", (void *)WSASetLastError }, { "WSAStartup", (void *)WSAStartup },
    { "__WSAFDIsSet", (void *)ws_fdisset }, { "accept", (void *)ws_accept }, { "bind", (void *)ws_bind },
    { "closesocket", (void *)ws_closesocket }, { "connect", (void *)ws_connect },
    { "freeaddrinfo", (void *)ws_freeaddrinfo }, { "getaddrinfo", (void *)ws_getaddrinfo },
    { "gethostbyname", (void *)ws_gethostbyname }, { "gethostname", (void *)ws_gethostname },
    { "getpeername", (void *)ws_getpeername }, { "getsockname", (void *)ws_getsockname },
    { "getsockopt", (void *)ws_getsockopt }, { "htonl", (void *)ws_htonl }, { "htons", (void *)ws_htons },
    { "inet_addr", (void *)ws_inet_addr }, { "inet_ntoa", (void *)ws_inet_ntoa },
    { "inet_ntop", (void *)ws_inet_ntop }, { "inet_pton", (void *)ws_inet_pton },
    { "ioctlsocket", (void *)ws_ioctlsocket }, { "listen", (void *)ws_listen },
    { "ntohl", (void *)ws_htonl }, { "ntohs", (void *)ws_htons }, { "recv", (void *)ws_recv },
    { "recvfrom", (void *)ws_recvfrom }, { "select", (void *)ws_select }, { "send", (void *)ws_send },
    { "sendto", (void *)ws_sendto }, { "setsockopt", (void *)ws_setsockopt },
    { "shutdown", (void *)ws_shutdown }, { "socket", (void *)ws_socket },
    { NULL_, NULL_ }
};

/* Programs linked with Microsoft's ws2_32.lib import the classic names by ordinal. */
static const struct { u16 ordinal; const char *name; } ordinals[] = {
    { 1, "accept" }, { 2, "bind" }, { 3, "closesocket" }, { 4, "connect" }, { 5, "getpeername" },
    { 6, "getsockname" }, { 7, "getsockopt" }, { 8, "htonl" }, { 9, "htons" }, { 10, "ioctlsocket" },
    { 11, "inet_addr" }, { 12, "inet_ntoa" }, { 13, "listen" }, { 14, "ntohl" }, { 15, "ntohs" },
    { 16, "recv" }, { 17, "recvfrom" }, { 18, "select" }, { 19, "send" }, { 20, "sendto" },
    { 21, "setsockopt" }, { 22, "shutdown" }, { 23, "socket" }, { 52, "gethostbyname" },
    { 57, "gethostname" }, { 111, "WSAGetLastError" }, { 112, "WSASetLastError" },
    { 115, "WSAStartup" }, { 116, "WSACleanup" }, { 151, "__WSAFDIsSet" }, { 0, NULL_ }
};

const char *ws2_32_ordinal_name(u16 ordinal)
{
    for (int i = 0; ordinals[i].name; i++) if (ordinals[i].ordinal == ordinal) return ordinals[i].name;
    return NULL_;
}

#ifndef WS2_HOST
USER_DLL(ws2_32, "ws2_32.dll", ws2_32_exports);
USER_DLL(wsock32, "wsock32.dll", ws2_32_exports);          /* the old name; same functions */
#endif
