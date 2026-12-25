/*
 * pipe.c - pipes: anonymous (CreatePipe) and named (\\.\pipe\NAME), the
 * kernel half of kernel32's pipe functions and ntdll's NtCreateNamedPipeFile.
 *
 * A pipe has two ends (server and client; an anonymous pipe is a named one
 * without a name, used in one direction) and a queue of chunks for each
 * direction. A chunk is one WriteFile: message pipes keep the borders. A
 * read takes what is there; if there is nothing it waits as a request
 * (kirp, kio.c) that the next write finishes - copying straight into the
 * reader's memory, whichever process it is in. A write is done when its data
 * fits the buffer quota; otherwise its request waits until enough was read.
 *
 * End of file: when one end closes, the other reads what is left, then gets
 * STATUS_PIPE_BROKEN (ERROR_BROKEN_PIPE), and STATUS_PIPE_CLOSING
 * (ERROR_NO_DATA) for a write.
 *
 * Named pipes: CreateNamedPipe makes an instance that listens; CreateFile on
 * the name connects to a listening one (ERROR_PIPE_BUSY if there is none)
 * after an access check against the first instance's security descriptor.
 *
 * One lock (sleeping: copying to user memory may page) for all of it.
 */
#include "kio.h"

#define PIPE_NOWAIT_ 1
#define PIPE_RMSG    2
#define PIPE_TMSG    4
#define MAX_WRITE    (64u << 20)

typedef struct { u32 read, write, execute, all; } se_mapping_;
u32 se_check(const void *sd, u32 len, u32 desired, const se_mapping_ *m, u32 *granted) __attribute__((weak));
u8 *se_new_object_sd(u32 *len, int everyone) __attribute__((weak));
static const se_mapping_ map_pipe = { 0x120089, 0x120116, 0x1200A0, 0x1F01FF };      /* FILE_GENERIC_* */

typedef struct chunk {
    struct chunk *next;
    u32 len, off;
    kirp *w;                                  /* the write that waits for this (its last) chunk */
    u8 data[];
} chunk;
typedef struct pdir { chunk *head, *tail; u64 queued; kirp *readers; u32 quota; } pdir;

enum { PS_LISTEN, PS_CONNECTED, PS_CLOSING, PS_DISCONNECTED };
struct pipe;
typedef struct pend {
    kobj_ext x;
    struct pipe *pipe;
    int side;                                 /* 0 server, 1 client */
    u32 access;                               /* 1 read, 2 write */
    u32 mode;                                 /* PIPE_NOWAIT_ | PIPE_RMSG */
    u32 pid;
    struct pend *next, **pprev;               /* all ends */
} pend;
typedef struct pipe_name {
    struct pipe_name *next;
    char name[256];
    struct pipe *inst;
    u32 max, n, open_mode, type, timeout;
    u8 *sd; u32 sdlen;
    kevent_t avail;                           /* an instance began to listen (WaitNamedPipe) */
    int waiters;
} pipe_name;
typedef struct pipe {
    struct pipe *next_inst;
    pipe_name *nm;                            /* NULL: anonymous */
    int state;
    u32 type;                                 /* PIPE_TMSG or 0 */
    pdir d[2];                                /* d[s]: what side s writes */
    pend *end[2];
    kirp *listener;                           /* ConnectNamedPipe */
} pipe;

static klock_t lk;
static pend *all_ends;
static pipe_name *names;
static u32 pipe_serial;

/* ---- moving data (lock held) ----------------------------------------------------- */
static u32 buffered(pdir *d) { return d->queued > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)d->queued; }

/* Copy up to len bytes to va of p. msg: stop at the end of a message (*more = bytes of it left).
 * peek: leave them. Returns how many, or -1 on a bad address. */
static s64 take(pdir *d, process_t *p, u64 va, u32 len, int msg, int peek, u32 *more)
{
    s64 got = 0;
    *more = 0;
    chunk **cp = &d->head;
    while (*cp && (got < (s64)len || (msg && !(*cp)->len))) {
        chunk *c = *cp;
        u32 left = c->len - c->off, n = len - (u32)got < left ? len - (u32)got : left;
        if (n && uvm_copy(p, va + (u64)got, c->data + c->off, n, 1)) return -1;
        got += n;
        if (peek) { if (msg) { *more = left - n; break; } cp = &c->next; continue; }
        c->off += n; d->queued -= n;
        if (c->off == c->len) {
            d->head = c->next;
            if (!d->head) d->tail = NULL;
            if (c->w) kio_finish(c->w, 0, c->w->info);
            kfree(c);
        }
        if (msg) { *more = left - n; break; }
    }
    if (!peek) {                              /* writes whose data fits the buffer now are done */
        u64 q = 0;
        for (chunk *c = d->head; c; c = c->next) {
            q += c->len - c->off;
            if (q > d->quota) break;
            if (c->w) { kirp *w = c->w; c->w = NULL; kio_finish(w, 0, w->info); }
        }
    }
    return got;
}

static int rmsg(pipe *pp, int side) { return (pp->type & PIPE_TMSG) && pp->end[side] && (pp->end[side]->mode & PIPE_RMSG); }

/* Give waiting readers of direction s what is there. */
static void serve(pipe *pp, int s)
{
    pdir *d = &pp->d[s];
    while (d->readers && d->head) {
        kirp *q = d->readers;
        d->readers = q->next;
        u32 more;
        s64 n = q->len ? take(d, q->p, q->buf, q->len, rmsg(pp, !s), 0, &more) : 0;     /* a read of 0 bytes only waits for data */
        if (!q->len) more = 0;
        kio_finish(q, n < 0 ? ST_ACCESS_VIOLATION : more ? ST_BUFFER_OVERFLOW : 0, n < 0 ? 0 : (u64)n);
    }
}
static void fail_all(kirp **list, u32 status) { while (*list) { kirp *q = *list; *list = q->next; kio_finish(q, status, 0); } }
static void drop_chunks(pdir *d, u32 status)
{
    while (d->head) { chunk *c = d->head; d->head = c->next; if (c->w) kio_finish(c->w, status, 0); kfree(c); }
    d->tail = NULL; d->queued = 0;
}

static u32 pipe_read(pend *e, kirp *q)
{
    pipe *pp = e->pipe;
    pdir *d = &pp->d[!e->side];
    if (!(e->access & 1)) return ST_ACCESS_DENIED;
    if (pp->state == PS_DISCONNECTED) return 0xC00000B0u;                  /* STATUS_PIPE_DISCONNECTED */
    if (pp->state == PS_LISTEN) return 0xC00000B3u;                        /* STATUS_PIPE_LISTENING */
    if (d->head && !d->readers) {
        u32 more = 0;
        s64 n = q->len ? take(d, q->p, q->buf, q->len, rmsg(pp, e->side), 0, &more) : 0;
        if (n < 0) return ST_ACCESS_VIOLATION;
        q->info = (u64)n;
        return more ? ST_BUFFER_OVERFLOW : 0;
    }
    if (pp->state == PS_CLOSING) return 0xC000014Bu;                       /* STATUS_PIPE_BROKEN */
    if (e->mode & PIPE_NOWAIT_) return 0xC00000D9u;                        /* STATUS_PIPE_EMPTY */
    kirp **qq = &d->readers;
    while (*qq) qq = &(*qq)->next;
    q->next = NULL; *qq = q;
    return ST_PENDING;
}

static u32 pipe_write(pend *e, kirp *q)
{
    pipe *pp = e->pipe;
    pdir *d = &pp->d[e->side];
    if (!(e->access & 2)) return ST_ACCESS_DENIED;
    if (pp->state == PS_DISCONNECTED) return 0xC00000B0u;
    if (pp->state == PS_LISTEN) return 0xC00000B3u;
    if (pp->state == PS_CLOSING) return 0xC00000B1u;                       /* STATUS_PIPE_CLOSING */
    if (q->len > MAX_WRITE) return ST_NO_MEMORY;
    int msg = pp->type & PIPE_TMSG;
    q->info = q->len;
    if (!q->len && !msg) return 0;
    if ((e->mode & PIPE_NOWAIT_) && !d->readers && d->queued + q->len > d->quota) {
        if (msg || d->queued >= d->quota) { q->info = 0; return 0; }        /* no room: nothing written, no error */
        q->len = (u32)(d->quota - d->queued); q->info = q->len;
    }
    /* a kernel copy, in pieces (a message in one) */
    chunk *first = NULL, *last = NULL;
    for (u32 done = 0; done < q->len || (msg && !first); ) {
        u32 n = q->len - done;
        if (!msg && n > 65536) n = 65536;
        chunk *c = kmalloc(sizeof *c + n);
        u32 st = !c ? ST_NO_MEMORY : n && uvm_copy(q->p, q->buf + done, c->data, n, 0) ? ST_ACCESS_VIOLATION : 0;
        if (st) { kfree(c); while (first) { c = first; first = c->next; kfree(c); } return st; }
        c->next = NULL; c->len = n; c->off = 0; c->w = NULL;
        if (last) last->next = c; else first = c;
        last = c;
        done += n;
    }
    if (d->tail) d->tail->next = first; else d->head = first;
    d->tail = last;
    d->queued += q->len;
    /* does it have to wait? Decided after the readers got their part: until then the request hangs on its last chunk */
    last->w = q;
    serve(pp, e->side);
    return ST_PENDING;                                                      /* (see pipe_rw) */
}

static void connect_ends(pipe *pp)
{
    pp->state = PS_CONNECTED;
    if (pp->listener) { kirp *q = pp->listener; pp->listener = NULL; kio_finish(q, 0, 0); }
}

static void now_listening(pipe *pp)
{
    pp->state = PS_LISTEN;
    if (pp->nm) kevent_set(&pp->nm->avail);
}

static u32 pipe_listen(pend *e, kirp *q)
{
    pipe *pp = e->pipe;
    if (e->side || !pp->nm) return ST_ILLEGAL_FUNCTION;
    if (pp->state == PS_CONNECTED) return 0xC00000B2u;                      /* STATUS_PIPE_CONNECTED: the client was first */
    if (pp->state == PS_CLOSING) return 0xC00000B1u;
    if (pp->listener) return 0xC00000B3u;
    if (pp->state == PS_DISCONNECTED) now_listening(pp);
    if (e->mode & PIPE_NOWAIT_) return 0xC00000B3u;
    pp->listener = q;
    return ST_PENDING;
}

static u32 pipe_rw(kobj_ext *o, kirp *q)
{
    pend *e = (pend *)o;
    u32 op = q->op;                                                         /* (a write that was finished has given q back) */
    klock(&lk);
    u32 st = op == KIO_READ ? pipe_read(e, q) : op == KIO_WRITE ? pipe_write(e, q) : pipe_listen(e, q);
    if (op == KIO_WRITE && st == ST_PENDING) {
        /* The write's data is queued. It is done if what lies before and in its chunk fits the quota - unless a
         * reader already took all of it (then kio_finish has reported it, or woken us if it is synchronous). */
        pdir *d = &e->pipe->d[e->side];
        u64 n = 0;
        for (chunk *c = d->head; c; c = c->next) {
            n += c->len - c->off;
            if (c->w == q) { if (n <= d->quota) { c->w = NULL; st = 0; } break; }
        }
    }
    kunlock(&lk);
    return st;
}

static u32 cancel_list(kirp **list, process_t *p, u64 iosb, u32 tid)
{
    u32 n = 0;
    for (kirp **pp = list; *pp; ) {
        kirp *q = *pp;
        if (q->p != p || (iosb && q->iosb != iosb) || (tid && q->tid != tid)) { pp = &q->next; continue; }
        *pp = q->next;
        kio_finish(q, ST_CANCELLED, 0);
        n++;
    }
    return n;
}
static u32 cancel_side(pipe *pp, int side, process_t *p, u64 iosb, u32 tid)
{
    u32 n = cancel_list(&pp->d[!side].readers, p, iosb, tid);
    if (!side) n += cancel_list(&pp->listener, p, iosb, tid);
    for (chunk *c = pp->d[side].head; c; c = c->next) {
        kirp *q = c->w;
        if (!q || q->p != p || (iosb && q->iosb != iosb) || (tid && q->tid != tid)) continue;
        c->w = NULL;                                        /* the data stays: part of it may have been read */
        kio_finish(q, ST_CANCELLED, 0);
        n++;
    }
    return n;
}
static u32 pipe_cancel(kobj_ext *o, process_t *p, u64 iosb, u32 tid)
{
    pend *e = (pend *)o;
    klock(&lk);
    u32 n = cancel_side(e->pipe, e->side, p, iosb, tid);
    kunlock(&lk);
    return n;
}
static const io_ops pipe_ops = { pipe_rw, pipe_cancel, 0 };

/* ---- making and ending ----------------------------------------------------------------- */
static void name_unref(pipe_name *nm)                       /* lock held: no instance and nobody waiting */
{
    if (nm->inst || nm->waiters) return;
    for (pipe_name **pp = &names; *pp; pp = &(*pp)->next) if (*pp == nm) { *pp = nm->next; break; }
    kfree(nm->sd);
    kfree(nm);
}

static void pend_destroy(kobj_ext *x)
{
    pend *e = (pend *)x;
    klock(&lk);
    pipe *pp = e->pipe;
    int s = e->side;
    *e->pprev = e->next;
    if (e->next) e->next->pprev = e->pprev;
    fail_all(&pp->d[!s].readers, ST_CANCELLED);              /* its own requests */
    if (!s) fail_all(&pp->listener, ST_CANCELLED);
    pp->end[s] = NULL;
    drop_chunks(&pp->d[!s], 0xC000014Bu);                /* nobody will read these */
    if (pp->state == PS_CONNECTED || pp->state == PS_CLOSING) {
        pp->state = PS_CLOSING;
        for (chunk *c = pp->d[s].head; c; c = c->next) if (c->w) { kirp *w = c->w; c->w = NULL; kio_finish(w, 0, w->info); }
        if (!pp->d[s].head) fail_all(&pp->d[s].readers, 0xC000014Bu);    /* the other side reads the rest, then ends */
    }
    if (pp->nm && !s) {                                      /* the server's end: the instance leaves the name */
        pipe_name *nm = pp->nm;
        for (pipe **q = &nm->inst; *q; q = &(*q)->next_inst) if (*q == pp) { *q = pp->next_inst; nm->n--; break; }
        pp->nm = NULL;
        name_unref(nm);
    }
    if (!pp->end[0] && !pp->end[1]) { drop_chunks(&pp->d[0], 0); drop_chunks(&pp->d[1], 0); kfree(pp); }
    kunlock(&lk);
    kfree(e);
}

static pend *end_new(pipe *pp, int side, u32 access, int async, u32 mode)
{
    pend *e = kzalloc(sizeof *e);
    if (!e) return NULL;
    obj_init(&e->x.h, OBJ_EXT);
    e->x.h.signaled = 1;
    e->x.destroy = pend_destroy;
    e->x.io = &pipe_ops;
    e->x.async = async;
    e->pipe = pp; e->side = side; e->access = access; e->mode = mode;
    e->pid = current_pid();
    pp->end[side] = e;
    e->next = all_ends; e->pprev = &all_ends;                /* lock held */
    if (all_ends) all_ends->pprev = &e->next;
    all_ends = e;
    return e;
}
static pend *end_get(u64 h)
{
    kobj *o = handle_get(current_process(), h, OBJ_EXT);
    if (o && ((kobj_ext *)o)->destroy != pend_destroy) { kobj_unref(o); o = NULL; }
    return (pend *)o;
}
static u32 give(pend *e, u32 access, u64 *h)
{
    *h = handle_add_access(current_process(), &e->x.h, access);
    kobj_unref(&e->x.h);
    return *h ? 0 : 0xC000011Fu;
}
static pipe *pipe_new(u32 type, u32 q_server, u32 q_client)
{
    pipe *pp = kzalloc(sizeof *pp);
    if (!pp) return NULL;
    pp->type = type & PIPE_TMSG;
    pp->d[0].quota = q_server < 4096 ? 4096 : q_server;
    pp->d[1].quota = q_client < 4096 ? 4096 : q_client;
    return pp;
}

static pipe_name *name_find(const char *n)
{
    for (pipe_name *x = names; x; x = x->next) if (!stricmp_(x->name, n)) return x;
    return NULL;
}

static u32 k_create(u64 ureq)
{
    kio_pipe r;
    if (copy_from_user(&r, (void *)ureq, sizeof r)) return ST_ACCESS_VIOLATION;
    char name[256];
    int n = r.name ? strncpy_from_user(name, (const char *)r.name, sizeof name) : 0;
    if (n < 0) return ST_ACCESS_VIOLATION;
    u32 dir = r.open_mode & 3, st = 0;
    if (!dir || (r.pipe_mode & (PIPE_RMSG | PIPE_TMSG)) == PIPE_RMSG || !r.max_instances) return ST_INVALID_PARAM;
    int anon = !n;                                           /* NtCreateNamedPipeFile without a name: found again only through its handle */
    if (anon) fmt_snprintf(name, sizeof name, "?anon.%u.%u", current_pid(), __atomic_add_fetch(&pipe_serial, 1, __ATOMIC_SEQ_CST));
    pipe *pp = pipe_new(r.pipe_mode, r.out_size, r.in_size);
    u32 sdlen = 0;
    u8 *sd = se_new_object_sd ? se_new_object_sd(&sdlen, 0) : NULL;
    klock(&lk);
    pipe_name *nm = name_find(name);
    if (!pp) st = ST_NO_MEMORY;
    else if (nm) {
        if ((r.open_mode & 0x80000) || nm->open_mode != dir || nm->type != pp->type) st = ST_ACCESS_DENIED;    /* FILE_FLAG_FIRST_PIPE_INSTANCE, another kind */
        else if (nm->n >= nm->max) st = 0xC00000ABu;         /* STATUS_INSTANCE_NOT_AVAILABLE -> ERROR_PIPE_BUSY */
        else if (se_check && nm->sd && se_check(nm->sd, nm->sdlen, 0x4, &map_pipe, &(u32){ 0 })) st = ST_ACCESS_DENIED;     /* FILE_CREATE_PIPE_INSTANCE */
    } else if (!(nm = kzalloc(sizeof *nm))) st = ST_NO_MEMORY;
    else {
        strcpy(nm->name, name);
        nm->max = r.max_instances >= 255 ? ~0u : r.max_instances; nm->open_mode = dir; nm->type = pp->type; nm->timeout = r.timeout ? r.timeout : 50;
        nm->sd = sd; nm->sdlen = sdlen; sd = NULL;
        kevent_init(&nm->avail, 0, 0);
        nm->next = names; names = nm;
    }
    pend *e = NULL;
    if (!st) {
        e = end_new(pp, 0, dir, (r.open_mode & 0x40000000u) != 0, r.pipe_mode & 3);
        if (!e) { st = ST_NO_MEMORY; name_unref(nm); }
        else { pp->nm = nm; pp->next_inst = nm->inst; nm->inst = pp; nm->n++; now_listening(pp); }
    }
    if (st) kfree(pp);
    kunlock(&lk);
    kfree(sd);
    if (st) return st;
    u64 h;
    st = give(e, 0x1FFFFFFF, &h);
    if (!st && copy_to_user((u8 *)ureq + __builtin_offsetof(kio_pipe, handle), &h, 8)) { handle_close(current_process(), h); st = ST_ACCESS_VIOLATION; }
    return st;
}

static pipe *listening(pipe_name *nm) { for (pipe *p = nm->inst; p; p = p->next_inst) if (p->state == PS_LISTEN) return p; return NULL; }

/* CreateFile(\\.\pipe\name): access 1 read, 2 write */
static u32 k_open(u64 uname, u64 access, u64 flags, u64 uh)
{
    char name[256];
    if (strncpy_from_user(name, (const char *)uname, sizeof name) < 0) return ST_ACCESS_VIOLATION;
    klock(&lk);
    pipe_name *nm = name_find(name);
    u32 st = !nm ? 0xC0000034u : 0;                          /* STATUS_OBJECT_NAME_NOT_FOUND */
    if (!st && se_check && nm->sd && se_check(nm->sd, nm->sdlen, (access & 1 ? 0x1 : 0) | (access & 2 ? 0x2 : 0) | 0x80, &map_pipe, &(u32){ 0 })) st = ST_ACCESS_DENIED;
    if (!st && (((access & 1) && !(nm->open_mode & 2)) || ((access & 2) && !(nm->open_mode & 1)))) st = ST_ACCESS_DENIED;
    pipe *pp = st ? NULL : listening(nm);
    if (!st && !pp) st = 0xC00000AEu;                        /* STATUS_PIPE_BUSY */
    pend *e = st ? NULL : end_new(pp, 1, (u32)access & 3, (flags & 0x40000000u) != 0, 0);
    if (!st && !e) st = ST_NO_MEMORY;
    if (!st) connect_ends(pp);
    kunlock(&lk);
    if (st) return st;
    u64 h;
    st = give(e, 0x1FFFFFFF, &h);
    if (!st && copy_to_user((void *)uh, &h, 8)) { handle_close(current_process(), h); st = ST_ACCESS_VIOLATION; }
    return st;
}

static u32 k_anon(u64 uout, u64 size)
{
    pipe *pp = pipe_new(0, 4096, size > (1u << 20) ? 1u << 20 : (u32)size);
    if (!pp) return ST_NO_MEMORY;
    klock(&lk);
    pend *r = end_new(pp, 0, 1, 0, 0), *w = r ? end_new(pp, 1, 2, 0, 0) : NULL;
    kunlock(&lk);
    if (!w) { if (r) kobj_unref(&r->x.h); else kfree(pp); return ST_NO_MEMORY; }
    pp->state = PS_CONNECTED;
    u64 h[2] = { 0, 0 };
    u32 st = give(r, 0x120089 | 0x1000000, &h[0]), st2 = give(w, 0x120116 | 0x1000000, &h[1]);
    if (!st) st = st2;
    if (!st && copy_to_user((void *)uout, h, sizeof h)) st = ST_ACCESS_VIOLATION;
    if (st) { if (h[0]) handle_close(current_process(), h[0]); if (h[1]) handle_close(current_process(), h[1]); }
    return st;
}

static u32 k_peek(u64 h, u64 buf, u64 len, u64 uout)
{
    pend *e = end_get(h);
    if (!e) return ST_INVALID_HANDLE;
    u32 out[3] = { 0, 0, 0 }, st = 0;
    klock(&lk);
    pipe *pp = e->pipe;
    pdir *d = &pp->d[!e->side];
    if (!(e->access & 1)) st = ST_ACCESS_DENIED;
    else if (pp->state == PS_DISCONNECTED) st = 0xC00000B0u;
    else if (pp->state == PS_LISTEN) st = 0xC00000B3u;
    else if (!d->head && pp->state == PS_CLOSING) st = 0xC000014Bu;
    else {
        int msg = rmsg(pp, e->side);
        s64 n = buf && len ? take(d, current_process(), buf, (u32)len, msg, 1, &out[2]) : 0;
        if (n < 0) st = ST_ACCESS_VIOLATION;
        out[0] = (u32)n; out[1] = buffered(d);
        if ((!buf || !len) && (pp->type & PIPE_TMSG) && d->head) out[2] = d->head->len - d->head->off;
    }
    kunlock(&lk);
    kobj_unref(&e->x.h);
    return !st && copy_to_user((void *)uout, out, sizeof out) ? ST_ACCESS_VIOLATION : st;
}

static u32 k_disconnect(u64 h)
{
    pend *e = end_get(h);
    if (!e) return ST_INVALID_HANDLE;
    u32 st = 0;
    klock(&lk);
    pipe *pp = e->pipe;
    if (e->side || !pp->nm) st = ST_ILLEGAL_FUNCTION;
    else {
        fail_all(&pp->d[0].readers, 0xC00000B0u); fail_all(&pp->d[1].readers, 0xC00000B0u);
        fail_all(&pp->listener, 0xC00000B0u);
        drop_chunks(&pp->d[0], 0xC00000B0u); drop_chunks(&pp->d[1], 0xC00000B0u);
        pend *c = pp->end[1];
        if (c) {                                             /* the client keeps a dead end of its own */
            pipe *dead = pipe_new(pp->type, 0, 0);
            if (dead) { dead->state = PS_DISCONNECTED; dead->end[1] = c; c->pipe = dead; pp->end[1] = NULL; }
            else st = ST_NO_MEMORY;
        }
        if (!st) pp->state = PS_DISCONNECTED;
    }
    kunlock(&lk);
    kobj_unref(&e->x.h);
    return st;
}

static u32 k_wait(u64 uname, u64 timeout)
{
    char name[256];
    if (strncpy_from_user(name, (const char *)uname, sizeof name) < 0) return ST_ACCESS_VIOLATION;
    u32 st = 0;
    u64 end = 0;
    klock(&lk);
    pipe_name *nm = name_find(name);
    if (nm && !timeout) timeout = nm->timeout;
    end = tick_ms() + timeout;
    if (nm) nm->waiters++;
    while (nm && nm->inst && !listening(nm) && !st) {
        u64 now = tick_ms();
        if (timeout != ~0ull && now >= end) { st = 0xC00000B5u; break; }    /* STATUS_IO_TIMEOUT -> ERROR_SEM_TIMEOUT */
        kunlock(&lk);
        int r = kevent_wait(&nm->avail, timeout == ~0ull || end - now > 100 ? 100 : end - now);
        klock(&lk);
        if (r < 0) st = ST_CANCELLED;
    }
    if (!nm || (!st && !nm->inst)) st = 0xC0000034u;
    if (nm) { nm->waiters--; name_unref(nm); }
    kunlock(&lk);
    return st;
}

u32 pipe_syscall(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e_)
{
    (void)e_;
    pend *e;
    u32 st = 0;
    switch (op) {
    case KP_CREATE: return k_create(a);
    case KP_OPEN: return k_open(a, b, c, d);
    case KP_ANON: return k_anon(a, b);
    case KP_PEEK: return k_peek(a, b, c, d);
    case KP_DISCONNECT: return k_disconnect(a);
    case KP_WAIT: return k_wait(a, b);
    case KP_SET_STATE:
        if (!(e = end_get(a))) return ST_INVALID_HANDLE;
        klock(&lk);
        if ((b & PIPE_RMSG) && !(e->pipe->type & PIPE_TMSG)) st = ST_INVALID_PARAM; else e->mode = (u32)b & 3;
        kunlock(&lk);
        kobj_unref(&e->x.h);
        return st;
    case KP_INFO: {      /* type, state, out quota, in quota, max instances, instances, server side?, the other end's process */
        if (!(e = end_get(a))) return ST_INVALID_HANDLE;
        klock(&lk);
        pipe *pp = e->pipe;
        u32 o[8] = { pp->type | (e->side ? 0 : 1), e->mode, pp->d[e->side].quota, pp->d[!e->side].quota, pp->nm ? pp->nm->max : 1, pp->nm ? pp->nm->n : 1,
                     (u32)pp->state, pp->end[!e->side] ? pp->end[!e->side]->pid : 0 };
        kunlock(&lk);
        kobj_unref(&e->x.h);
        return copy_to_user((void *)b, o, sizeof o) ? ST_ACCESS_VIOLATION : 0;
    }
    case KP_FLUSH:
        if (!(e = end_get(a))) return ST_INVALID_HANDLE;
        while (!st) {
            klock(&lk);
            int empty = !e->pipe->d[e->side].head;
            kunlock(&lk);
            if (empty) break;
            if (current_thread()->terminating) st = ST_CANCELLED;
            sleep_ms(1);
        }
        kobj_unref(&e->x.h);
        return st;
    case KP_NAME: {
        if (!(e = end_get(a))) return ST_INVALID_HANDLE;
        char n[256] = "";
        klock(&lk);
        if (e->pipe->nm) strcpy(n, e->pipe->nm->name);
        kunlock(&lk);
        kobj_unref(&e->x.h);
        return strlen(n) + 1 > c ? 0xC0000023u : copy_to_user((void *)b, n, strlen(n) + 1) ? ST_ACCESS_VIOLATION : 0;
    }
    }
    return ST_INVALID_PARAM;
}

/* A thread (tid) or a whole process (tid 0) ends: requests it made on ends that others share go too. */
void pipe_cancel_owner(process_t *p, u32 tid)
{
    if (!all_ends) return;
    klock(&lk);
    for (pend *e = all_ends; e; e = e->next)
        if (!(tid && e->x.port)) cancel_side(e->pipe, e->side, p, 0, tid);     /* (those that report to a port go on when their thread ends) */
    kunlock(&lk);
}
