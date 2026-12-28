/*
 * kio.c - asynchronous I/O and what goes with it (system calls 0x1F00..,
 * kio_abi.h):
 *
 *   - requests (kirp): ReadFile / WriteFile / ConnectNamedPipe on anything in
 *     the handle table that has io_ops - disk files (fs/win32/files_sys.c),
 *     pipes (pipe.c). A handle opened with FILE_FLAG_OVERLAPPED gets
 *     STATUS_PENDING when the request has to wait; otherwise the thread
 *     waits here. A finished request writes the IO_STATUS_BLOCK (the first
 *     half of an OVERLAPPED), sets its event, and queues a completion routine
 *     or a packet to the handle's completion port;
 *   - I/O completion ports;
 *   - waitable timers (1 ms resolution), user APCs, alertable waits,
 *     SignalObjectAndWait;
 *   - GetThreadContext / SetThreadContext of a suspended thread;
 *   - memory of other processes; CreateProcess.
 */
#include "kio.h"

#define ERR (~0ull)
static process_t *P(void) { return current_process(); }

static const struct { u32 win32, status; } err_map[] = {
    { 0, 0 }, { 2, 0xC0000034u }, { 3, 0xC000003Au }, { 4, 0xC000011Fu }, { 5, ST_ACCESS_DENIED }, { 6, ST_INVALID_HANDLE }, { 8, ST_NO_MEMORY },
    { 15, 0xC0000033u }, { 17, 0xC00000D4u }, { 19, 0xC00000A2u }, { 30, 0xC0000185u }, { 31, 0xC0000001u }, { 32, 0xC0000043u }, { 33, 0xC0000054u }, { 38, ST_END_OF_FILE },
    { 50, ST_THREAD_NOT_READY }, { 80, 0xC0000035u }, { 87, ST_INVALID_PARAM }, { 109, 0xC000014Bu }, { 112, 0xC000007Fu }, { 123, 0xC0000033u },
    { 131, ST_INVALID_PARAM }, { 145, 0xC0000101u }, { 183, 0xC0000035u }, { 206, 0xC0000106u }, { 232, 0xC00000B1u }, { 267, 0xC0000103u },
    { 995, ST_CANCELLED }, { 997, ST_PENDING }, { 998, ST_ACCESS_VIOLATION }, { 1392, 0xC0000102u },
};
u32 kio_from_win32(u32 e)
{
    for (unsigned i = 0; i < sizeof err_map / sizeof err_map[0]; i++) if (err_map[i].win32 == e) return err_map[i].status;
    return 0xC0070000u | e;
}

/* ---- completion ports --------------------------------------------------------- */
typedef struct kpacket { struct kpacket *next; kio_packet k; } kpacket;
typedef struct kport { kobj h; kpacket *first, *last; } kport;

void kport_free(kobj *o)
{
    kport *pt = (kport *)o;
    while (pt->first) { kpacket *k = pt->first; pt->first = k->next; kfree(k); }
    kfree(pt);
}
void kport_post(kport *pt, u64 key, u64 ctx, u32 status, u64 info)
{
    kpacket *k = kzalloc(sizeof *k);
    if (!k) return;
    k->k = (kio_packet){ key, ctx, status, info };
    u64 fl = spin_lock_irqsave(&sched_lock);
    if (pt->last) pt->last->next = k; else pt->first = k;
    pt->last = k;
    pt->h.signaled = 1;
    kobj_signal(&pt->h);
    spin_unlock_irqrestore(&sched_lock, fl);
}
kport *kport_get(u64 h) { return (kport *)handle_get(P(), h, OBJ_PORT); }

static u64 sys_port_create(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kport *pt = kzalloc(sizeof *pt);
    if (!pt) return 0;
    obj_init(&pt->h, OBJ_PORT);
    u64 h = handle_add(P(), &pt->h);
    kobj_unref(&pt->h);
    return h;
}
static u64 sys_port_assoc(u64 h, u64 port, u64 key, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    kobj_ext *o = (kobj_ext *)handle_get(P(), h, OBJ_EXT);
    kport *pt = kport_get(port);
    u32 r = !o || !pt ? ST_INVALID_HANDLE : !o->io || !o->async ? ST_INVALID_PARAM : 0;
    if (!r) {
        u64 fl = spin_lock_irqsave(&sched_lock);
        if (o->port) r = ST_INVALID_PARAM;                    /* once per file object */
        else { o->port_key = key; o->port = pt; pt = NULL; }
        spin_unlock_irqrestore(&sched_lock, fl);
    }
    if (o) kobj_unref(&o->h);
    if (pt) kobj_unref(&pt->h);
    return r;
}
static u64 sys_port_post(u64 port, u64 key, u64 ctx, u64 status, u64 info, u64 a6)
{
    (void)a6;
    kport *pt = kport_get(port);
    if (!pt) return ST_INVALID_HANDLE;
    kport_post(pt, key, ctx, (u32)status, info);
    kobj_unref(&pt->h);
    return 0;
}
static u64 sys_port_get(u64 port, u64 out, u64 max, u64 timeout, u64 alertable, u64 ugot)
{
    kport *pt = kport_get(port);
    if (!pt) return ST_INVALID_HANDLE;
    thread_t *t = current_thread();
    u64 end = timeout == ~0ull ? 0 : g_ticks + timeout + 1;
    u32 n = 0, r = 0;
    if (!max) r = ST_INVALID_PARAM;
    while (!r && !n) {
        for (; n < max && n < 1024; n++) {
            u64 fl = spin_lock_irqsave(&sched_lock);
            kpacket *k = pt->first;
            if (k) { pt->first = k->next; if (!k->next) pt->last = NULL; }
            pt->h.signaled = pt->first != NULL;
            spin_unlock_irqrestore(&sched_lock, fl);
            if (!k) break;
            int bad = copy_to_user((kio_packet *)out + n, &k->k, sizeof k->k);
            kfree(k);
            if (bad) { r = ST_ACCESS_VIOLATION; break; }
        }
        if (n || r) break;
        kobj *o = &pt->h;
        t->alertable = alertable != 0;
        u32 w = kwait_multiple(&o, 1, 0, timeout == ~0ull ? KWAIT_INFINITE : !timeout || g_ticks >= end ? 0 : end - g_ticks);
        t->alertable = 0;
        if (w == WAIT_TIMEOUT) r = ST_TIMEOUT;
        else if (w == WAIT_APC) r = ST_USER_APC;
        else if (w != WAIT_OBJECT_0) r = ST_CANCELLED;
    }
    kobj_unref(&pt->h);
    if (!r && copy_to_user((void *)ugot, &n, 4)) r = ST_ACCESS_VIOLATION;
    return r;
}
static u64 sys_modes(u64 h, u64 modes, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kobj_ext *o = (kobj_ext *)handle_get(P(), h, OBJ_EXT);
    if (!o || !o->io) { if (o) kobj_unref(&o->h); return ST_INVALID_HANDLE; }
    o->port_modes |= (u32)modes & 3;
    kobj_unref(&o->h);
    return 0;
}

/* ---- requests ------------------------------------------------------------------ */
static void file_signal(kobj_ext *o, int on)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    o->h.signaled = on;
    if (on) kobj_signal(&o->h);
    spin_unlock_irqrestore(&sched_lock, fl);
}

static void irp_free(kirp *q)
{
    if (q->event) kobj_unref((kobj *)q->event);
    if (q->apc_thread) kobj_unref(&q->apc_thread->h);
    if (q->p) kobj_unref(&q->p->h);
    kfree(q->priv);
    kfree(q);
}

/* IO_STATUS_BLOCK (and the beginning of OVERLAPPED) is two pointer-sized words: 32 bits each in a 32-bit program. */
u32 iosb_word(process_t *p) { return p->wow ? 4 : 8; }

/* Tell the program: status block, event, completion routine or port. at_once: rw itself finished it. */
static void irp_report(kirp *q, u32 status, u64 info, int at_once)
{
    if (q->iosb) {                                            /* the count first: a program may poll the status */
        u64 st = status;
        u32 w = iosb_word(q->p);
        uvm_copy(q->p, q->iosb + w, &info, w, 1);
        uvm_copy(q->p, q->iosb, &st, w, 1);
    }
    file_signal(q->file, 1);
    if (q->event) kevent_set(q->event);
    if (q->apc) thread_queue_apc(q->apc_thread, q->apc, q->ctx, q->iosb, 0);
    else if (q->file->port && q->ctx && !(at_once && !(status >> 30) && (q->file->port_modes & 1)))    /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS */
        kport_post(q->file->port, q->file->port_key, q->ctx, status, info);
}

void kio_finish(kirp *q, u32 status, u64 info)
{
    q->status = status; q->info = info;
    if (q->sync) { kevent_set(&q->wait); return; }   /* its thread goes on in sys_io */
    irp_report(q, status, info, 0);
    irp_free(q);
}

static u64 sys_io(u64 ureq, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kio_req r;
    if (copy_from_user(&r, (void *)ureq, sizeof r)) return ST_ACCESS_VIOLATION;
    kobj_ext *o = (kobj_ext *)handle_get(P(), r.h, OBJ_EXT);
    if (!o) return ST_INVALID_HANDLE;
    if (!o->io || r.op > (o->io->max_op ? o->io->max_op : KIO_LISTEN)) { kobj_unref(&o->h); return ST_TYPE_MISMATCH; }
    kirp *q = kzalloc(sizeof *q);
    if (!q) { kobj_unref(&o->h); return ST_NO_MEMORY; }
    u32 st = 0;
    q->p = P(); kobj_ref(&q->p->h);
    q->tid = current_tid();
    q->file = o;
    q->buf = r.buf; q->len = r.len; q->off = r.off; q->op = r.op;
    q->iosb = r.iosb; q->ctx = r.ctx; q->apc = r.apc;
    q->sync = !o->async;
    kevent_init(&q->wait, 1, 0);
    if (r.apc) { q->apc_thread = current_thread(); kobj_ref(&q->apc_thread->h); }
    if (r.event && !(q->event = (kevent_t *)handle_get(P(), r.event, OBJ_EVENT))) st = ST_INVALID_HANDLE;
    if (!st && r.iosb && !user_ok((void *)r.iosb, 2 * iosb_word(P()), 1)) st = ST_ACCESS_VIOLATION;
    if (!st && r.len && r.op < KIO_LISTEN && !user_ok((void *)r.buf, r.len < 4096 ? r.len : 1, r.op == KIO_READ)) st = ST_ACCESS_VIOLATION;   /* (all of it: when it is copied) */
    if (st) { irp_free(q); kobj_unref(&o->h); return st; }
    if (q->event) kevent_reset(q->event);
    if (o->async) file_signal(o, 0);
    int sync = q->sync;
    st = o->io->rw(o, q);                                     /* (with ST_PENDING q may be gone already, unless sync) */
    if (st == ST_PENDING && sync) {
        while (!q->wait.signaled) {
            if (kevent_wait(&q->wait, KWAIT_INFINITE) >= 0) continue;
            o->io->cancel(o, q->p, 0, q->tid);                /* the thread is being ended: it must not leave a request behind */
            if (!q->wait.signaled) kthread_yield();
        }
        u64 fl = spin_lock_irqsave(&sched_lock);              /* (kevent_set in kio_finish has let go of q->wait) */
        spin_unlock_irqrestore(&sched_lock, fl);
        st = q->status;
    }
    if (st != ST_PENDING) {
        if ((st >> 30) != 3) irp_report(q, st, q->info, 1);   /* an error is only returned */
        else if (sync && q->iosb) { u32 w = iosb_word(q->p); u64 s = st; copy_to_user((void *)q->iosb, &s, w); copy_to_user((void *)(q->iosb + w), &q->info, w); }
        if (o->async) file_signal(o, 1);
        irp_free(q);
    }
    kobj_unref(&o->h);
    return st;
}

static u64 sys_cancel(u64 h, u64 iosb, u64 mine, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    kobj_ext *o = (kobj_ext *)handle_get(P(), h, OBJ_EXT);
    if (!o) return ST_INVALID_HANDLE;
    u32 n = o->io && o->io->cancel ? o->io->cancel(o, P(), iosb, mine ? current_tid() : 0) : 0;
    kobj_unref(&o->h);
    return n ? 0 : ST_NOT_FOUND;
}

void sockobj_cancel_owner(process_t *p, u32 tid) __attribute__((weak));      /* drivers/net */
void kio_thread_exit(thread_t *t, int last)
{
    pipe_cancel_owner(t->proc, last ? 0 : t->tid);
    if (sockobj_cancel_owner) sockobj_cancel_owner(t->proc, last ? 0 : t->tid);
}

/* ---- waitable timers -------------------------------------------------------------- */
typedef struct ktimer {
    kevent_t e;                              /* type OBJ_TIMER; first */
    struct ktimer *next;                     /* in active */
    int active;
    u64 due, period;                         /* ticks (ms) */
    u64 fn, arg, when;                       /* completion routine; when: the FILETIME it was due */
    thread_t *t;
} ktimer;
static ktimer *active;                       /* sched_lock */

static void timer_stop(ktimer *x)            /* sched_lock held */
{
    if (!x->active) return;
    for (ktimer **pp = &active; *pp; pp = &(*pp)->next) if (*pp == x) { *pp = x->next; break; }
    x->active = 0;
}
void ktimer_free(kobj *o)
{
    ktimer *x = (ktimer *)o;
    u64 fl = spin_lock_irqsave(&sched_lock);
    timer_stop(x);
    spin_unlock_irqrestore(&sched_lock, fl);
    if (x->t) kobj_unref(&x->t->h);
    kfree(x);
}

void kio_tick(void)
{
    if (!active) return;
    for (int guard = 0; guard < 4096; guard++) {
        spin_lock(&sched_lock);
        ktimer *x = active;
        while (x && x->due > g_ticks) x = x->next;
        if (!x) { spin_unlock(&sched_lock); return; }
        x->e.signaled = 1;
        kobj_signal((kobj *)&x->e);
        if (x->period) { x->due += x->period; if (x->due <= g_ticks) x->due = g_ticks + x->period; }
        else timer_stop(x);
        thread_t *t = x->fn ? x->t : NULL;
        u64 fn = x->fn, arg = x->arg, when = x->when;
        if (t) kobj_ref(&t->h);
        spin_unlock(&sched_lock);
        if (t) { thread_queue_apc(t, fn, arg, (u32)when, when >> 32); kobj_unref(&t->h); }
    }
}

static u64 sys_timer(u64 op, u64 a, u64 due, u64 period, u64 fn, u64 arg)
{
    if (op == KT_CREATE) {
        ktimer *x = kzalloc(sizeof *x);
        if (!x) return 0;
        kevent_init(&x->e, a != 0, 0);
        x->e.type = OBJ_TIMER;
        u64 h = handle_add(P(), (kobj *)&x->e);
        kobj_unref((kobj *)&x->e);
        return h;
    }
    ktimer *x = (ktimer *)handle_get(P(), a, OBJ_TIMER);
    if (!x) return ST_INVALID_HANDLE;
    u64 now = filetime_now(), ticks = 0;
    if ((s64)due < 0) { ticks = (u64)(-(s64)due + 9999) / 10000; now += (u64)-(s64)due; }     /* relative */
    else if (due > now) { ticks = (due - now + 9999) / 10000; now = due; }
    thread_t *old, *me = op == KT_SET && fn ? current_thread() : NULL;
    if (me) kobj_ref(&me->h);
    u64 fl = spin_lock_irqsave(&sched_lock);
    timer_stop(x);
    old = x->t; x->t = me; x->fn = me ? fn : 0; x->arg = arg; x->when = now;
    if (op == KT_SET) {
        x->e.signaled = 0;
        x->period = (u32)period;
        x->due = g_ticks + ticks + (ticks != 0);              /* (never early: the tick we are in counts for nothing) */
        x->active = 1; x->next = active; active = x;
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    if (old) kobj_unref(&old->h);
    kobj_unref((kobj *)&x->e);
    return 0;
}

/* ---- APCs and waiting ------------------------------------------------------------------ */
static u64 sys_apc_queue(u64 h, u64 fn, u64 a, u64 b, u64 c, u64 a6)
{
    (void)a6;
    thread_t *t = (thread_t *)handle_get(P(), h, OBJ_THREAD);
    if (!t) return ST_INVALID_HANDLE;
    int r = t->proc != P() ? -1 : thread_queue_apc(t, fn, a, b, c);
    kobj_unref(&t->h);
    return r ? 0xC0000001u : 0;
}
static u64 sys_apc_next(u64 out, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    u64 v[4];
    if (!thread_take_apc(v)) return 0;
    return copy_to_user((void *)out, v, sizeof v) ? 0 : 1;
}
/* The console's input handle can be waited for: signalled while something typed waits (console.c). */
extern kevent_t con_in_ready;
kevent_t *conhost_input_event(void) __attribute__((weak));
static u64 sys_wait2(u64 n, u64 uh, u64 all, u64 timeout, u64 alertable, u64 sig)
{
    u64 hs[64];
    kobj *objs[64];
    thread_t *t = current_thread();
    if (n > 64 || (n && copy_from_user(hs, (void *)uh, n * 8) < 0)) return WAIT_FAILED;
    for (u64 i = 0; i < n; i++) {
        objs[i] = hs[i] == 0x100 ? (kobj *)(conhost_input_event ? conhost_input_event() : &con_in_ready) : handle_get(P(), hs[i], 0);
        if (hs[i] == 0x100) kobj_ref(objs[i]);
        else if (objs[i] && !(handle_access(P(), hs[i]) & 0x100000)) { kobj_unref(objs[i]); objs[i] = NULL; }   /* SYNCHRONIZE */
        if (!objs[i]) { while (i--) kobj_unref(objs[i]); return WAIT_FAILED; }
    }
    if (sig) {                                                /* SignalObjectAndWait */
        kobj *o = handle_get(P(), sig, 0);
        int bad = !o;
        s32 prev;
        if (o && o->type == OBJ_EVENT) kevent_set((kevent_t *)o);
        else if (o && o->type == OBJ_MUTEX) bad = kmutex_release((kmutex *)o) != 0;
        else if (o && o->type == OBJ_SEMAPHORE) bad = ksem_release((ksem *)o, 1, &prev) != 0;
        else bad = 1;
        if (o) kobj_unref(o);
        if (bad) { for (u64 i = 0; i < n; i++) kobj_unref(objs[i]); return WAIT_FAILED; }
    }
    kevent_t never;
    if (!n) { kevent_init(&never, 1, 0); objs[0] = (kobj *)&never; }      /* SleepEx */
    t->alertable = alertable != 0;
    u32 r = kwait_multiple(objs, n ? (int)n : 1, (int)all, timeout == ~0ull ? KWAIT_INFINITE : timeout);
    t->alertable = 0;
    for (u64 i = 0; i < n; i++) kobj_unref(objs[i]);
    return r == WAIT_KILLED ? WAIT_FAILED : r;
}

/* NtAlertThreadByThreadId / NtWaitForAlertByThreadId: one bit per thread */
static u64 sys_alert(u64 op, u64 a, u64 timeout, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    thread_t *t = current_thread();
    u64 fl = spin_lock_irqsave(&sched_lock);
    u32 r = ST_INVALID_PARAM;
    if (op == 0) {
        for (thread_t *x = all_threads; x; x = x->next_all)
            if (x->tid == (u32)a && x->proc == t->proc) {
                x->alerted = 1;
                if (x->alert_wait && x->state == T_BLOCKED) sched_ready(x);
                r = 0;
                break;
            }
    } else {
        u64 end = timeout == ~0ull ? 0 : g_ticks + timeout + 1;
        t->alert_wait = 1;
        while (!t->alerted && !t->terminating && !(end && g_ticks >= end)) { t->state = T_BLOCKED; t->wake_time = end; schedule(); t->wake_time = 0; }
        t->alert_wait = 0;
        r = t->alerted ? 0x101u : ST_TIMEOUT;                 /* STATUS_ALERTED */
        t->alerted = 0;
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return r;
}

/* ---- thread contexts ---------------------------------------------------------------------- */
#define CTX_CONTROL 1
#define CTX_INTEGER 2
#define CTX_SEGMENTS 4
#define CTX_FLOAT   8
void wow_context_get(thread_t *t, CONTEXT32 *c);          /* wow.c */
void wow_context_set(thread_t *t, const CONTEXT32 *c);
static u64 sys_context(u64 h, u64 set, u64 uctx, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    thread_t *t = (thread_t *)handle_get(P(), h, OBJ_THREAD);
    if (!t) return ST_INVALID_HANDLE;
    CONTEXT_ *c = kmalloc(sizeof *c);
    int w32 = (set & 2) != 0;
    size_t csize = w32 ? sizeof(CONTEXT32) : sizeof *c;
    set &= 1;
    u32 r = !c ? ST_NO_MEMORY : copy_from_user(c, (void *)uctx, csize) ? ST_ACCESS_VIOLATION : !(handle_access(P(), h) & (set ? 0x10 : 0x8)) ? ST_ACCESS_DENIED : 0;
    u64 end = tick_ms() + 1000, fl = 0;
    int spins = 0;
    /* A suspended thread stops on its way back to user mode (sched.c user_return_work); one that waits
     * in the kernel does not get that far, but its user registers are on its stack all the same. */
    while (!r) {
        fl = spin_lock_irqsave(&sched_lock);
        if (t == current_thread() || t->state != T_RUNNING) break;
        spin_unlock_irqrestore(&sched_lock, fl);
        if (tick_ms() > end || !t->suspend) r = 0xC0000001u;  /* it runs: there is no context to speak of */
        else if (++spins < 2000) cpu_relax(); else sleep_ms(1);
    }
    if (!r) {
        intr_frame *f = t->uframe;
        u8 *fx = t->ufx ? t->ufx : t->fpu;
        u32 fl2 = c->ContextFlags;
        if (t->state == T_DEAD || !f || !t->proc || t->proc->wow != w32) r = ST_INVALID_PARAM;
        else if (w32 && f->cs != USER_CS32) r = 0xC0000001u;  /* it is in 64-bit code of its own */
        else if (w32 && set) wow_context_set(t, (const CONTEXT32 *)c);
        else if (w32) wow_context_get(t, (CONTEXT32 *)c);
        else if (!set) {
            if (fl2 & CTX_CONTROL) { c->Rip = f->rip; c->Rsp = f->rsp; c->EFlags = (u32)f->rflags; c->SegCs = USER_CS; c->SegSs = USER_SS; }
            if (fl2 & CTX_INTEGER) {
                c->Rax = f->rax; c->Rcx = f->rcx; c->Rdx = f->rdx; c->Rbx = f->rbx; c->Rbp = f->rbp; c->Rsi = f->rsi; c->Rdi = f->rdi;
                c->R8 = f->r8; c->R9 = f->r9; c->R10 = f->r10; c->R11 = f->r11; c->R12 = f->r12; c->R13 = f->r13; c->R14 = f->r14; c->R15 = f->r15;
            }
            if (fl2 & CTX_SEGMENTS) c->SegDs = c->SegEs = c->SegFs = c->SegGs = USER_SS;
            if (fl2 & CTX_FLOAT) { memcpy(c->FltSave, fx, 512); c->MxCsr = *(u32 *)(fx + 24); }
            c->Dr0 = c->Dr1 = c->Dr2 = c->Dr3 = c->Dr6 = c->Dr7 = 0;
        } else {
            if ((fl2 & CTX_CONTROL) && (c->Rip >= USER_TOP || c->Rsp >= USER_TOP)) r = ST_INVALID_PARAM;
            else {
                if (fl2 & CTX_CONTROL) { f->rip = c->Rip; f->rsp = c->Rsp; f->rflags = (c->EFlags & 0x240DD5) | 0x202; }   /* CF PF AF ZF SF TF DF OF AC ID */
                if (fl2 & CTX_INTEGER) {
                    f->rax = c->Rax; f->rcx = c->Rcx; f->rdx = c->Rdx; f->rbx = c->Rbx; f->rbp = c->Rbp; f->rsi = c->Rsi; f->rdi = c->Rdi;
                    f->r8 = c->R8; f->r9 = c->R9; f->r10 = c->R10; f->r11 = c->R11; f->r12 = c->R12; f->r13 = c->R13; f->r14 = c->R14; f->r15 = c->R15;
                }
                if (fl2 & CTX_FLOAT) { memcpy(fx, c->FltSave, 512); *(u32 *)(fx + 24) = c->MxCsr & 0xFFFF; memset(fx + 416, 0, 96); }
                f->vector = VEC_SYSCALL_CTX;                  /* all registers count now: back with IRETQ, RAX is not the call's result */
            }
        }
        spin_unlock_irqrestore(&sched_lock, fl);
    }
    kobj_unref(&t->h);
    if (!r && !set && copy_to_user((void *)uctx, c, csize)) r = ST_ACCESS_VIOLATION;
    kfree(c);
    return r;
}

/* ---- handles --------------------------------------------------------------------------------- */
static u64 sys_handle(u64 h, u64 mask, u64 value, u64 uold, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    u32 old = 0;
    if (handle_flags(P(), h, (u32)mask & 3, (u32)value, &old)) return ST_INVALID_HANDLE;
    return uold && copy_to_user((void *)uold, &old, 4) ? ST_ACCESS_VIOLATION : 0;
}
static u64 sys_dup(u64 sproc, u64 h, u64 dproc, u64 uout, u64 options, u64 access)
{
    process_t *sp = (process_t *)handle_get(P(), sproc, OBJ_PROCESS);
    process_t *dp = dproc ? (process_t *)handle_get(P(), dproc, OBJ_PROCESS) : NULL;
    u32 r = !sp || (dproc && !dp) ? ST_INVALID_HANDLE : 0;
    if (!r && (!(handle_access(P(), sproc) & 0x40) || (dp && !(handle_access(P(), dproc) & 0x40)))) r = ST_ACCESS_DENIED;     /* PROCESS_DUP_HANDLE */
    kobj *o = r ? NULL : handle_get(sp, h, 0);
    if (!r && !o) r = ST_INVALID_HANDLE;
    if (!r && dp) {
        u32 have = handle_access(sp, h), want = (options & 2) || !(u32)access ? have : (u32)access & 0xF0000000u ? have : have & (u32)access;    /* DUPLICATE_SAME_ACCESS */
        u64 nh = handle_add_access(dp, o, want);
        if (!nh) r = 0xC000011Fu;                              /* STATUS_TOO_MANY_OPENED_FILES */
        else if (access >> 32) handle_flags(dp, nh, HF_INHERIT, HF_INHERIT, NULL);
        if (nh && uout && copy_to_user((void *)uout, &nh, 8)) { handle_close(dp, nh); r = ST_ACCESS_VIOLATION; }
    }
    if (o) kobj_unref(o);
    if (sp && (options & 1)) handle_close(sp, h);              /* DUPLICATE_CLOSE_SOURCE: also when it fails */
    if (sp) kobj_unref(&sp->h);
    if (dp) kobj_unref(&dp->h);
    return r;
}
static void null_destroy(kobj_ext *o);
static u64 sys_object(u64 h, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *o = handle_get(P(), h, 0);
    if (!o) return 0;
    u64 r = (u64)o->type << 32 | 1;
    if (o->type == OBJ_EXT && ((kobj_ext *)o)->destroy == null_destroy) r |= 2;     /* the null device */
    if (o->type == OBJ_PROCESS && ((process_t *)o)->wow) r |= 4;
    kobj_unref(o);
    return r;
}
static u64 sys_times(u64 h, u64 uout, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *o = handle_get(P(), h, 0);
    u64 v[4] = { 0, 0, 0, 0 }, boot0 = filetime_now() - tick_ms() * 10000;
    if (!o || (o->type != OBJ_THREAD && o->type != OBJ_PROCESS)) { if (o) kobj_unref(o); return ST_INVALID_HANDLE; }
    if (o->type == OBJ_THREAD) {
        thread_t *t = (thread_t *)o;
        v[0] = boot0 + t->start_ms * 10000; v[1] = t->end_ms ? boot0 + t->end_ms * 10000 : 0; v[3] = t->cpu_ms * 10000;
    } else {
        process_t *p = (process_t *)o;
        u64 cpu = p->cpu_ms;
        u64 fl = spin_lock_irqsave(&sched_lock);
        for (thread_t *t = all_threads; t; t = t->next_all) if (t->proc == p) cpu += t->cpu_ms;
        spin_unlock_irqrestore(&sched_lock, fl);
        v[0] = boot0 + p->start_ms * 10000; v[1] = p->end_ms ? boot0 + p->end_ms * 10000 : 0; v[3] = cpu * 10000;
    }
    kobj_unref(o);
    return copy_to_user((void *)uout, v, sizeof v) ? ST_ACCESS_VIOLATION : 0;
}

/* ---- memory of processes --------------------------------------------------------------------------- */
int image_path_at(process_t *p, u64 addr, char *out, size_t n);
/* An address the caller names in process p: the addresses of a 32-bit program are WOW_BASE + a for the kernel, and the
 * two processes need not be of the same kind. */
static u64 there(process_t *p, u64 a)
{
    if (p->wow && !(a >> 32)) return WOW_BASE + a;
    return P()->wow && !p->wow && a >= WOW_BASE && a < WOW_END ? a - WOW_BASE : a;
}
static u64 sys_memory(u64 h, u64 op, u64 a, u64 b, u64 c, u64 d)
{
    static const u32 need[] = { 0x10, 0x20, 0x8, 0x8, 0x8, 0x400, 0x400 };       /* PROCESS_VM_READ, VM_WRITE, VM_OPERATION, QUERY_INFORMATION */
    if (op > KM_PATH) return ST_INVALID_PARAM;
    process_t *p = (process_t *)handle_get(P(), h, OBJ_PROCESS);
    if (!p) return ST_INVALID_HANDLE;
    u32 acc = handle_access(P(), h), r = 0;
    if (!(acc & need[op]) && !(op >= KM_QUERY && (acc & 0x1000))) r = ST_ACCESS_DENIED;
    else if (p->exiting && p != P()) r = 0xC000010Au;          /* STATUS_PROCESS_IS_TERMINATING */
    else if (op != KM_ALLOC) a = there(p, a);
    if (r) { kobj_unref(&p->h); return r; }
    switch (op) {
    case KM_READ: case KM_WRITE: {
        u8 *k = kmalloc(16384);
        if (!k) { r = ST_NO_MEMORY; break; }
        for (u64 done = 0; done < c && !r; ) {
            u64 n = c - done < 16384 ? c - done : 16384;
            if (op == KM_WRITE) { if (copy_from_user(k, (u8 *)b + done, n)) r = ST_ACCESS_VIOLATION; else if (uvm_copy(p, a + done, k, n, 1)) r = 0x8000000Du; }
            else if (uvm_copy(p, a + done, k, n, 0)) r = 0x8000000Du;             /* STATUS_PARTIAL_COPY */
            else if (copy_to_user((u8 *)b + done, k, n)) r = ST_ACCESS_VIOLATION;
            done += n;
        }
        kfree(k);
        break;
    }
    case KM_ALLOC: {
        u64 at;
        if (copy_from_user(&at, (void *)a, 8)) { r = ST_ACCESS_VIOLATION; break; }
        if (at) at = there(p, at);
        u32 type = (u32)c;
        if (!at && (type & MEM_COMMIT)) type |= MEM_RESERVE;
        at = uvm_alloc(p, at, b, type, (u32)d, MEM_PRIVATE);
        if (!at) r = ST_NO_MEMORY;
        else { if (p->wow && !P()->wow) at -= WOW_BASE; if (copy_to_user((void *)a, &at, 8)) r = ST_ACCESS_VIOLATION; }
        break;
    }
    case KM_FREE: if (uvm_free(p, a, b, (u32)c) < 0) r = ST_INVALID_PARAM; break;
    case KM_PROTECT: {
        u32 old = 0;
        if (uvm_protect(p, a, b, (u32)c, &old) < 0) r = ST_INVALID_PARAM;
        else if (d && copy_to_user((void *)d, &old, 4)) r = ST_ACCESS_VIOLATION;
        break;
    }
    case KM_QUERY: {
        u8 m[48];
        if (uvm_query(p, a, m) < 0) r = ST_INVALID_PARAM;
        else if (p->wow && !P()->wow) { *(u64 *)m -= WOW_BASE; if (*(u64 *)(m + 8)) *(u64 *)(m + 8) -= WOW_BASE; }
        if (r) break;
        if (copy_to_user((void *)b, m, sizeof m)) r = ST_ACCESS_VIOLATION;
        break;
    }
    case KM_PATH: {
        char path[512];
        if (image_path_at(p, a, path, sizeof path)) r = ST_NOT_FOUND;
        else if (strlen(path) + 1 > c) r = 0xC0000023u;                           /* STATUS_BUFFER_TOO_SMALL */
        else if (copy_to_user((void *)b, path, strlen(path) + 1)) r = ST_ACCESS_VIOLATION;
        break;
    }
    }
    kobj_unref(&p->h);
    return r;
}

/* ---- CreateProcess ------------------------------------------------------------------------------------ */
u32 winfile_check_dir(const char *in, char *full, u32 size) __attribute__((weak));    /* fs/win32 */

static void *from_user(u64 u, u64 n, u32 max, u32 *err)          /* a kernel copy of n bytes (NULL if u is 0) */
{
    if (!u || *err) return NULL;
    if (n > max) { *err = 87; return NULL; }
    u8 *k = kmalloc(n + 2);
    if (!k) { *err = 8; return NULL; }
    if (n && copy_from_user(k, (void *)u, n)) { kfree(k); *err = 998; return NULL; }
    k[n] = k[n + 1] = 0;
    return k;
}
static char *str_from_user(u64 u, u32 max, u32 *err)
{
    if (!u || *err) return NULL;
    char *k = kmalloc(max);
    if (!k) { *err = 8; return NULL; }
    if (strncpy_from_user(k, (const char *)u, max) < 0) { kfree(k); *err = 998; return NULL; }
    return k;
}

static u64 sys_process(u64 ureq, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kio_process *r = kmalloc(sizeof *r);
    if (!r) return 8;
    u32 err = copy_from_user(r, (void *)ureq, sizeof *r) ? 998 : 0;
    if (err) { kfree(r); return err; }
    proc_args a;
    memset(&a, 0, sizeof a);
    void *cmd = from_user(r->cmd, (u64)r->cmd_len * 2, 65534, &err), *env = from_user(r->env, (u64)r->env_len * 2, 8u << 20, &err);
    char *app = str_from_user(r->app, 512, &err), *cwd = str_from_user(r->cwd, 512, &err), *full = NULL;
    void *hlist = from_user(r->hlist, (u64)r->n_hlist * 8, 65536, &err), *crt = from_user(r->crt, r->crt_len, 65535, &err);
    void *title = from_user(r->title, (u64)r->title_len * 2, 2048, &err);
    if (!err && cwd && winfile_check_dir) {
        full = kmalloc(1024);
        err = full ? winfile_check_dir(cwd, full, 260) : 8;
        if (err && err != 8) err = 267;                         /* ERROR_DIRECTORY */
    }
    if (!err && !app) err = 87;
    if (!err) {
        a.cmdline = app; a.app = app;
        a.wcmd = cmd; a.wcmd_len = r->cmd_len;
        a.env = env; a.env_len = r->env_len;
        a.cwd = full;
        a.suspended = (r->flags & 4) != 0; a.create_flags = r->flags;
        a.inherit = r->inherit != 0; a.creator = P();
        a.use_std = r->use_std != 0; memcpy(a.std, r->std, sizeof a.std);
        a.hlist = hlist; a.n_hlist = r->n_hlist;
        a.crt = crt; a.crt_len = crt ? r->crt_len : 0;
        a.si_flags = r->si_flags; a.show = r->show;
        a.title = title; a.title_len = title ? r->title_len : 0;
        a.job = r->job ? job_of_handle(r->job) : NULL;
        if (r->job && !a.job) err = 6;
    }
    if (!err) {
        thread_t *t;
        process_t *np = process_create_full(&a, &t, &err);
        if (np) {
            np->parent = P();
            u64 out[4] = { handle_add(P(), &np->h), handle_add(P(), &t->h), np->pid, t->tid };
            kobj_unref(&np->h);
            kobj_unref(&t->h);
            err = 0;
            if (copy_to_user((u8 *)ureq + __builtin_offsetof(kio_process, out), out, sizeof out)) err = 998;
        } else if (!err) err = 8;
    }
    if (a.job) job_core_unref(a.job);
    kfree(cmd); kfree(env); kfree(app); kfree(cwd); kfree(full); kfree(hlist); kfree(crt); kfree(title); kfree(r);
    return err;
}

/* ---- the null device ---- */
static u32 null_rw(kobj_ext *o, kirp *q) { (void)o; q->info = q->op == KIO_WRITE ? q->len : 0; return q->op == KIO_READ && q->len ? ST_END_OF_FILE : 0; }
static u32 null_cancel(kobj_ext *o, process_t *p, u64 iosb, u32 tid) { (void)o; (void)p; (void)iosb; (void)tid; return 0; }
static const io_ops null_ops = { null_rw, null_cancel, 0 };
static void null_destroy(kobj_ext *o) { kfree(o); }
static u64 sys_null(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kobj_ext *o = kzalloc(sizeof *o);
    if (!o) return 0;
    obj_init(&o->h, OBJ_EXT);
    o->h.signaled = 1; o->destroy = null_destroy; o->io = &null_ops; o->async = 1;
    u64 h = handle_add(P(), &o->h);
    kobj_unref(&o->h);
    return h;
}

static u64 sys_pipe(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e) { return pipe_syscall(op, a, b, c, d, e); }
static u64 sys_job(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e) { return job_syscall(op, a, b, c, d, e); }

static int kio_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { KIO_IO, sys_io }, { KIO_CANCEL, sys_cancel }, { KIO_PORT_CREATE, sys_port_create }, { KIO_PORT_ASSOC, sys_port_assoc },
        { KIO_PORT_POST, sys_port_post }, { KIO_PORT_GET, sys_port_get }, { KIO_MODES, sys_modes }, { KIO_PIPE, sys_pipe },
        { KIO_TIMER, sys_timer }, { KIO_APC_QUEUE, sys_apc_queue }, { KIO_APC_NEXT, sys_apc_next }, { KIO_WAIT, sys_wait2 },
        { KIO_JOB, sys_job }, { KIO_CONTEXT, sys_context }, { KIO_PROCESS, sys_process }, { KIO_HANDLE, sys_handle },
        { KIO_MEMORY, sys_memory }, { KIO_DUP, sys_dup }, { KIO_OBJECT, sys_object }, { KIO_ALERT, sys_alert }, { KIO_TIMES, sys_times }, { KIO_NULL, sys_null },
    };
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) if (ksyscall_register(tab[i].nr, tab[i].fn)) return -1;
    return 0;
}
static driver_t kio_driver = { "kio", kio_init, NULL };
KAPI_DRIVER(kio_driver);
