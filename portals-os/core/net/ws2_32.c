/*
 * ws2_32.c - Winsock 2 (ws2_32.dll) for Windows programs: USER-MODE code.
 *
 * Belongs in the user library portals.dll (ring 3; build.sh links every .c
 * under core/win32/NAME/user into it, so core/win32/ws2_32/user/ws2_32.c is a
 * one-line #include of this file). Every socket operation
 * is a system call into the kernel's sockets (sock_sys.h / sock_sys.c);
 * this file only translates Winsock types and errors.
 *   - AF_INET and AF_INET6 (sockaddr_in6, IPV6_V6ONLY on by default as on
 *     Windows; off: v4-mapped addresses reach IPv4 peers).
 *   - SOCKET = a handle (sockobj.h), as on Windows; overlapped calls and
 *     WSA events are in win32/ws2_32/user/ws2ext.c.
 *   - Errors go to the thread's last error (TEB LastErrorValue, gs:[0x68]),
 *     which WSAGetLastError and GetLastError both read, as on Windows.
 *   - getaddrinfo (AF_UNSPEC / AF_INET / AF_INET6, A + AAAA, RFC 6724
 *     order from the kernel; AI_PASSIVE, AI_NUMERICHOST, AI_NUMERICSERV,
 *     AI_V4MAPPED, AI_ALL, AI_CANONNAME), GetAddrInfoW, getnameinfo
 *     (numeric: there is no reverse DNS yet), inet_pton/inet_ntop and
 *     InetPton/InetNtop A/W, WSAAddressToString / WSAStringToAddress A/W.
 *     Results live in a small static pool (no heap needed): 16 addrinfo
 *     at a time, one hostent per process.
 * Built with -DWS2_HOST (tests/net/test_ws2.c), system calls are direct
 * calls into sock_sys.c and the last error is a plain variable.
 */
#include "sock_sys.h"

#ifdef WS2_HOST
#include <stddef.h>
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long s64;
typedef struct { const char *name; void *addr; } export_t;
typedef unsigned long long uptr;
#define PAD64(n) u32 n;
#define KA(x) ((u64)(x))
#define WSAAPI __attribute__((ms_abi))
#else
#define WS2_ORDINALS_IMPL
#include "../src/user/user.h"                             /* export_t, USER_DLL, teb() */
#define WSAAPI WINAPI
#endif
typedef uptr SOCKET;
typedef unsigned short wchar;
#define NULL_ ((void *)0)

#define INVALID_SOCKET (~(SOCKET)0)
#define SOCKET_ERROR   (-1)
#define SOCK_BASE      0x100
#define SOCK_COUNT     256
#define AF_UNSPEC      0
#define AF_INET        2
#define AF_INET6       23
#define FIONBIO        0x8004667Eu
#define FIONREAD       0x4004667Fu
#define SOL_SOCKET     0xFFFF
#define SO_SNDTIMEO    0x1005
#define SO_RCVTIMEO    0x1006
#define SO_ERROR       0x1007
#define SO_TYPE        0x1008
#define IPPROTO_IPV6   41
#define IPV6_V6ONLY    27
#define AI_PASSIVE     0x01
#define AI_CANONNAME   0x02
#define AI_NUMERICHOST 0x04
#define AI_NUMERICSERV 0x08
#define AI_ALL         0x0100
#define AI_ADDRCONFIG  0x0400
#define AI_V4MAPPED    0x0800
#define NI_NOFQDN      0x01
#define NI_NUMERICHOST 0x02
#define NI_NAMEREQD    0x04
#define NI_NUMERICSERV 0x08

/* Winsock error codes */
#define WSAEFAULT          10014
#define WSAEINVAL          10022
#define WSAEWOULDBLOCK     10035
#define WSAEALREADY        10037
#define WSAENOTSOCK        10038
#define WSAEMSGSIZE        10040
#define WSAENOPROTOOPT     10042
#define WSAESOCKTNOSUPPORT 10044
#define WSAEAFNOSUPPORT    10047
#define WSAEADDRINUSE      10048
#define WSAEADDRNOTAVAIL   10049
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
#define WSANO_DATA         11004

typedef struct { u16 family; u16 port; u32 addr; u8 zero[8]; } sockaddr_in;                    /* network byte order */
typedef struct { u16 family; u16 port; u32 flowinfo; u8 addr[16]; u32 scope_id; } sockaddr_in6; /* 28 bytes */
typedef struct { u32 fd_count; PAD64(pad) SOCKET fd_array[64]; } fd_set;
typedef struct { int tv_sec, tv_usec; } timeval;                               /* long = 32 bits on Windows */
typedef struct {
#ifdef __i386__
    u16 wVersion, wHighVersion;
    char szDescription[257], szSystemStatus[129];
    u16 iMaxSockets, iMaxUdpDg;
    char *lpVendorInfo;
#else
    u16 wVersion, wHighVersion, iMaxSockets, iMaxUdpDg;                       /* Win64 order */
    char *lpVendorInfo;
    char szDescription[257], szSystemStatus[129];
#endif
} WSADATA;
typedef struct { char *h_name; char **h_aliases; short h_addrtype, h_length; char **h_addr_list; } hostent;
typedef struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    char *ai_canonname;                                   /* Windows order: canonname before addr */
    void *ai_addr;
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
#ifdef __i386__
/* (addresses come as 32-bit numbers here: the kernel's copies take them as they are) */
static s64 sys(u32 nr, u64 a, u64 b, u64 c, u64 d) { return (s64)kcall(NET_SYS_BASE + nr, (const u64[6]){ a, b, c, d, 0, 0 }); }
#else
static s64 sys(u32 nr, u64 a, u64 b, u64 c, u64 d)
{
    register u64 r10 __asm__("r10") = a, rdx __asm__("rdx") = b, r8 __asm__("r8") = c, r9 __asm__("r9") = d;
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"((u64)(NET_SYS_BASE + nr)) : "rcx", "r11", "memory");
    return (s64)ret;
}
#endif
#endif

static int wsa_error(s64 err)                            /* negative errno -> WSAE* */
{
    switch (-err) {
    case 11: case 115: return WSAEWOULDBLOCK;            /* EAGAIN, EINPROGRESS (Winsock says WOULDBLOCK) */
    case 114: return WSAEALREADY;
    case 90:  return WSAEMSGSIZE;
    case 97:  return WSAEAFNOSUPPORT;
    case 98:  return WSAEADDRINUSE;
    case 99:  return WSAEADDRNOTAVAIL;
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
#ifdef WS2_HOST
static s64 sd(SOCKET s) { return (s >= SOCK_BASE && s < SOCK_BASE + SOCK_COUNT) ? (s64)(s - SOCK_BASE) : -1; }
#else
/* a SOCKET is a handle (sockobj.h); the kernel's calls take it as it is */
#include "sockobj.h"
USER_SYSCALL(ws2_sockobj, 0x1840);
static s64 sd(SOCKET s) { return s >= SOCK_COUNT && s < 0x80000000u && KCALL(ws2_sockobj, KA(SO_IS), s) == 1 ? (s64)s : -1; }
#endif
#define GET_SD(s) s64 k_ = sd(s); if (k_ < 0) { set_err(WSAENOTSOCK); return SOCKET_ERROR; }
static void bcopy_(void *d, const void *s, int n) { u8 *a = d; const u8 *b = s; while (n-- > 0) *a++ = *b++; }
static void bzero_(void *d, int n) { u8 *a = d; while (n-- > 0) *a++ = 0; }
static int is_v4mapped(const u8 *a) { for (int i = 0; i < 10; i++) if (a[i]) return 0; return a[10] == 0xFF && a[11] == 0xFF; }

/* sockaddr_in / sockaddr_in6 -> net_sysaddr (the kernel checks the family against the socket's) */
static int read_addr(const void *name, int len, net_sysaddr *a)
{
    const sockaddr_in *s4 = name;
    bzero_(a, sizeof *a);
    if (!name || len < (int)sizeof *s4) { set_err(WSAEFAULT); return -1; }
    a->family = s4->family;
    a->port = swap16(s4->port);
    if (s4->family == AF_INET) {
        a->addr[10] = a->addr[11] = 0xFF;
        bcopy_(a->addr + 12, &s4->addr, 4);              /* network order = the wire order */
        return 0;
    }
    if (s4->family == AF_INET6) {
        const sockaddr_in6 *s6 = name;
        if (len < 24) { set_err(WSAEFAULT); return -1; }
        bcopy_(a->addr, s6->addr, 16);
        a->scope = len >= (int)sizeof *s6 ? s6->scope_id : 0;
        return 0;
    }
    set_err(WSAEAFNOSUPPORT);
    return -1;
}

static int addr_size(const net_sysaddr *a) { return a->family == AF_INET6 ? (int)sizeof(sockaddr_in6) : (int)sizeof(sockaddr_in); }

static void fill_addr(void *name, const net_sysaddr *a)
{
    if (a->family == AF_INET6) {
        sockaddr_in6 *s6 = name;
        s6->family = AF_INET6; s6->port = swap16(a->port); s6->flowinfo = 0;
        bcopy_(s6->addr, a->addr, 16);
        s6->scope_id = a->scope;
    } else {
        sockaddr_in *s4 = name;
        s4->family = AF_INET; s4->port = swap16(a->port);
        bcopy_(&s4->addr, a->addr + 12, 4);
        bzero_(s4->zero, 8);
    }
}

static void write_addr(void *name, int *len, const net_sysaddr *a)
{
    if (!name || !len || *len < addr_size(a)) return;
    fill_addr(name, a);
    *len = addr_size(a);
}

static void copy_str(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static int str_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

/* ---- address text --------------------------------------------------------------- */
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

static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* IPv6 text (RFC 4291 2.2, an IPv4 tail allowed), up to end (or NUL) */
static int parse_ip6(const char *s, const char *end, u8 out[16])
{
    u16 g[8];
    int n = 0, gap = -1;
    if (!end) end = s + str_len(s);
    if (s + 2 <= end && s[0] == ':' && s[1] == ':') { s += 2; gap = 0; }
    else if (s < end && s[0] == ':') return 0;
    while (s < end) {
        const char *start = s;
        u32 v = 0; int digits = 0;
        while (s < end && hexval(*s) >= 0 && digits < 5) { v = v << 4 | (u32)hexval(*s++); digits++; }
        if (s < end && *s == '.') {
            char tmp[16]; int k = 0; u32 ip;
            for (const char *p = start; p < end && k < 15; p++) tmp[k++] = *p;
            tmp[k] = 0;
            if (n > 6 || !parse_ip(tmp, &ip)) return 0;
            g[n++] = (u16)(ip >> 16); g[n++] = (u16)ip;
            s = end;
            break;
        }
        if (!digits || digits > 4 || n == 8) return 0;
        g[n++] = (u16)v;
        if (s == end) break;
        if (*s++ != ':') return 0;
        if (s < end && *s == ':') { if (gap >= 0) return 0; gap = n; s++; }
        else if (s == end) return 0;
    }
    if (gap < 0 ? n != 8 : n > 7) return 0;
    int tail = gap < 0 ? 0 : n - gap;
    bzero_(out, 16);
    for (int i = 0; i < n - tail; i++) { out[2 * i] = (u8)(g[i] >> 8); out[2 * i + 1] = (u8)g[i]; }
    for (int i = 0; i < tail; i++) { int o = 16 - 2 * tail + 2 * i; out[o] = (u8)(g[n - tail + i] >> 8); out[o + 1] = (u8)g[n - tail + i]; }
    return 1;
}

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

static char *ip6_text(const u8 *a, char *b)              /* RFC 5952 */
{
    static const char hex[] = "0123456789abcdef";
    char *p = b;
    if (is_v4mapped(a)) {
        copy_str(p, "::ffff:", 8);
        ip_text((u32)a[12] << 24 | (u32)a[13] << 16 | (u32)a[14] << 8 | a[15], p + 7);
        return b;
    }
    int best = -1, bestlen = 1;
    for (int i = 0; i < 8; ) {
        if (a[2 * i] || a[2 * i + 1]) { i++; continue; }
        int j = i;
        while (j < 8 && !a[2 * j] && !a[2 * j + 1]) j++;
        if (j - i > bestlen) { best = i; bestlen = j - i; }
        i = j;
    }
    for (int i = 0; i < 8; i++) {
        if (i == best) { *p++ = ':'; if (!i) *p++ = ':'; i += bestlen - 1; continue; }
        u16 g = (u16)(a[2 * i] << 8 | a[2 * i + 1]);
        int started = 0;
        for (int s = 12; s >= 0; s -= 4) { int d = (g >> s) & 15; if (d || started || !s) { *p++ = hex[d]; started = 1; } }
        if (i < 7) *p++ = ':';
    }
    *p = 0;
    return b;
}

static char *dec_text(u32 v, char *p)                    /* appends, returns the end */
{
    char t[12]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = t[--n];
    *p = 0;
    return p;
}

/* "fe80::1%2" / "2001:db8::1" -> address + scope */
static int parse_ip6_scoped(const char *s, u8 out[16], u32 *scope)
{
    const char *pct = s;
    while (*pct && *pct != '%') pct++;
    *scope = 0;
    if (*pct) {
        u32 v = 0; const char *q = pct + 1;
        if (!*q) return 0;
        for (; *q; q++) { if (*q < '0' || *q > '9') return 0; v = v * 10 + (u32)(*q - '0'); }
        *scope = v;
    }
    return parse_ip6(s, pct, out);
}

/* ---- startup and errors --------------------------------------------------------- */
static int WSAAPI WSAStartup(u16 ver, WSADATA *d)
{
    if (!d) return WSAEFAULT;
    bzero_(d, sizeof *d);
    d->wVersion = ver < 0x0202 ? ver : 0x0202;
    d->wHighVersion = 0x0202;
    d->iMaxSockets = SOCK_COUNT;
    d->iMaxUdpDg = 1472;
    copy_str(d->szDescription, "Portals Core Winsock 2.2 (IPv4, IPv6)", 257);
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
    if (af != AF_INET && af != AF_INET6) { set_err(WSAEAFNOSUPPORT); return INVALID_SOCKET; }
    if (type != 1 && type != 2) { set_err(WSAESOCKTNOSUPPORT); return INVALID_SOCKET; }
#ifdef WS2_HOST
    s64 r = sys(NET_SYS_SOCKET, (u64)type, (u64)af, 0, 0);
    if (r < 0) { fail(r); return INVALID_SOCKET; }
    return (SOCKET)r + SOCK_BASE;
#else
    s64 r = (s64)KCALL(ws2_sockobj, KA(SO_OPEN), KA(type), KA(af));
    if (r < 0) { fail(r); return INVALID_SOCKET; }
    return (SOCKET)r;
#endif
}

static int WSAAPI ws_closesocket(SOCKET s) { GET_SD(s); s64 r = sys(NET_SYS_CLOSE, (u64)k_, 0, 0, 0); return r < 0 ? fail(r) : 0; }

/* the firewall's rules come from the registry: loaded by the first program that waits for inbound traffic */
#ifndef WS2_HOST
void fw_user_ensure_loaded(void);                         /* net/fwuser.c */
#define FW_ENSURE() fw_user_ensure_loaded()
#else
#define FW_ENSURE() ((void)0)
#endif

static int WSAAPI ws_bind(SOCKET s, const void *name, int len)
{
    GET_SD(s);
    FW_ENSURE();
    net_sysaddr a;
    if (read_addr(name, len, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_BIND_SA, (u64)k_, KA(&a), 0, 0);
    return r < 0 ? fail(r) : 0;
}

static int WSAAPI ws_listen(SOCKET s, int backlog) { GET_SD(s); FW_ENSURE(); s64 r = sys(NET_SYS_LISTEN, (u64)k_, (u64)backlog, 0, 0); return r < 0 ? fail(r) : 0; }

static SOCKET WSAAPI ws_accept(SOCKET s, void *addr, int *len)
{
    s64 k = sd(s);
    if (k < 0) { set_err(WSAENOTSOCK); return INVALID_SOCKET; }
    net_sysaddr a;
    s64 r = sys(NET_SYS_ACCEPT_SA, (u64)k, KA(&a), 0, 0);
    if (r < 0) { fail(r); return INVALID_SOCKET; }
    write_addr(addr, len, &a);
#ifdef WS2_HOST
    return (SOCKET)r + SOCK_BASE;
#else
    return (SOCKET)r;
#endif
}

static int WSAAPI ws_connect(SOCKET s, const void *name, int len)
{
    GET_SD(s);
    net_sysaddr a;
    if (read_addr(name, len, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_CONNECT_SA, (u64)k_, KA(&a), 0, 0);
    return r < 0 ? fail(r) : 0;
}

static int WSAAPI ws_send(SOCKET s, const char *buf, int len, int flags)
{
    (void)flags;
    GET_SD(s);
    s64 r = sys(NET_SYS_SENDTO, (u64)k_, KA(buf), (u64)(len < 0 ? 0 : len), 0);
    return r < 0 ? fail(r) : (int)r;
}

static int WSAAPI ws_recv(SOCKET s, char *buf, int len, int flags)
{
    GET_SD(s);
    if (len < 0) len = 0;
    if (flags & 2) {                                      /* MSG_PEEK */
        s64 r = sys(NET_SYS_RECVFROM, (u64)k_, KA(buf), (u64)len | 1ull << 62, 0);
        return r < 0 ? fail(r) : (int)r;
    }
    int done = 0;
    for (;;) {
        s64 r = sys(NET_SYS_RECVFROM, (u64)k_, KA(buf) + (u64)done, (u64)(len - done), 0);
        if (r < 0) return done ? done : fail(r);
        done += (int)r;
        if (!(flags & 8) || !r || done >= len) return done;   /* MSG_WAITALL: until the buffer is full */
    }
}

static int WSAAPI ws_sendto(SOCKET s, const char *buf, int len, int flags, const void *to, int tolen)
{
    (void)flags;
    GET_SD(s);
    net_sysaddr a;
    if (to && read_addr(to, tolen, &a)) return SOCKET_ERROR;
    s64 r = sys(NET_SYS_SENDTO_SA, (u64)k_, KA(buf), (u64)(len < 0 ? 0 : len), to ? KA(&a) : 0);
    return r < 0 ? fail(r) : (int)r;
}

static int WSAAPI ws_recvfrom(SOCKET s, char *buf, int len, int flags, void *from, int *fromlen)
{
    GET_SD(s);
    net_sysaddr a;
    bzero_(&a, sizeof a);
    s64 r = sys(NET_SYS_RECVFROM_SA, (u64)k_, KA(buf), (u64)(len < 0 ? 0 : len) | (u64)(flags >> 1 & 1) << 62, KA(&a));
    if (r < 0) return fail(r);
    if (a.family) write_addr(from, fromlen, &a);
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
    if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY) {
        if (!val || len < 4) { set_err(WSAEFAULT); return SOCKET_ERROR; }
        s64 r = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_V6ONLY, *(const u32 *)val != 0, 0);
        if (r < 0) return fail(r);
    }
    return 0;                                             /* SO_REUSEADDR, TCP_NODELAY, buffers, hop limits...: accepted */
}

static int WSAAPI ws_getsockopt(SOCKET s, int level, int opt, char *val, int *len)
{
    GET_SD(s);
    if (!val || !len || *len < 4) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    int v = 0;
    if (level == SOL_SOCKET && opt == SO_ERROR) { s64 e = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_ERROR, 0, 0); v = e > 0 ? wsa_error(-e) : 0; }
    else if (level == SOL_SOCKET && opt == SO_TYPE) v = (int)sys(NET_SYS_OPTION, (u64)k_, NET_OPT_TYPE, 0, 0);
    else if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY) {
        s64 r = sys(NET_SYS_OPTION, (u64)k_, NET_OPT_GET_V6ONLY, 0, 0);
        if (r < 0) { set_err(WSAENOPROTOOPT); return SOCKET_ERROR; }
        v = (int)r;
    }
    *(int *)val = v;
    *len = 4;
    return 0;
}

static int getname(SOCKET s, int peer, void *name, int *len)
{
    GET_SD(s);
    net_sysaddr a;
    s64 r = sys(NET_SYS_GETNAME_SA, (u64)k_, (u64)peer, KA(&a), 0);
    if (r < 0) return fail(r);
    if (!name || !len || *len < addr_size(&a)) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    write_addr(name, len, &a);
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
    fd_set *sets[3] = { rd, wr, ex };                     /* (fd_array may be longer: FD_SETSIZE is the program's) */
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        for (u32 i = 0; i < sets[k]->fd_count && i < SOCK_COUNT; i++) {
            s64 s = sd(sets[k]->fd_array[i]);
            if (s < 0) { set_err(WSAENOTSOCK); return SOCKET_ERROR; }
            int j = 0;
            while (j < n && arr[2 * j] != (u32)s) j++;
            if (j == n) { if (n == SOCK_COUNT) break; arr[2 * n] = (u32)s; arr[2 * n + 1] = 0; n++; }
            arr[2 * j + 1] |= 1u << k;                        /* 1 read, 2 write, 4 except: as sock.h */
        }
    }
    s64 timeout = tv ? (s64)tv->tv_sec * 1000 + tv->tv_usec / 1000 : -1;
    s64 r = sys(NET_SYS_POLL, KA(arr), (u64)n, (u64)timeout, 0);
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

/* ---- byte order, address text ---------------------------------------------------- */
static u16 WSAAPI ws_htons(u16 v) { return swap16(v); }
static u32 WSAAPI ws_htonl(u32 v) { return swap32(v); }
static u32 WSAAPI ws_inet_addr(const char *s) { u32 ip; return s && parse_ip(s, &ip) ? swap32(ip) : 0xFFFFFFFF; }
static char *WSAAPI ws_inet_ntoa(u32 a) { static char b[16]; return ip_text(swap32(a), b); }

static int WSAAPI ws_inet_pton(int af, const char *s, void *dst)
{
    if (!s || !dst) { set_err(WSAEFAULT); return -1; }
    if (af == AF_INET) {
        u32 ip;
        if (!parse_ip(s, &ip)) return 0;
        *(u32 *)dst = swap32(ip);
        return 1;
    }
    if (af == AF_INET6) return parse_ip6(s, NULL_, dst);
    set_err(WSAEAFNOSUPPORT);
    return -1;
}

static const char *WSAAPI ws_inet_ntop(int af, const void *src, char *dst, uptr size)
{
    char b[64];
    if (!src || !dst) { set_err(WSAEFAULT); return NULL_; }
    if (af == AF_INET) ip_text(swap32(*(const u32 *)src), b);
    else if (af == AF_INET6) ip6_text(src, b);
    else { set_err(WSAEAFNOSUPPORT); return NULL_; }
    if ((u64)str_len(b) + 1 > size) { set_err(WSAEINVAL); return NULL_; }
    copy_str(dst, b, (int)size);
    return dst;
}

static void narrow(const wchar *w, char *s, int max) { int i = 0; for (; w && w[i] && i < max - 1; i++) s[i] = w[i] < 128 ? (char)w[i] : '?'; s[i] = 0; }
static void widen(const char *s, wchar *w, int max) { int i = 0; for (; s[i] && i < max - 1; i++) w[i] = (u8)s[i]; w[i] = 0; }

static int WSAAPI ws_InetPtonW(int af, const wchar *s, void *dst)
{
    char b[80];
    if (!s) { set_err(WSAEFAULT); return -1; }
    narrow(s, b, sizeof b);
    return ws_inet_pton(af, b, dst);
}

static const wchar *WSAAPI ws_InetNtopW(int af, const void *src, wchar *dst, uptr size)
{
    char b[64];
    if (!dst) { set_err(WSAEFAULT); return NULL_; }
    if (!ws_inet_ntop(af, src, b, sizeof b)) return NULL_;
    if ((u64)str_len(b) + 1 > size) { set_err(WSAEINVAL); return NULL_; }
    widen(b, dst, (int)size);
    return dst;
}

/* "a.b.c.d:port", "[v6%scope]:port" or without the port */
static int addr_to_text(const void *sa, int salen, char *out)
{
    net_sysaddr a;
    if (read_addr(sa, salen, &a)) return -1;
    char *p = out;
    if (a.family == AF_INET) {
        ip_text((u32)a.addr[12] << 24 | (u32)a.addr[13] << 16 | (u32)a.addr[14] << 8 | a.addr[15], p);
        p += str_len(p);
    } else {
        if (a.port) *p++ = '[';
        ip6_text(a.addr, p);
        p += str_len(p);
        if (a.scope) { *p++ = '%'; p = dec_text(a.scope, p); }
        if (a.port) *p++ = ']';
    }
    if (a.port) { *p++ = ':'; p = dec_text(a.port, p); }
    *p = 0;
    return (int)(p - out);
}

static int WSAAPI ws_WSAAddressToStringA(void *sa, u32 salen, void *info, char *out, u32 *outlen)
{
    (void)info;
    char b[80];
    if (!outlen) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    int n = addr_to_text(sa, (int)salen, b);
    if (n < 0) return SOCKET_ERROR;
    if (!out || *outlen < (u32)n + 1) { *outlen = (u32)n + 1; set_err(WSAEFAULT); return SOCKET_ERROR; }
    copy_str(out, b, (int)*outlen);
    *outlen = (u32)n + 1;
    return 0;
}

static int WSAAPI ws_WSAAddressToStringW(void *sa, u32 salen, void *info, wchar *out, u32 *outlen)
{
    (void)info;
    char b[80];
    if (!outlen) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    int n = addr_to_text(sa, (int)salen, b);
    if (n < 0) return SOCKET_ERROR;
    if (!out || *outlen < (u32)n + 1) { *outlen = (u32)n + 1; set_err(WSAEFAULT); return SOCKET_ERROR; }
    widen(b, out, (int)*outlen);
    *outlen = (u32)n + 1;
    return 0;
}

static int text_to_addr(const char *s, int af, void *sa, int *salen)
{
    u32 port = 0;
    if (!sa || !salen) { set_err(WSAEFAULT); return -1; }
    if (af == AF_INET) {
        char host[20]; int i = 0;
        for (; s[i] && s[i] != ':' && i < 19; i++) host[i] = s[i];
        host[i] = 0;
        u32 ip;
        if (!parse_ip(host, &ip)) goto bad;
        if (s[i] == ':') { const char *q = s + i + 1; if (!*q) goto bad; for (; *q; q++) { if (*q < '0' || *q > '9') goto bad; port = port * 10 + (u32)(*q - '0'); } }
        if (port > 65535 || *salen < (int)sizeof(sockaddr_in)) { if (port <= 65535) { *salen = sizeof(sockaddr_in); set_err(WSAEFAULT); return -1; } goto bad; }
        sockaddr_in *s4 = sa;
        bzero_(s4, sizeof *s4);
        s4->family = AF_INET; s4->port = swap16((u16)port); s4->addr = swap32(ip);
        *salen = sizeof *s4;
        return 0;
    }
    if (af == AF_INET6) {
        char host[80]; int i = 0;
        const char *rest = s;
        if (*s == '[') {
            s++;
            for (; s[i] && s[i] != ']' && i < 79; i++) host[i] = s[i];
            if (s[i] != ']') goto bad;
            rest = s + i + 1;
            if (*rest == ':') { const char *q = rest + 1; if (!*q) goto bad; for (; *q; q++) { if (*q < '0' || *q > '9') goto bad; port = port * 10 + (u32)(*q - '0'); } }
            else if (*rest) goto bad;
        } else for (; s[i] && i < 79; i++) host[i] = s[i];
        host[i] = 0;
        u8 a[16]; u32 scope;
        if (!parse_ip6_scoped(host, a, &scope) || port > 65535) goto bad;
        if (*salen < (int)sizeof(sockaddr_in6)) { *salen = sizeof(sockaddr_in6); set_err(WSAEFAULT); return -1; }
        sockaddr_in6 *s6 = sa;
        bzero_(s6, sizeof *s6);
        s6->family = AF_INET6; s6->port = swap16((u16)port); bcopy_(s6->addr, a, 16); s6->scope_id = scope;
        *salen = sizeof *s6;
        return 0;
    }
    set_err(WSAEAFNOSUPPORT);
    return -1;
bad:
    set_err(WSAEINVAL);
    return -1;
}

static int WSAAPI ws_WSAStringToAddressA(const char *s, int af, void *info, void *sa, int *salen)
{
    (void)info;
    if (!s) { set_err(WSAEINVAL); return SOCKET_ERROR; }
    return text_to_addr(s, af, sa, salen) ? SOCKET_ERROR : 0;
}

static int WSAAPI ws_WSAStringToAddressW(const wchar *s, int af, void *info, void *sa, int *salen)
{
    (void)info;
    char b[100];
    if (!s) { set_err(WSAEINVAL); return SOCKET_ERROR; }
    narrow(s, b, sizeof b);
    return text_to_addr(b, af, sa, salen) ? SOCKET_ERROR : 0;
}

/* ---- names ----------------------------------------------------------------------- */
static int WSAAPI ws_gethostname(char *name, int len)
{
    if (!name || len < 8) { set_err(WSAEFAULT); return SOCKET_ERROR; }
    copy_str(name, "portals", len);
    return 0;
}

static int lookup(const char *name, u32 *ip)
{
    if (parse_ip(name, ip)) return 0;
    s64 r = sys(NET_SYS_RESOLVE, KA(name), KA(ip), 0, 0);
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

static const char *const svc_names[] = { "http", "https", "domain", "ftp", "smtp", "ssh", "telnet", "echo", "ntp", "pop3", "imap" };
static const u32 svc_ports[] = { 80, 443, 53, 21, 25, 22, 23, 7, 123, 110, 143 };
#define SVC_COUNT ((int)(sizeof svc_ports / sizeof svc_ports[0]))

static int streq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return !*a && !*b; }

#define POOL 16
static struct { addrinfo ai; union { sockaddr_in s4; sockaddr_in6 s6; } sa; char canon[256]; int used; } ai_pool[POOL];

static void WSAAPI ws_freeaddrinfo(addrinfo *ai)
{
    for (; ai; ai = ai->ai_next)
        for (int i = 0; i < POOL; i++) if (&ai_pool[i].ai == ai) ai_pool[i].used = 0;
}

static int WSAAPI ws_getaddrinfo(const char *node, const char *service, const addrinfo *hints, addrinfo **res)
{
    if (!res) return WSAEINVAL;
    *res = NULL_;
    int family = hints ? hints->ai_family : AF_UNSPEC, flags = hints ? hints->ai_flags : 0;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) { set_err(WSAEAFNOSUPPORT); return WSAEAFNOSUPPORT; }
    if (!node && !service) { set_err(WSAHOST_NOT_FOUND); return WSAHOST_NOT_FOUND; }
    u32 port = 0;
    if (service) {
        const char *p = service;
        while (*p >= '0' && *p <= '9') port = port * 10 + (u32)(*p++ - '0');
        if (*p || p == service) {                         /* a few service names */
            port = 0;
            if (!(flags & AI_NUMERICSERV)) for (int i = 0; i < SVC_COUNT && !port; i++) if (streq(svc_names[i], service)) port = svc_ports[i];
            if (!port) { set_err(WSATYPE_NOT_FOUND); return WSATYPE_NOT_FOUND; }
        }
    }
    u8 addrs[16][16];
    u32 scopes[16] = { 0 };
    int n = 0;
    if (!node) {                                          /* passive: any; else loopback (IPv6 first, as Windows) */
        static const u8 any6[16], lo6[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
                        any4[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF }, lo4[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 127, 0, 0, 1 };
        if (family != AF_INET) bcopy_(addrs[n++], (flags & AI_PASSIVE) ? any6 : lo6, 16);
        if (family != AF_INET6) bcopy_(addrs[n++], (flags & AI_PASSIVE) ? any4 : lo4, 16);
    } else {
        u32 ip;
        if (parse_ip(node, &ip)) {
            bzero_(addrs[0], 16); addrs[0][10] = addrs[0][11] = 0xFF;
            addrs[0][12] = (u8)(ip >> 24); addrs[0][13] = (u8)(ip >> 16); addrs[0][14] = (u8)(ip >> 8); addrs[0][15] = (u8)ip;
            n = 1;
            if (family == AF_INET6 && !(flags & AI_V4MAPPED)) n = 0;
        } else if (parse_ip6_scoped(node, addrs[0], &scopes[0])) {
            n = family == AF_INET ? 0 : 1;
        } else if (flags & AI_NUMERICHOST) {
            set_err(WSAHOST_NOT_FOUND);
            return WSAHOST_NOT_FOUND;
        } else {
            int fam = family == AF_INET ? 4 : family == AF_INET6 && !(flags & AI_V4MAPPED) ? 6 : 0;
            s64 r = sys(NET_SYS_LOOKUP, KA(node), KA(addrs), 16, (u64)fam);
            if (r < 0) {
                int e = r == -110 ? WSATRY_AGAIN : r == -101 ? WSATRY_AGAIN : WSAHOST_NOT_FOUND;
                set_err(e);
                return e;
            }
            n = (int)r;
            if (family == AF_INET6) {                     /* AI_V4MAPPED: IPv4 ones only if no IPv6 (or AI_ALL) */
                int any6 = 0;
                for (int i = 0; i < n; i++) if (!is_v4mapped(addrs[i])) any6 = 1;
                int k = 0;
                for (int i = 0; i < n; i++)
                    if (!is_v4mapped(addrs[i]) || (flags & AI_ALL) || !any6) bcopy_(addrs[k++], addrs[i], 16);
                n = k;
            }
        }
        if (!n) { set_err(WSAHOST_NOT_FOUND); return WSAHOST_NOT_FOUND; }
    }
    addrinfo *first = NULL_, **tail = &first;
    for (int i = 0; i < n; i++) {
        int k = 0;
        while (k < POOL && ai_pool[k].used) k++;
        if (k == POOL) { ws_freeaddrinfo(first); set_err(WSAENOBUFS); return WSAENOBUFS; }
        ai_pool[k].used = 1;
        addrinfo *ai = &ai_pool[k].ai;
        net_sysaddr a;
        bzero_(&a, sizeof a);
        a.family = (is_v4mapped(addrs[i]) && family != AF_INET6) ? AF_INET : AF_INET6;
        a.port = (u16)port;
        a.scope = scopes[i];
        bcopy_(a.addr, addrs[i], 16);
        bzero_(&ai_pool[k].sa, sizeof ai_pool[k].sa);
        fill_addr(&ai_pool[k].sa, &a);
        ai->ai_flags = 0;
        ai->ai_family = a.family;
        ai->ai_socktype = hints && hints->ai_socktype ? hints->ai_socktype : 1;
        ai->ai_protocol = hints ? hints->ai_protocol : 0;
        ai->ai_addrlen = (u64)addr_size(&a);
        ai->ai_addr = &ai_pool[k].sa;
        ai->ai_canonname = NULL_;
        if (!i && node && (flags & AI_CANONNAME)) { copy_str(ai_pool[k].canon, node, 256); ai->ai_canonname = ai_pool[k].canon; }
        ai->ai_next = NULL_;
        *tail = ai;
        tail = &ai->ai_next;
    }
    *res = first;
    return 0;
}

/* GetAddrInfoW: the same, with UTF-16 names (ADDRINFOW has the same layout; no canonical name). */
static int WSAAPI ws_GetAddrInfoW(const wchar *node, const wchar *service, const addrinfo *hints, addrinfo **res)
{
    char n[256], s[64];
    addrinfo h;
    if (hints) { h = *hints; h.ai_flags &= ~AI_CANONNAME; }
    if (node) narrow(node, n, sizeof n);
    if (service) narrow(service, s, sizeof s);
    return ws_getaddrinfo(node ? n : NULL_, service ? s : NULL_, hints ? &h : NULL_, res);
}

static int WSAAPI ws_getnameinfo(const void *sa, int salen, char *host, u32 hostlen, char *serv, u32 servlen, int flags)
{
    net_sysaddr a;
    if (read_addr(sa, salen, &a)) return get_err();
    if (host && hostlen) {
        char b[80], *p = b;
        if (flags & NI_NAMEREQD) { set_err(WSAHOST_NOT_FOUND); return WSAHOST_NOT_FOUND; }   /* no reverse DNS yet */
        if (a.family == AF_INET) ip_text((u32)a.addr[12] << 24 | (u32)a.addr[13] << 16 | (u32)a.addr[14] << 8 | a.addr[15], b);
        else {
            ip6_text(a.addr, b);
            p = b + str_len(b);
            if (a.scope) { *p++ = '%'; dec_text(a.scope, p); }
        }
        if ((u32)str_len(b) + 1 > hostlen) { set_err(WSAEFAULT); return WSAEFAULT; }
        copy_str(host, b, (int)hostlen);
    }
    if (serv && servlen) {
        char b[16];
        int named = 0;
        if (!(flags & NI_NUMERICSERV))
            for (int i = 0; i < SVC_COUNT && !named; i++) if (svc_ports[i] == a.port) { copy_str(b, svc_names[i], 16); named = 1; }
        if (!named) dec_text(a.port, b);
        if ((u32)str_len(b) + 1 > servlen) { set_err(WSAEFAULT); return WSAEFAULT; }
        copy_str(serv, b, (int)servlen);
    }
    return 0;
}

static const u8 in6addr_any_[16];
static const u8 in6addr_loopback_[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };

/* ---- exports (same layout as the kernel's export_t: name, address) ------------ */
const export_t ws2_32_exports[] = {
    { "FreeAddrInfoW", (void *)ws_freeaddrinfo }, { "GetAddrInfoW", (void *)ws_GetAddrInfoW },
    { "InetNtopA", (void *)ws_inet_ntop }, { "InetNtopW", (void *)ws_InetNtopW },
    { "InetPtonA", (void *)ws_inet_pton }, { "InetPtonW", (void *)ws_InetPtonW },
    { "WSAAddressToStringA", (void *)ws_WSAAddressToStringA }, { "WSAAddressToStringW", (void *)ws_WSAAddressToStringW },
    { "WSACleanup", (void *)WSACleanup }, { "WSAGetLastError", (void *)WSAGetLastError },
    { "WSASetLastError", (void *)WSASetLastError }, { "WSAStartup", (void *)WSAStartup },
    { "WSAStringToAddressA", (void *)ws_WSAStringToAddressA }, { "WSAStringToAddressW", (void *)ws_WSAStringToAddressW },
    { "__WSAFDIsSet", (void *)ws_fdisset }, { "accept", (void *)ws_accept }, { "bind", (void *)ws_bind },
    { "closesocket", (void *)ws_closesocket }, { "connect", (void *)ws_connect },
    { "freeaddrinfo", (void *)ws_freeaddrinfo }, { "getaddrinfo", (void *)ws_getaddrinfo },
    { "gethostbyname", (void *)ws_gethostbyname }, { "gethostname", (void *)ws_gethostname },
    { "getnameinfo", (void *)ws_getnameinfo },
    { "getpeername", (void *)ws_getpeername }, { "getsockname", (void *)ws_getsockname },
    { "getsockopt", (void *)ws_getsockopt }, { "htonl", (void *)ws_htonl }, { "htons", (void *)ws_htons },
    { "in6addr_any", (void *)in6addr_any_ }, { "in6addr_loopback", (void *)in6addr_loopback_ },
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
    { 51, "gethostbyaddr" }, { 53, "getprotobyname" }, { 54, "getprotobynumber" }, { 55, "getservbyname" }, { 56, "getservbyport" },
    { 57, "gethostname" }, { 101, "WSAAsyncSelect" }, { 111, "WSAGetLastError" }, { 112, "WSASetLastError" },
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
