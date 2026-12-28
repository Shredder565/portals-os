/*
 * ws2ext.c - the part of Winsock 2 that begins with WSA: overlapped sends and
 * receives, AcceptEx / ConnectEx (mswsock.dll too), WSAEventSelect, WSAPoll, the
 * protocol catalogue, service names. The plain calls are in net/ws2_32.c; the
 * kernel's half is drivers/net/sockobj.c (net/sockobj.h).
 */
#include "../../../src/user/user.h"
#include "../../../src/user/kio.h"
#include "../../../net/sockobj.h"
#include "../../../net/sock_sys.h"

typedef int BOOL;
typedef u32 DWORD;
typedef uptr SOCKET;
#define BAD (~(SOCKET)0)
USER_SYSCALL(ws_obj, 0x1840);
USER_SYSCALL(ws_cancel, 0x1F01);
static int err(int e) { TEB_LAST_ERROR(teb()) = (u32)e; return e ? -1 : 0; }
static void *base(const char *n) { return find_export(find_dll("ws2_32.dll"), n); }
#define WS(name, type) ((type)base(name))
typedef struct { u32 len; char *buf; } WSABUF;
typedef struct { uptr Internal, InternalHigh; u32 Offset, OffsetHigh; uptr hEvent; } OVL;

static int status_err(u32 st)
{
    switch (st) {
    case 0: return 0;
    case 0x103: return 996;                    /* WSA_IO_INCOMPLETE */
    case 0xC000020Du: return 10054;
    case 0xC000020Cu: case 0xC000014Bu: return 10057;
    case 0xC0000236u: return 10061;
    case 0xC00000B5u: return 10060;
    case 0xC000023Du: return 10065;
    case 0xC000023Cu: return 10051;
    case 0xC0000238u: return 10056;
    case 0xC0000141u: return 10049;
    case 0x80000005u: return 10040;
    case 0xC0000120u: return 995;              /* WSA_OPERATION_ABORTED */
    case 0xC0000005u: return 10014;
    case 0xC0000008u: case 0xC0000024u: return 10038;
    case 0xC0000017u: return 10055;
    }
    return 10022;
}
/* a completion routine: (error, bytes, overlapped, flags) */
static void WINAPI done_apc(uptr fn, uptr iosb, uptr z)
{
    (void)z;
    OVL *o = (OVL *)iosb;
    ((void (WINAPI *)(DWORD, DWORD, OVL *, DWORD))fn)((DWORD)status_err((u32)o->Internal), (DWORD)o->InternalHigh, o, 0);
}
static int issue(SOCKET s, sock_req *q, OVL *o, void *fn, u32 *n)
{
    kio_req r = { .h = s, .iosb = U(o), .ctx = U(o), .off = ~0ull, .buf = U(q), .len = sizeof *q, .op = KIO_SOCK };
    if (fn) { r.apc = U(done_apc); r.ctx = U(fn); }
    else { r.event = o->hEvent & ~1ull; if (o->hEvent & 1) r.ctx = 0; }
    o->Internal = 0x103; o->InternalHigh = 0;
    u32 st = (u32)sys_io(&r);
    if (st == 0x103) return err(997);
    if (st >> 30 == 3) { o->Internal = st; return err(status_err(st)); }
    if (n) *n = (u32)o->InternalHigh;
    return st ? err(status_err(st)) : 0;
}

static int WINAPI WSASendTo(SOCKET s, WSABUF *b, DWORD nb, DWORD *sent, DWORD fl, const void *to, int tolen, OVL *o, void *fn)
{
    if (sent) *sent = 0;
    if (o) { sock_req q = { .op = SQ_SEND, .nbufs = nb, .bufs = U(b), .name = U(to), .namelen = (u64)(u32)(to ? tolen : 0) }; return issue(s, &q, o, fn, sent); }
    typedef int (WINAPI *st_fn)(SOCKET, const char *, int, int, const void *, int);
    static st_fn f;
    if (!f) f = WS("sendto", st_fn);
    u64 tot = 0;
    for (DWORD i = 0; i < nb; i++) tot += b[i].len;
    char *m = nb == 1 ? b[0].buf : proc_alloc(tot ? tot : 1), *p = m;
    if (!m && tot) return err(10055);
    if (nb != 1) for (DWORD i = 0; i < nb; i++) { memcpy(p, b[i].buf, b[i].len); p += b[i].len; }
    int r = f(s, m, (int)tot, (int)fl, to, tolen);
    if (nb != 1) { u32 e = TEB_LAST_ERROR(teb()); proc_free(m); TEB_LAST_ERROR(teb()) = e; }
    if (r < 0) return -1;
    if (sent) *sent = (DWORD)r;
    return 0;
}
static int WINAPI WSASend(SOCKET s, WSABUF *b, DWORD nb, DWORD *sent, DWORD fl, OVL *o, void *fn) { return WSASendTo(s, b, nb, sent, fl, NULL, 0, o, fn); }
static int WINAPI WSARecvFrom(SOCKET s, WSABUF *b, DWORD nb, DWORD *got, DWORD *fl, void *from, int *fromlen, OVL *o, void *fn)
{
    if (got) *got = 0;
    if (o) { sock_req q = { .op = SQ_RECV, .nbufs = nb, .bufs = U(b), .name = U(from), .namelen = U(fromlen), .flags = U(fl) }; return issue(s, &q, o, fn, got); }
    typedef int (WINAPI *rf_fn)(SOCKET, char *, int, int, void *, int *);
    static rf_fn f;
    if (!f) f = WS("recvfrom", rf_fn);
    u64 tot = 0;
    for (DWORD i = 0; i < nb; i++) tot += b[i].len;
    char *m = nb == 1 ? b[0].buf : proc_alloc(tot ? tot : 1), *p = m;
    if (!m && tot) return err(10055);
    int r = f(s, m, (int)tot, fl ? (int)*fl : 0, from, fromlen), left = r;
    u32 e = TEB_LAST_ERROR(teb());
    if (nb != 1) { for (DWORD i = 0; i < nb && left > 0; i++) { int c = left < (int)b[i].len ? left : (int)b[i].len; memcpy(b[i].buf, p, (size_t)c); p += c; left -= c; } proc_free(m); TEB_LAST_ERROR(teb()) = e; }
    if (r < 0) return -1;
    if (got) *got = (DWORD)r;
    if (fl) *fl = 0;
    return 0;
}
static int WINAPI WSARecv(SOCKET s, WSABUF *b, DWORD nb, DWORD *got, DWORD *fl, OVL *o, void *fn) { return WSARecvFrom(s, b, nb, got, fl, NULL, NULL, o, fn); }
typedef struct { void *name; int namelen; PAD64(p) WSABUF *bufs; DWORD n; WSABUF ctl; DWORD flags; } WSAMSG;
static int WINAPI WSASendMsg(SOCKET s, WSAMSG *m, DWORD fl, DWORD *sent, OVL *o, void *fn) { return WSASendTo(s, m->bufs, m->n, sent, fl, m->name, m->namelen, o, fn); }
static int WINAPI WSARecvMsg(SOCKET s, WSAMSG *m, DWORD *got, OVL *o, void *fn) { m->ctl.len = 0; return WSARecvFrom(s, m->bufs, m->n, got, &m->flags, m->name, &m->namelen, o, fn); }
static BOOL WINAPI WSAGetOverlappedResult(SOCKET s, OVL *o, DWORD *n, BOOL wait, DWORD *fl)
{
    volatile uptr *st = &o->Internal;
    u64 h = o->hEvent & ~1ull ? o->hEvent & ~1ull : s;
    while ((u32)*st == 0x103) { if (!wait) { err(996); return 0; } if (kio_wait(1, &h, 0, 50, 0, 0) == 0xFFFFFFFF) sys_sleep(1); }
    if (n) *n = (DWORD)o->InternalHigh;
    if (fl) *fl = 0;
    int e = status_err((u32)*st);
    err(e);
    return !e;
}

/* ---- the extension functions ---- */
static BOOL WINAPI AcceptEx(SOCKET l, SOCKET a, void *out, DWORD rlen, DWORD llen, DWORD alen, DWORD *got, OVL *o)
{
    if (!o) { err(10022); return 0; }
    sock_req q = { .op = SQ_ACCEPT, .bufs = U(out), .accept = a, .rlen = rlen, .llen = llen, .alen = alen };
    return issue(l, &q, o, NULL, got) == 0;
}
static void WINAPI GetAcceptExSockaddrs(void *out, DWORD rlen, DWORD llen, DWORD alen, void **la, int *lal, void **ra, int *ral)
{
    u8 *p = (u8 *)out + rlen;
    (void)alen;
    *la = p; *lal = *(u16 *)p == 23 ? 28 : 16;
    p += llen;
    *ra = p; *ral = *(u16 *)p == 23 ? 28 : 16;
}
static BOOL WINAPI ConnectEx(SOCKET s, const void *name, int len, void *buf, DWORD n, DWORD *sent, OVL *o)
{
    if (!o) { err(10022); return 0; }
    WSABUF b = { n, buf };
    sock_req q = { .op = SQ_CONNECT, .nbufs = buf && n, .bufs = U(&b), .name = U(name), .namelen = (u64)len };
    return issue(s, &q, o, NULL, sent) == 0;
}
static BOOL WINAPI DisconnectEx(SOCKET s, OVL *o, DWORD fl, DWORD z)
{
    (void)fl; (void)z;
    WS("shutdown", int (WINAPI *)(SOCKET, int))(s, 1);
    if (o) { o->Internal = 0; o->InternalHigh = 0; }
    return 1;
}
static BOOL WINAPI TransmitFile(SOCKET s, void *f, DWORD n, DWORD per, OVL *o, void *hdr, DWORD fl)
{
    (void)per; (void)hdr; (void)fl;
    if (o) { err(10045); return 0; }           /* only the synchronous kind */
    typedef BOOL (WINAPI *rd_fn)(void *, void *, DWORD, DWORD *, void *);
    rd_fn rd = (rd_fn)find_export(find_dll("kernel32.dll"), "ReadFile");
    char *b = proc_alloc(16384);
    DWORD got, left = n ? n : 0xFFFFFFFF, w;
    BOOL ok = b != NULL;
    while (ok && left && rd(f, b, left < 16384 ? left : 16384, &got, NULL) && got) { WSABUF x = { got, b }; if (WSASend(s, &x, 1, &w, 0, NULL, NULL)) ok = 0; if (left != 0xFFFFFFFF) left -= got; }
    proc_free(b);
    return ok;
}
#define SIO_EXT 0xC8000006u
static int WINAPI WSAIoctl(SOCKET s, DWORD code, void *in, DWORD nin, void *out, DWORD nout, DWORD *got, OVL *o, void *fn)
{
    (void)fn;
    static const struct { u32 a; void *f; } ext[] = {      /* the first part of each WSAID_* */
        { 0xB5367DF1, (void *)AcceptEx }, { 0xB5367DF2, (void *)GetAcceptExSockaddrs }, { 0x25A207B9, (void *)ConnectEx },
        { 0x7FDA2E11, (void *)DisconnectEx }, { 0xB5367DF0, (void *)TransmitFile }, { 0xA441E712, (void *)WSASendMsg }, { 0xF689D7C8, (void *)WSARecvMsg } };
    if (got) *got = 0;
    DWORD n = 0;
    if (KCALL(ws_obj, KA(SO_IS), s) != 1) return err(10038);
    if (code == SIO_EXT) {
        if (!in || nin < 16 || !out || nout < sizeof(void *)) return err(10014);
        for (unsigned i = 0; i < sizeof ext / sizeof ext[0]; i++) if (*(u32 *)in == ext[i].a) { *(void **)out = ext[i].f; n = sizeof(void *); }
        if (!n) return err(10022);
    }
    else if (code == 0x48000022u || code == 0x4800001Du || code == 0x4800001Fu) { if (!out || nout < sizeof s) return err(10014); *(SOCKET *)out = s; n = sizeof s; }     /* SIO_BASE_HANDLE and the like: there is no layer above */
    else if (code == 0x8004667Eu || code == 0x4004667Fu) { if (WS("ioctlsocket", int (WINAPI *)(SOCKET, int, void *))(s, (int)code, code >> 31 ? in : out)) return -1; n = code >> 31 ? 0 : 4; }
    else if (code == 0x98000004u || code == 0x9800000Cu || code == 0x98000001u) n = 0;             /* SIO_KEEPALIVE_VALS, SIO_UDP_CONNRESET...: accepted */
    else return err(10045);
    if (got) *got = n;
    if (o) { o->Internal = 0; o->InternalHigh = n; }
    return 0;
}

/* ---- sockets ---- */
typedef struct { DWORD sf1, sf2, sf3, sf4, pf; u8 guid[16]; DWORD cat; int chain; DWORD chains[7]; int ver, af, maxsa, minsa, type, proto, maxoff, order, sec; DWORD maxmsg, res; } PINFO;
static const struct { int af, type, proto; const char *name; } cat[4] = { { 2, 1, 6, "MSAFD Tcpip [TCP/IP]" }, { 2, 2, 17, "MSAFD Tcpip [UDP/IP]" }, { 23, 1, 6, "MSAFD Tcpip [TCP/IPv6]" }, { 23, 2, 17, "MSAFD Tcpip [UDP/IPv6]" } };
static void fill_info(PINFO *p, int i)
{
    static const u8 g[16] = { 0xA0, 0x1A, 0x0F, 0xE7, 0x8B, 0xAB, 0xCF, 0x11, 0x8C, 0xA3, 0x00, 0x80, 0x5F, 0x48, 0xA1, 0x92 };
    memset(p, 0, sizeof *p);
    p->sf1 = cat[i].type == 1 ? 0x20066 : 0x20609;         /* XP1_IFS_HANDLES and what the kind can do */
    p->pf = 8;
    memcpy(p->guid, g, 16);
    p->cat = 1001 + (DWORD)i; p->chain = 1; p->ver = 2; p->af = cat[i].af; p->maxsa = p->minsa = cat[i].af == 2 ? 16 : 28;
    p->type = cat[i].type; p->proto = cat[i].proto; p->maxmsg = cat[i].type == 1 ? 0 : 65527;
}
static int enum_prot(int *want, u8 *buf, DWORD *len, int wide)
{
    DWORD each = (DWORD)sizeof(PINFO) + (wide ? 512 : 256), need = 0;
    int n = 0;
    for (int i = 0; i < 4; i++) { int ok = !want; for (int k = 0; want && want[k]; k++) if (want[k] == cat[i].proto) ok = 1; if (ok) need += each; }
    if (!len) return err(10014);
    if (!buf || *len < need) { *len = need; return err(10055); }
    for (int i = 0; i < 4; i++) {
        int ok = !want;
        for (int k = 0; want && want[k]; k++) if (want[k] == cat[i].proto) ok = 1;
        if (!ok) continue;
        fill_info((PINFO *)buf, i);
        u8 *t = buf + sizeof(PINFO);
        memset(t, 0, wide ? 512 : 256);
        for (int k = 0; cat[i].name[k]; k++) if (wide) ((wchar *)t)[k] = (u8)cat[i].name[k]; else t[k] = (u8)cat[i].name[k];
        buf += each; n++;
    }
    return n;
}
static int WINAPI WSAEnumProtocolsW(int *w, void *b, DWORD *n) { return enum_prot(w, b, n, 1); }
static int WINAPI WSAEnumProtocolsA(int *w, void *b, DWORD *n) { return enum_prot(w, b, n, 0); }
static int WINAPI WSCEnumProtocols(int *w, void *b, DWORD *n, int *e) { int r = enum_prot(w, b, n, 1); if (e) *e = (int)TEB_LAST_ERROR(teb()); return r; }
static SOCKET WINAPI WSASocketW(int af, int type, int proto, const PINFO *info, u32 g, DWORD fl)
{
    (void)g;
    if (info) {
        if (info->res) return info->res;                    /* from WSADuplicateSocket: the handle is in this process already */
        if (af == -1 || !af) af = info->af;
        if (type == -1 || !type) type = info->type;
        if (proto == -1 || !proto) proto = info->proto;
    }
    SOCKET s = WS("socket", SOCKET (WINAPI *)(int, int, int))(af, type, proto);
    if (s != BAD && !(fl & 0x80)) kio_inherit(s);           /* WSA_FLAG_NO_HANDLE_INHERIT */
    return s;
}
static int WINAPI WSADuplicateSocketW(SOCKET s, DWORD pid, PINFO *info)
{
    typedef void *(WINAPI *op_fn)(DWORD, BOOL, DWORD);
    typedef BOOL (WINAPI *dh_fn)(void *, SOCKET, void *, uptr *, DWORD, BOOL, DWORD);
    int len = 4, type = 1, sa = 0;
    u8 name[28];
    uptr h = 0;
    if (KCALL(ws_obj, KA(SO_IS), s) != 1) return err(10038);
    void *p = ((op_fn)find_export(find_dll("kernel32.dll"), "OpenProcess"))(0x40, 0, pid);
    if (!p || !((dh_fn)find_export(find_dll("kernel32.dll"), "DuplicateHandle"))((void *)~(uptr)0, s, p, &h, 0, 0, 2)) return err(10022);
    sys_close(KA(p));
    WS("getsockopt", int (WINAPI *)(SOCKET, int, int, char *, int *))(s, 0xFFFF, 0x1008, (char *)&type, &len);
    sa = sizeof name;
    memset(name, 0, sizeof name);
    WS("getsockname", int (WINAPI *)(SOCKET, void *, int *))(s, name, &sa);
    fill_info(info, (*(u16 *)name == 23 ? 2 : 0) + (type == 2));
    memset(info + 1, 0, 512);
    info->res = (DWORD)h;
    return 0;
}
static int WINAPI WSADuplicateSocketA(SOCKET s, DWORD pid, PINFO *info) { u8 b[sizeof(PINFO) + 512]; int r = WSADuplicateSocketW(s, pid, (PINFO *)b); if (!r) { *info = *(PINFO *)b; memset(info + 1, 0, 256); } return r; }
static SOCKET WINAPI WSAAccept(SOCKET s, void *a, int *l, void *cond, uptr d) { (void)cond; (void)d; return WS("accept", SOCKET (WINAPI *)(SOCKET, void *, int *))(s, a, l); }
static int WINAPI WSAConnect(SOCKET s, const void *a, int l, void *x, void *y, void *z, void *w) { (void)x; (void)y; (void)z; (void)w; return WS("connect", int (WINAPI *)(SOCKET, const void *, int))(s, a, l); }
static int WINAPI WSASendDisconnect(SOCKET s, void *b) { (void)b; return WS("shutdown", int (WINAPI *)(SOCKET, int))(s, 1); }
static int WINAPI WSARecvDisconnect(SOCKET s, void *b) { (void)b; return WS("shutdown", int (WINAPI *)(SOCKET, int))(s, 0); }

/* ---- events ---- */
static uptr WINAPI WSACreateEvent(void) { return sys_create_event(1, 0); }
static BOOL WINAPI WSACloseEvent(uptr h) { return sys_close(h) != ~0ull; }
static BOOL WINAPI WSASetEvent(uptr h) { return sys_event_op(h, 0) != ~0ull; }
static BOOL WINAPI WSAResetEvent(uptr h) { return sys_event_op(h, 1) != ~0ull; }
static DWORD WINAPI WSAWaitForMultipleEvents(DWORD n, const uptr *h, BOOL all, DWORD ms, BOOL al) { return ((DWORD (WINAPI *)(DWORD, const uptr *, BOOL, DWORD, BOOL))find_export(find_dll("kernel32.dll"), "WaitForMultipleObjectsEx"))(n, h, all, ms, al); }
static int WINAPI WSAEventSelect(SOCKET s, uptr ev, int mask) { s64 r = (s64)KCALL(ws_obj, KA(SO_EVENT), s, mask ? ev : 0ull, KA((u32)mask)); return r ? err(r == -88 ? 10038 : 10022) : 0; }
static int WINAPI WSAEnumNetworkEvents(SOCKET s, uptr ev, int *out)
{
    s64 r = (s64)KCALL(ws_obj, KA(SO_EVENTS), s, ev, U(out));
    if (r) return err(r == -88 ? 10038 : 10022);
    for (int i = 1; i < 11; i++) if (out[i]) out[i] = out[i] == 111 ? 10061 : out[i] == 104 ? 10054 : out[i] == 110 ? 10060 : out[i] == 113 ? 10065 : 10022;
    return 0;
}
typedef struct { SOCKET fd; short events, revents; } POLLFD_;
static int WINAPI WSAPoll(POLLFD_ *p, u32 n, int ms)
{
    u64 start = tick_ms();
    typedef struct { u64 h; u32 ev, st; } ah;
    static ulock_t l;
    static u64 afd;
    if (!n) return err(10022);
    if (!afd) { ulock(&l); if (!afd) { u64 h = KCALL(ws_obj, KA(SO_AFD)); if ((s64)h > 0) afd = h; } uunlock(&l); }
    for (;;) {
        int hit = 0;
        for (u32 at = 0; at < n; at += 64) {
            struct { s64 t; u32 n, x; ah h[64]; } in, out;
            u32 idx[64], k = 0;
            for (u32 i = at; i < n && i < at + 64; i++) {
                p[i].revents = 0;
                if (p[i].fd == BAD || (sptr)p[i].fd < 0) continue;
                if (KCALL(ws_obj, KA(SO_IS), p[i].fd) != 1) { p[i].revents = 4; hit++; continue; }      /* POLLNVAL */
                in.h[k].h = p[i].fd; in.h[k].st = 0;
                in.h[k].ev = 0x1F8u | (p[i].events & 0x300 ? 1 : 0) | (p[i].events & 0x10 ? 4 : 0);
                idx[k++] = i;
            }
            if (!k) continue;
            in.t = 0; in.n = k; in.x = 0;
            uptr io[2] = { 0, 0 };
            u64 e = sys_create_event(1, 0);
            sock_req q = { .op = SQ_POLL, .name = U(&in), .namelen = sizeof in, .bufs = U(&out), .outlen = sizeof out };
            kio_req r = { .h = afd, .event = e, .iosb = U(io), .off = ~0ull, .buf = U(&q), .len = sizeof q, .op = KIO_SOCK };
            out.n = 0;
            u32 st = (u32)sys_io(&r);
            if (st == 0x103) { kio_wait(1, &e, 0, 0xFFFFFFFF, 0, 0); st = (u32)io[0]; }
            sys_close(e);
            if (st) continue;                                /* STATUS_TIMEOUT: nothing yet */
            for (u32 j = 0; j < out.n; j++) for (u32 m = 0; m < k; m++) if (in.h[m].h == out.h[j].h) {
                u32 ev = out.h[j].ev;
                short v = 0;
                POLLFD_ *f = &p[idx[m]];
                if (ev & (1 | 0x80)) v |= 0x100;             /* POLLRDNORM */
                if (ev & 4) v |= 0x10;                       /* POLLWRNORM */
                v &= f->events;
                if (ev & (8 | 0x10)) v |= 2;                 /* POLLHUP */
                if (ev & (0x10 | 0x100)) v |= 1;             /* POLLERR */
                if (v && !f->revents) hit++;
                f->revents |= v;
            }
        }
        if (hit || !ms) return hit;
        if (ms > 0 && tick_ms() - start >= (u64)ms) return 0;
        sys_sleep(1);
    }
}

/* WSAAsyncSelect: a thread of ours watches the sockets' events and posts a window message for each */
static struct { SOCKET s; void *hwnd; u32 msg; u64 ev; } as[60];
static ulock_t as_lock;
static u64 as_wake;
static DWORD WINAPI as_thread(void *a)
{
    (void)a;
    typedef BOOL (WINAPI *pm_fn)(void *, u32, uptr, sptr);
    pm_fn post = (pm_fn)find_export(find_dll("user32.dll"), "PostMessageW");
    for (;;) {
        u64 h[64];
        int idx[64], n = 1;
        h[0] = as_wake;
        ulock(&as_lock);
        for (int i = 0; i < 60; i++) if (as[i].hwnd) { idx[n] = i; h[n++] = as[i].ev; }
        uunlock(&as_lock);
        u64 r = kio_wait((u64)n, h, 0, 0xFFFFFFFF, 0, 0);
        if (r == 0 || r >= (u64)n) { if (r >= (u64)n) sys_sleep(1); continue; }
        int out[11];
        ulock(&as_lock);
        SOCKET s = as[idx[r]].s;
        void *w = as[idx[r]].hwnd;
        u32 m = as[idx[r]].msg;
        uunlock(&as_lock);
        if (!w || WSAEnumNetworkEvents(s, h[r], out)) { sys_event_op(h[r], 1); continue; }
        for (int b = 0; b < 10; b++) if (out[0] >> b & 1) post(w, m, s, (s64)((u32)(1 << b) | (u32)out[1 + b] << 16));
    }
    return 0;
}
static int WINAPI WSAAsyncSelect(SOCKET s, void *hwnd, u32 msg, int mask)
{
    int k = -1, fresh = 0;
    ulock(&as_lock);
    for (int i = 0; i < 60; i++) { if (as[i].hwnd && as[i].s == s) { k = i; break; } if (!as[i].hwnd && k < 0) k = i; }
    if (mask && k >= 0) {
        if (!as[k].ev) as[k].ev = sys_create_event(0, 0);
        as[k].s = s; as[k].hwnd = hwnd; as[k].msg = msg;
        if (!as_wake) { as_wake = sys_create_event(0, 0); fresh = 1; }
    } else if (k >= 0 && as[k].s == s) as[k].hwnd = NULL;
    u64 ev = k >= 0 ? as[k].ev : 0;
    uunlock(&as_lock);
    if (mask && k < 0) return err(10055);
    int r = WSAEventSelect(s, ev, mask);
    if (r && mask) { u32 e = TEB_LAST_ERROR(teb()); ulock(&as_lock); as[k].hwnd = NULL; uunlock(&as_lock); TEB_LAST_ERROR(teb()) = e; return r; }
    if (fresh) { u32 tid; sys_close(sys_create_thread(KA(as_thread), 0, 0, 0, &tid)); } else if (as_wake) sys_event_op(as_wake, 0);
    return r;
}

/* ---- names ---- */
#ifdef __i386__
typedef struct { char *name; char **aliases; short port; char *proto; } SERVENT;
#else
typedef struct { char *name; char **aliases; char *proto; short port; } SERVENT;           /* Win64: proto before port */
#endif
typedef struct { char *name; char **aliases; short proto; } PROTOENT;
static const struct { const char *n; u16 port; } svc[] = { { "echo", 7 }, { "ftp", 21 }, { "ssh", 22 }, { "telnet", 23 }, { "smtp", 25 }, { "domain", 53 }, { "http", 80 }, { "pop3", 110 }, { "ntp", 123 }, { "imap", 143 }, { "https", 443 }, { "imaps", 993 }, { "pop3s", 995 } };
static char *no_alias[1];
static SERVENT *serv(int i, const char *proto)
{
    static SERVENT e;
    static char pr[8];
    fmt_snprintf(pr, sizeof pr, "%s", proto ? proto : "tcp");
    e.name = (char *)svc[i].n; e.aliases = no_alias; e.proto = pr; e.port = (short)(svc[i].port << 8 | svc[i].port >> 8);
    return &e;
}
static SERVENT *WINAPI getservbyname(const char *n, const char *proto) { for (unsigned i = 0; n && i < sizeof svc / sizeof svc[0]; i++) if (!stricmp_(svc[i].n, n)) return serv((int)i, proto); err(11004); return NULL; }
static SERVENT *WINAPI getservbyport(int port, const char *proto) { u16 p = (u16)((u16)port << 8 | (u16)port >> 8); for (unsigned i = 0; i < sizeof svc / sizeof svc[0]; i++) if (svc[i].port == p) return serv((int)i, proto); err(11004); return NULL; }
static const struct { const char *n; short p; } prot[] = { { "ip", 0 }, { "icmp", 1 }, { "tcp", 6 }, { "udp", 17 }, { "ipv6", 41 }, { "ipv6-icmp", 58 } };
static PROTOENT *protent(int i) { static PROTOENT e; e.name = (char *)prot[i].n; e.aliases = no_alias; e.proto = prot[i].p; return &e; }
static PROTOENT *WINAPI getprotobyname(const char *n) { for (int i = 0; n && i < 6; i++) if (!stricmp_(prot[i].n, n)) return protent(i); err(11004); return NULL; }
static PROTOENT *WINAPI getprotobynumber(int p) { for (int i = 0; i < 6; i++) if (prot[i].p == p) return protent(i); err(11004); return NULL; }
static void *WINAPI gethostbyaddr(const char *a, int l, int t) { (void)a; (void)l; (void)t; err(11001); return NULL; }     /* no reverse DNS */
static int WINAPI GetHostNameW(wchar *o, int n) { static const char h[] = "portals"; if (!o || n < 8) return err(10014); for (int i = 0; i < 8; i++) o[i] = (u8)h[i]; return 0; }
static int WINAPI GetNameInfoW(const void *sa, int l, wchar *h, DWORD hn, wchar *sv, DWORD sn, int fl)
{
    char a[256], b[64];
    int r = WS("getnameinfo", int (WINAPI *)(const void *, int, char *, u32, char *, u32, int))(sa, l, h ? a : NULL, h ? 256 : 0, sv ? b : NULL, sv ? 64 : 0, fl);
    if (r) return r;
    if (h) { if (strlen(a) >= hn) return 10014; for (size_t i = 0; i <= strlen(a); i++) h[i] = (u8)a[i]; }
    if (sv) { if (strlen(b) >= sn) return 10014; for (size_t i = 0; i <= strlen(b); i++) sv[i] = (u8)b[i]; }
    return 0;
}
/* ADDRINFOEXW: ADDRINFOW with a blob, a provider id behind ai_addr, before ai_next */
typedef struct aiw { int fl, fam, type, proto; size_t len; void *canon; void *addr; struct aiw *next; } aiw;
typedef struct aix { int fl, fam, type, proto; size_t len; void *canon; void *addr; void *blob; size_t bloblen; void *prov; struct aix *next; } aix;
static void WINAPI FreeAddrInfoExW(aix *a) { while (a) { aix *n = a->next; proc_free(a->addr); proc_free(a); a = n; } }
static int WINAPI GetAddrInfoExW(const wchar *node, const wchar *sv, DWORD ns, void *prov, const aix *hint, aix **res, void *to, OVL *o, void *fn, void **cancel)
{
    (void)ns; (void)prov; (void)to;
    if (cancel) *cancel = NULL;
    *res = NULL;
    aiw h, *r = NULL;
    memset(&h, 0, sizeof h);
    if (hint) { h.fl = hint->fl; h.fam = hint->fam; h.type = hint->type; h.proto = hint->proto; }
    int e = WS("GetAddrInfoW", int (WINAPI *)(const wchar *, const wchar *, const aiw *, aiw **))(node, sv, hint ? &h : NULL, &r);
    aix **t = res;
    for (aiw *a = r; !e && a; a = a->next) {
        aix *x = proc_alloc(sizeof *x);
        void *sa = proc_alloc(a->len);
        if (!x || !sa) { proc_free(x); proc_free(sa); e = 8; break; }
        memset(x, 0, sizeof *x);
        x->fam = a->fam; x->type = a->type; x->proto = a->proto; x->len = a->len; x->addr = sa;
        memcpy(sa, a->addr, a->len);
        *t = x; t = &x->next;
    }
    if (r) WS("FreeAddrInfoW", void (WINAPI *)(aiw *))(r);
    if (o) {                                                /* done already: tell it the way it asked for */
        o->Internal = (u64)(e ? 0xC0070000u | (u32)e : 0);
        if (fn) ((void (WINAPI *)(DWORD, DWORD, OVL *))fn)((DWORD)e, 0, o); else if (o->hEvent) sys_event_op(o->hEvent, 0);
        return 997;
    }
    return e;
}
static int WINAPI GetAddrInfoExOverlappedResult(OVL *o) { return (int)(o->Internal & 0xFFFF); }
static int WINAPI GetAddrInfoExCancel(void **h) { (void)h; return 6; }
static int WINAPI not_supported(void) { return err(10045); }
static int WINAPI WSANSPIoctl(void) { return err(10045); }
static int WINAPI WSALookupServiceBeginW(void *q, DWORD f, void **h) { (void)q; (void)f; if (h) *h = NULL; return err(10108); }
static int WINAPI WSALookupServiceNextW(void *h, DWORD f, DWORD *n, void *q) { (void)h; (void)f; (void)n; (void)q; return err(10110); }
static int WINAPI WSALookupServiceEnd(void *h) { (void)h; return 0; }
static int WINAPI WSAHtonl(SOCKET s, u32 v, u32 *o) { (void)s; *o = __builtin_bswap32(v); return 0; }
static int WINAPI WSAHtons(SOCKET s, u16 v, u16 *o) { (void)s; *o = __builtin_bswap16(v); return 0; }

#define E(f) { #f, (void *)f }
static const export_t ws2ext[] = {
    E(WSASend), E(WSASendTo), E(WSARecv), E(WSARecvFrom), E(WSASendMsg), E(WSAGetOverlappedResult), E(WSAIoctl), E(WSAEnumProtocolsW), E(WSAEnumProtocolsA),
    E(WSCEnumProtocols), E(WSASocketW), { "WSASocketA", (void *)WSASocketW }, E(WSADuplicateSocketW), E(WSADuplicateSocketA), E(WSAAccept), E(WSAConnect),
    E(WSASendDisconnect), E(WSARecvDisconnect), E(WSACreateEvent), E(WSACloseEvent), E(WSASetEvent), E(WSAResetEvent), E(WSAWaitForMultipleEvents),
    E(WSAEventSelect), E(WSAAsyncSelect), E(WSAEnumNetworkEvents), E(WSAPoll), E(getservbyname), E(getservbyport), E(getprotobyname), E(getprotobynumber), E(gethostbyaddr),
    E(GetHostNameW), E(GetNameInfoW), E(GetAddrInfoExW), E(FreeAddrInfoExW), { "FreeAddrInfoEx", (void *)FreeAddrInfoExW }, E(GetAddrInfoExOverlappedResult), E(GetAddrInfoExCancel),
    E(WSANSPIoctl), E(WSALookupServiceBeginW), E(WSALookupServiceNextW), E(WSALookupServiceEnd), E(WSAHtonl), E(WSAHtons),
    { "WSANtohl", (void *)WSAHtonl }, { "WSANtohs", (void *)WSAHtons }, { "WSAJoinLeaf", (void *)not_supported },
    { NULL, NULL }
};
USER_DLL(ws2ext, "ws2_32.dll", ws2ext);
static const export_t mswsock[] = { E(AcceptEx), E(GetAcceptExSockaddrs), E(TransmitFile), E(WSARecvMsg), { NULL, NULL } };
USER_DLL(mswsock, "mswsock.dll", mswsock);
