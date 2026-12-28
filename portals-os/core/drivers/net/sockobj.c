/*
 * sockobj.c - sockets as kernel objects behind handles, and their overlapped
 * operations (../../net/sockobj.h). The sockets themselves are net/sock.c's.
 *
 * A request that cannot be finished at once waits in a list; one thread
 * ("sockio") tries the waiting ones again about every millisecond, the pace at
 * which every blocked socket call of this kernel looks. It also watches the
 * sockets with WSAEventSelect events and answers IOCTL_AFD_POLL, which event
 * loops (mio, libuv, wepoll) use.
 */
#include "../../src/kio.h"
#include "../../net/sock.h"
#include "../../net/sock_sys.h"
#include "../../net/sockobj.h"

extern int copy_from_user(void *dst, const void *usrc, size_t n);
#define CHUNK 16384
#define MAXBUF 64
typedef struct sobj { kobj_ext x; int sd, afd; struct sobj *next_ev, *dead; kevent_t *ev; u32 mask, rec, told; int errs[10]; int was_connecting; } sobj;
typedef struct { sock_req r; int stage; u32 flags; u64 done, total; sobj *acc; net_sockaddr to; u64 deadline; struct { u32 len, pad; u64 p; } b[]; } spriv;

static klock_t lk;
static kirp *pending;
static sobj *watched, *dead;                 /* dead: references to drop once the lock is free */
static kevent_t work;
static int started;

static void drop_dead(void)
{
    for (;;) {
        klock(&lk);
        sobj *o = dead;
        if (o) dead = o->dead;
        kunlock(&lk);
        if (!o) return;
        kobj_unref(&o->x.h);
    }
}
static void put_later(sobj *o) { if (o) { o->dead = dead; dead = o; } }       /* lock held */

static u32 st_of(int e)
{
    switch (-e) {
    case 104: return 0xC000020Du;            /* STATUS_CONNECTION_RESET */
    case 111: return 0xC0000236u;            /* STATUS_CONNECTION_REFUSED */
    case 110: return 0xC00000B5u;            /* STATUS_IO_TIMEOUT */
    case 113: return 0xC000023Du;            /* STATUS_HOST_UNREACHABLE */
    case 101: return 0xC000023Cu;            /* STATUS_NETWORK_UNREACHABLE */
    case 107: return 0xC000020Cu;            /* STATUS_CONNECTION_DISCONNECTED */
    case 106: return 0xC0000238u;            /* STATUS_CONNECTION_ACTIVE */
    case 12:  return ST_NO_MEMORY;
    case 90:  return ST_BUFFER_OVERFLOW;
    }
    return ST_INVALID_PARAM;
}
static int poll1(int sd, int want) { int ev = want; return sock_poll(&sd, &ev, 1, 0) > 0 ? ev : 0; }

/* net_sockaddr -> a program's sockaddr; returns its length */
static int sa_out(const net_sockaddr *a, u8 *o)
{
    memset(o, 0, 28);
    o[0] = (u8)a->family; o[2] = (u8)(a->port >> 8); o[3] = (u8)a->port;
    if (a->family == NET_AF_INET) { memcpy(o + 4, a->addr.b + 12, 4); return 16; }
    memcpy(o + 8, a->addr.b, 16); memcpy(o + 24, &a->scope, 4);
    return 28;
}
static int sa_in(u64 u, u64 len, net_sockaddr *a)
{
    u8 b[28];
    memset(b, 0, sizeof b);
    if (len < 16 || copy_from_user(b, (void *)u, len < 28 ? len : 28)) return -1;
    memset(a, 0, sizeof *a);
    a->family = b[0]; a->port = (u16)(b[2] << 8 | b[3]);
    if (a->family == NET_AF_INET) { a->addr.b[10] = a->addr.b[11] = 0xFF; memcpy(a->addr.b + 12, b + 4, 4); return 0; }
    if (a->family != NET_AF_INET6 || len < 24) return -1;
    memcpy(a->addr.b, b + 8, 16); memcpy(&a->scope, b + 24, 4);
    return 0;
}

/* n bytes at offset at of the scattered buffers */
static int scatter(kirp *q, spriv *s, u64 at, u8 *k, u64 n, int write)
{
    for (u32 i = 0; i < s->r.nbufs && n; i++) {
        if (at >= s->b[i].len) { at -= s->b[i].len; continue; }
        u64 c = s->b[i].len - at;
        if (c > n) c = n;
        if (uvm_copy(q->p, s->b[i].p + at, k, c, write)) return -1;
        k += c; n -= c; at = 0;
    }
    return 0;
}

static u32 try_recv(kirp *q, spriv *s, int sd, u8 *bounce)
{
    net_sockaddr a;
    if (!(poll1(sd, SOCK_POLL_READ))) {
        int e = sock_state(sd) == 4 ? sock_error(sd) : 0;
        return e < 0 ? st_of(e) : ST_PENDING;
    }
    if (!s->total) { q->info = 0; return 0; }              /* only asked whether something is there */
    memset(&a, 0, sizeof a);
    int stream = sock_type(sd) == SOCK_STREAM;
    if (s->flags & 2) {                                          /* MSG_PEEK: once, and nothing is taken */
        int n = sock_recvfrom_sa(sd, bounce, (int)(s->total < CHUNK ? s->total : CHUNK) | NET_PEEK, &a);
        if (n == NET_EAGAIN) return ST_PENDING;
        if (n < 0) return st_of(n);
        if (n && scatter(q, s, 0, bounce, (u64)n, 1)) return ST_ACCESS_VIOLATION;
        s->done = (u64)n;
    } else for (;;) {
        u64 want = s->total - s->done;
        int n = sock_recvfrom_sa(sd, bounce, (int)(want < CHUNK ? want : CHUNK), &a);
        if (n == NET_EAGAIN) { if (!s->done) return ST_PENDING; break; }
        if (n < 0) { if (s->done) break; return st_of(n); }
        if (n && scatter(q, s, s->done, bounce, (u64)n, 1)) return ST_ACCESS_VIOLATION;
        s->done += (u64)n;
        if (!stream || !n || s->done == s->total || sock_nread(sd) <= 0) break;
    }
    q->info = s->done;
    if (s->r.name && s->r.namelen && !stream) {
        u8 sa[28];
        u32 l = 0, k = (u32)sa_out(&a, sa);
        uvm_copy(q->p, s->r.namelen, &l, 4, 0);
        if (l >= k) { uvm_copy(q->p, s->r.name, sa, k, 1); uvm_copy(q->p, s->r.namelen, &k, 4, 1); }
    }
    return 0;
}
static u32 try_send(kirp *q, spriv *s, int sd, u8 *bounce)
{
    if (sock_type(sd) == SOCK_DGRAM) {
        u8 *b = s->total > CHUNK ? kmalloc(s->total) : bounce;
        if (!b) return ST_NO_MEMORY;
        int n = scatter(q, s, 0, b, s->total, 0) ? -14 : sock_sendto_sa(sd, b, (int)s->total, s->r.name ? &s->to : NULL);
        if (b != bounce) kfree(b);
        if (n == NET_EAGAIN) return ST_PENDING;
        if (n < 0) return n == -14 ? ST_ACCESS_VIOLATION : st_of(n);
        q->info = (u64)n;
        return 0;
    }
    while (s->done < s->total) {
        if (!(poll1(sd, SOCK_POLL_WRITE))) {
            int st = sock_state(sd);
            if (st == 4 || st == 0) { int e = sock_error(sd); return st_of(e < 0 ? e : NET_ENOTCONN); }
            return ST_PENDING;
        }
        u64 c = s->total - s->done;
        if (c > CHUNK) c = CHUNK;
        if (scatter(q, s, s->done, bounce, c, 0)) return ST_ACCESS_VIOLATION;
        int n = sock_send(sd, bounce, (int)c);
        if (n == NET_EAGAIN) return ST_PENDING;
        if (n < 0) return st_of(n);
        s->done += (u64)n;
    }
    q->info = s->done;
    return 0;
}
static u32 try_accept(kirp *q, spriv *s, int sd, u8 *bounce)
{
    if (s->stage == 0) {
        if (!(poll1(sd, SOCK_POLL_READ))) return ST_PENDING;
        net_sockaddr a, l;
        int n = sock_accept_sa(sd, &a);
        if (n == NET_EAGAIN) return ST_PENDING;
        if (n < 0) return st_of(n);
        if (s->acc->sd >= 0) sock_close(s->acc->sd);
        s->acc->sd = n;
        sock_set_owner(n, s->acc);
        u8 sa[32];
        memset(sa, 0, sizeof sa);
        if (!sock_getname_sa(n, 0, &l)) sa_out(&l, sa);
        uvm_copy(q->p, s->r.bufs + s->r.rlen, sa, s->r.llen < 28 ? s->r.llen : 28, 1);
        sa_out(&a, sa);
        uvm_copy(q->p, s->r.bufs + s->r.rlen + s->r.llen, sa, s->r.alen < 28 ? s->r.alen : 28, 1);
        s->stage = 1;
        if (!s->r.rlen) { q->info = 0; return 0; }
    }
    if (!(poll1(s->acc->sd, SOCK_POLL_READ))) return ST_PENDING;
    int n = sock_recv(s->acc->sd, bounce, (int)(s->r.rlen < CHUNK ? s->r.rlen : CHUNK));
    if (n == NET_EAGAIN) return ST_PENDING;
    if (n < 0) return st_of(n);
    if (uvm_copy(q->p, s->r.bufs, bounce, (u64)n, 1)) return ST_ACCESS_VIOLATION;
    q->info = (u64)n;
    return 0;
}
static u32 try_connect(kirp *q, spriv *s, int sd, u8 *bounce)
{
    if (s->stage == 0) {
        int e = sock_connect_sa(sd, &s->to);
        if (e && e != NET_EINPROGRESS) return st_of(e);
        s->stage = 1;
    }
    if (s->stage == 1) {
        int st = sock_state(sd);
        if (st == 2) return ST_PENDING;
        if (st == 4) { int e = sock_error(sd); return st_of(e < 0 ? e : NET_ECONNREFUSED); }
        s->stage = 2;
    }
    return s->total ? try_send(q, s, sd, bounce) : 0;
}

/* the state of a socket as AFD_POLL_* bits */
#define AP_RECEIVE 1
#define AP_SEND 4
#define AP_DISCONNECT 8
#define AP_ABORT 0x10
#define AP_LOCAL_CLOSE 0x20
#define AP_ACCEPT 0x80
#define AP_CONNECT_FAIL 0x100
static u32 afd_state(int sd)
{
    if (sd < 0 || !sock_valid(sd)) return AP_LOCAL_CLOSE;
    int st = sock_state(sd), ev = poll1(sd, SOCK_POLL_READ | SOCK_POLL_WRITE | SOCK_POLL_EXCEPT);
    if (st == 1) return ev & SOCK_POLL_READ ? AP_ACCEPT : 0;
    if (st == 2) return 0;
    if (st == 4 && sock_type(sd) == SOCK_STREAM) return sock_error(sd) == NET_ECONNREFUSED || sock_error(sd) == NET_ETIMEDOUT ? AP_CONNECT_FAIL : sock_error(sd) ? AP_ABORT : AP_DISCONNECT | AP_RECEIVE;
    u32 r = 0;
    if (ev & SOCK_POLL_READ) r |= sock_type(sd) == SOCK_DGRAM || sock_nread(sd) > 0 ? AP_RECEIVE : AP_DISCONNECT | AP_RECEIVE;
    if (ev & SOCK_POLL_WRITE && (st == 3 || sock_type(sd) == SOCK_DGRAM)) r |= AP_SEND;
    return r;
}
typedef struct { u64 h; u32 events, status; } afd_h;
typedef struct { s64 timeout; u32 n, exclusive; afd_h h[64]; } afd_poll;
static u32 try_poll(kirp *q, spriv *s)                      /* the handles were looked up when the request came: acc[] is behind b[] */
{
    afd_poll *ap = (afd_poll *)(s->b);
    sobj **o = (sobj **)(ap + 1);
    u32 k = 0;
    afd_poll out;
    out.timeout = ap->timeout; out.exclusive = ap->exclusive;
    for (u32 i = 0; i < ap->n; i++) {
        u32 e = afd_state(o[i]->sd) & (ap->h[i].events | AP_LOCAL_CLOSE | (ap->h[i].events & AP_RECEIVE ? 0 : 0));
        if (e) { out.h[k] = ap->h[i]; out.h[k].events = e; out.h[k++].status = e & (AP_CONNECT_FAIL | AP_ABORT) && sock_error(o[i]->sd) < 0 ? st_of(sock_error(o[i]->sd)) : 0; }
    }
    if (!k && !(s->deadline && tick_ms() >= s->deadline)) return ST_PENDING;
    out.n = k;
    u64 l = 16 + k * sizeof(afd_h);
    if (uvm_copy(q->p, s->r.bufs, &out, l, 1)) return ST_ACCESS_VIOLATION;
    q->info = l;
    return k ? 0 : ST_TIMEOUT;
}

static u32 attempt(kirp *q, u8 *bounce)                     /* lock held */
{
    spriv *s = q->priv;
    int sd = ((sobj *)q->file)->sd;
    u32 st;
    current_thread()->net_nowait = 1;
    if (s->r.op == SQ_POLL) st = try_poll(q, s);
    else if (sd < 0) st = ST_CANCELLED;
    else st = s->r.op == SQ_RECV ? try_recv(q, s, sd, bounce) : s->r.op == SQ_SEND ? try_send(q, s, sd, bounce) :
              s->r.op == SQ_ACCEPT ? try_accept(q, s, sd, bounce) : try_connect(q, s, sd, bounce);
    current_thread()->net_nowait = 0;
    return st;
}
static void release(kirp *q)                                /* lock held: what the request holds */
{
    spriv *s = q->priv;
    put_later(s->acc);
    s->acc = NULL;
    if (s->r.op == SQ_POLL) { afd_poll *ap = (afd_poll *)s->b; sobj **o = (sobj **)(ap + 1); for (u32 i = 0; i < ap->n; i++) put_later(o[i]); ap->n = 0; }
}

/* WSAEventSelect: what is new since the program was told */
static void watch(sobj *o)
{
    if (o->sd < 0 || !o->ev) return;
    int st = sock_state(o->sd), e = 0;
    u32 a = afd_state(o->sd), now = 0;
    if (a & AP_ACCEPT) now |= FD_ACCEPT_;
    if (a & AP_RECEIVE && !(a & AP_DISCONNECT && sock_nread(o->sd) <= 0)) now |= FD_READ_;
    if (a & AP_SEND) now |= FD_WRITE_;
    if (a & (AP_DISCONNECT | AP_ABORT)) now |= FD_CLOSE_;
    if (st == 2) o->was_connecting = 1;
    else if (o->was_connecting && (st == 3 || st == 4)) { now |= FD_CONNECT_; if (st == 4) e = sock_error(o->sd); }
    if (now & FD_CONNECT_) o->was_connecting = 0;
    u32 fresh = now & o->mask & ~o->told;
    o->told |= fresh;
    if (!(now & FD_READ_)) o->told &= ~(u32)FD_READ_;
    if (!(now & FD_ACCEPT_)) o->told &= ~(u32)FD_ACCEPT_;
    if (!(now & FD_WRITE_)) o->told &= ~(u32)FD_WRITE_;
    if (!fresh) return;
    if (fresh & FD_CONNECT_) o->errs[4] = -e;
    if (fresh & FD_CLOSE_) o->errs[5] = -sock_error(o->sd);
    o->rec |= fresh;
    kevent_set(o->ev);
}

static void sockio(void *arg)
{
    (void)arg;
    u8 *bounce = kmalloc(CHUNK);
    for (;;) {
        klock(&lk);
        int idle = !pending && !watched;
        for (kirp **pp = &pending; bounce && *pp; ) {
            kirp *q = *pp;
            u32 st = attempt(q, bounce);
            if (st == ST_PENDING) { pp = &q->next; continue; }
            *pp = q->next;
            release(q);
            kio_finish(q, st, q->info);
        }
        for (sobj *o = watched; o; o = o->next_ev) watch(o);
        kunlock(&lk);
        drop_dead();
        if (idle) kevent_wait(&work, KWAIT_INFINITE); else { net_poll(); ng_wait(); }
    }
}

/* ---- the object ---------------------------------------------------------------- */
static u32 so_cancel(kobj_ext *x, process_t *p, u64 iosb, u32 tid)
{
    u32 n = 0;
    klock(&lk);
    for (kirp **pp = &pending; *pp; ) {
        kirp *q = *pp;
        if (q->file != x || q->p != p || (iosb && q->iosb != iosb) || (tid && q->tid != tid)) { pp = &q->next; continue; }
        *pp = q->next;
        release(q);
        kio_finish(q, ST_CANCELLED, 0);
        n++;
    }
    kunlock(&lk);
    drop_dead();
    return n;
}
void sockobj_cancel_owner(process_t *p, u32 tid)            /* a thread (tid) or process (0) ends */
{
    klock(&lk);
    for (kirp **pp = &pending; *pp; ) {
        kirp *q = *pp;
        if (q->p != p || (tid && (q->tid != tid || q->file->port))) { pp = &q->next; continue; }      /* those of a completion port outlive their thread */
        *pp = q->next;
        release(q);
        kio_finish(q, ST_CANCELLED, 0);
    }
    kunlock(&lk);
    drop_dead();
}
static void so_destroy(kobj_ext *x)
{
    sobj *o = (sobj *)x;
    klock(&lk);
    for (kirp **pp = &pending; *pp; ) { kirp *q = *pp; if (q->file != x) { pp = &q->next; continue; } *pp = q->next; release(q); kio_finish(q, ST_CANCELLED, 0); }
    for (sobj **pp = &watched; *pp; pp = &(*pp)->next_ev) if (*pp == o) { *pp = o->next_ev; break; }
    kevent_t *ev = o->ev;
    int sd = o->sd;
    o->sd = -1;
    kunlock(&lk);
    if (sd >= 0) sock_close(sd);
    if (ev) kobj_unref((kobj *)ev);
    kfree(o);
    drop_dead();
}
static u32 so_rw(kobj_ext *x, kirp *q);
static const io_ops so_ops = { so_rw, so_cancel, KIO_SOCK };
static sobj *so_new(int sd)
{
    sobj *o = kzalloc(sizeof *o);
    if (!o) return NULL;
    obj_init(&o->x.h, OBJ_EXT);
    o->x.destroy = so_destroy; o->x.io = &so_ops; o->x.async = 1; o->sd = sd;
    if (sd >= 0) sock_set_owner(sd, o);
    return o;
}
static sobj *so_get(u64 h)                                  /* a reference */
{
    kobj_ext *x = (kobj_ext *)handle_get(current_process(), h, OBJ_EXT);
    if (x && x->io != &so_ops) { kobj_unref(&x->h); x = NULL; }
    return (sobj *)x;
}
int sockobj_sd(u64 h)                                       /* sock_sys.c: the socket behind a handle, -1 */
{
    sobj *o = so_get(h);
    if (!o) return -1;
    int sd = o->sd;
    kobj_unref(&o->x.h);
    return sd;
}
s64 sockobj_wrap(int sd)                                    /* an accepted connection -> its handle */
{
    sobj *o = so_new(sd);
    if (!o) { sock_close(sd); return NET_ENOMEM; }
    u64 h = handle_add(current_process(), &o->x.h);
    kobj_unref(&o->x.h);
    return h ? (s64)h : NET_ENOMEM;
}
int sockobj_close(u64 h) { sobj *o = so_get(h); if (!o) return NET_EINVAL; kobj_unref(&o->x.h); return handle_close(current_process(), h) ? NET_EINVAL : 0; }

static u32 so_rw(kobj_ext *x, kirp *q)
{
    sobj *o = (sobj *)x;
    sock_req r;
    struct { u32 len, pad; u64 p; } b[MAXBUF];
    memset(&r, 0, sizeof r);
    u64 total = 0;
    if (q->op == KIO_SOCK) {
        if (q->len < sizeof r || copy_from_user(&r, (void *)q->buf, sizeof r)) return ST_ACCESS_VIOLATION;
        if (r.op > SQ_POLL || r.nbufs > MAXBUF || (o->afd != (r.op == SQ_POLL))) return ST_INVALID_PARAM;
        if (r.op != SQ_ACCEPT && r.op != SQ_POLL && r.nbufs) {
            if (current_process()->wow) {                         /* a 32-bit program's WSABUF: { len, buf } */
                u32 (*b32)[2] = (u32 (*)[2])b;
                if (copy_from_user(b32, (void *)r.bufs, r.nbufs * 8ull)) return ST_ACCESS_VIOLATION;
                for (u32 i = r.nbufs; i--; ) { u32 len = b32[i][0], at = b32[i][1]; b[i].len = len; b[i].pad = 0; b[i].p = WOW_BASE + at; }
            } else if (copy_from_user(b, (void *)r.bufs, r.nbufs * sizeof b[0])) return ST_ACCESS_VIOLATION;
        }
        if (r.op == SQ_ACCEPT || r.op == SQ_POLL) r.nbufs = 0;
    } else if (q->op <= KIO_WRITE && !o->afd) { r.op = q->op == KIO_WRITE ? SQ_SEND : SQ_RECV; r.nbufs = 1; b[0].len = q->len; b[0].p = q->buf; }
    else return ST_ILLEGAL_FUNCTION;
    for (u32 i = 0; i < r.nbufs; i++) { total += b[i].len; if (b[i].len && !user_ok((void *)b[i].p, 1, r.op == SQ_RECV)) return ST_ACCESS_VIOLATION; }
    spriv *s = kzalloc(sizeof *s + (r.op == SQ_POLL ? sizeof(afd_poll) + 64 * sizeof(sobj *) : r.nbufs * sizeof b[0]));
    if (!s) return ST_NO_MEMORY;
    s->r = r; s->total = total;
    memcpy(s->b, b, r.nbufs * sizeof b[0]);
    u32 st = 0;
    /* lpFlags is the caller's local variable as a rule: it is only good during the call */
    if (r.op == SQ_RECV && r.flags && copy_from_user(&s->flags, (void *)r.flags, 4)) st = ST_ACCESS_VIOLATION;
    if ((r.op == SQ_CONNECT || (r.op == SQ_SEND && r.name)) && sa_in(r.name, r.namelen, &s->to)) st = 0xC0000141u;        /* STATUS_INVALID_ADDRESS */
    if (r.op == SQ_ACCEPT && !(s->acc = so_get(r.accept))) st = ST_INVALID_HANDLE;
    if (r.op == SQ_POLL) {
        afd_poll *ap = (afd_poll *)s->b;
        sobj **os = (sobj **)(ap + 1);
        u32 n = r.outlen < 16 ? 0 : (u32)((r.outlen - 16) / sizeof(afd_h));
        if (copy_from_user(ap, (void *)r.name, 16)) { ap->n = 0; st = ST_ACCESS_VIOLATION; }
        else if (!ap->n || ap->n > 64 || ap->n > n) { ap->n = 0; st = ST_INVALID_PARAM; }
        else if (copy_from_user(ap->h, (void *)(r.name + 16), ap->n * sizeof(afd_h))) { ap->n = 0; st = ST_ACCESS_VIOLATION; }
        n = ap->n;
        for (u32 i = 0; i < n && !st; i++) { ap->n = i; if (!(os[i] = so_get(ap->h[i].h))) st = ST_INVALID_HANDLE; else ap->n = i + 1; }
        if (ap->timeout < 0) s->deadline = tick_ms() + (u64)(-ap->timeout + 9999) / 10000 + 1;
        if (ap->timeout <= 0 && ap->timeout > -10000) s->deadline = 1;       /* 0: only look */
    }
    q->priv = s;
    u8 *bounce = kmalloc(CHUNK);
    if (!bounce) st = ST_NO_MEMORY;
    klock(&lk);
    if (!st) {
        int first = 1;                                      /* requests of one kind finish in the order they were made */
        for (kirp *p = pending; p; p = p->next) if (p->file == x && ((spriv *)p->priv)->r.op == s->r.op && s->r.op != SQ_POLL) first = 0;
        st = first ? attempt(q, bounce) : ST_PENDING;
        if (!st && r.op == SQ_RECV && r.flags) { u32 z = 0; copy_to_user((void *)r.flags, &z, 4); }
    }
    if (st == ST_PENDING) {
        kirp **pp = &pending;
        while (*pp) pp = &(*pp)->next;
        q->next = NULL;
        *pp = q;
        kevent_set(&work);
    } else release(q);
    kunlock(&lk);
    kfree(bounce);
    drop_dead();
    return st;
}

static u64 sys_sockobj(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)d; (void)e;
    if (!started) return (u64)(s64)NET_ENOMEM;
    if (op == SO_OPEN) {
        int sd = sock_socket_af(b ? (int)b : NET_AF_INET, (int)a, (void *)&work);
        return sd < 0 ? (u64)(s64)sd : (u64)sockobj_wrap(sd);
    }
    if (op == SO_AFD) {
        sobj *o = so_new(-1);
        if (!o) return 0;
        o->afd = 1;
        u64 h = handle_add(current_process(), &o->x.h);
        kobj_unref(&o->x.h);
        return h;
    }
    sobj *o = so_get(a);
    if (!o) return op == SO_IS ? 0 : (u64)(s64)-88;
    u64 r = 0;
    if (op == SO_IS) r = o->afd ? 2 : 1;
    else if (op == SO_STATE) r = (u64)(s64)sock_state(o->sd);
    else if (op == SO_EVENT) {
        kevent_t *ev = b ? (kevent_t *)handle_get(current_process(), b, OBJ_EVENT) : NULL, *old;
        if (b && !ev) r = (u64)(s64)NET_EINVAL;
        else {
            klock(&lk);
            old = o->ev;
            for (sobj **pp = &watched; *pp; pp = &(*pp)->next_ev) if (*pp == o) { *pp = o->next_ev; break; }
            o->ev = ev; o->mask = (u32)c; o->told = o->rec = 0;
            o->was_connecting = sock_state(o->sd) == 2;
            if (ev && c) { o->next_ev = watched; watched = o; }
            kevent_set(&work);
            kunlock(&lk);
            if (old) kobj_unref((kobj *)old);
            if (o->sd >= 0 && ev) sock_set_nonblock(o->sd, 1);
        }
    } else if (op == SO_EVENTS) {
        u32 out[11];
        klock(&lk);
        out[0] = o->rec;
        for (int i = 0; i < 10; i++) out[1 + i] = (u32)o->errs[i];
        o->rec = 0;
        o->told &= ~(u32)(FD_READ_ | FD_ACCEPT_);           /* what is still there is told again */
        memset(o->errs, 0, sizeof o->errs);
        kunlock(&lk);
        if (b) { kevent_t *ev = (kevent_t *)handle_get(current_process(), b, OBJ_EVENT); if (ev) { kevent_reset(ev); kobj_unref((kobj *)ev); } }
        if (copy_to_user((void *)c, out, sizeof out)) r = (u64)(s64)NET_EINVAL;
    } else r = (u64)(s64)NET_EINVAL;
    kobj_unref(&o->x.h);
    return r;
}
int ng_nowait(void) { thread_t *t = current_thread(); return t && t->net_nowait; }

void sockobj_init(void)                                     /* netdrv.c, with the other calls */
{
    kevent_init(&work, 0, 0);
    if (ksyscall_register(SOCKOBJ_SYS, sys_sockobj) || kthread_create("sockio", sockio, NULL) < 0) { kprintf("[net] no socket handles\n"); return; }
    started = 1;
}
