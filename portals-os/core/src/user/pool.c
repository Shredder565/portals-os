/*
 * pool.c - kernel32: the thread pool (CreateThreadpoolWork / Timer / Wait /
 * Io, TrySubmitThreadpoolCallback, QueueUserWorkItem,
 * RegisterWaitForSingleObject, timer queues) and fibers.
 *
 * Pool: one queue of callbacks for the process, worker threads that are made
 * when callbacks wait and nobody is idle (at most 64; one that has had
 * nothing to do for 15 s ends), and one "watcher" thread that sleeps for all
 * timers and registered waits together - KWAIT on up to 63 handles, more
 * watchers when there are more - and queues their callbacks when they are
 * due. An I/O object has its own completion port thread.
 *
 * Fibers: a stack, the registers a call must keep (sys.S-style switch in
 * the asm below), the stack limits in the TEB and the fiber-local data.
 */
#include "kio.h"

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }

/* ==== the pool ==================================================================== */
enum { K_WORK, K_TIMER, K_WAIT, K_SIMPLE, K_IO, K_ITEM, K_WAITREG, K_TQTIMER };
typedef struct env {                      /* TP_CALLBACK_ENVIRON */
    u32 Version, pad;
    void *Pool; struct cgroup *CleanupGroup; void (WINAPI *CleanupCancel)(void *, void *); void *RaceDll, *ActCtx;
    void (WINAPI *Finalize)(void *, void *); u32 Flags;
} env;
typedef struct tpo {                      /* TP_WORK, TP_TIMER, TP_WAIT, TP_IO, a registered wait, a queue timer */
    int kind;
    void *fn, *ctx;
    env e;
    volatile u32 busy;                    /* callbacks queued or running; futex */
    volatile u32 queued;                  /* queued only (they can be cancelled) */
    int closed;                           /* free it when busy is 0 */
    /* timers and waits (watch_lock) */
    struct tpo *next;                     /* in watched */
    int watched, once;
    HANDLE h;
    u64 due, period;                      /* tick_ms; due ~0: never */
    u32 timeout;                          /* RegisterWait: again after each wait */
    HANDLE port; volatile u32 pending_io; /* TP_IO */
    struct cgroup *g; struct tpo *gnext;
    HANDLE done_event;
} tpo;
typedef struct cgroup { ulock_t lk; tpo *first; } cgroup;
typedef struct item { struct item *next; tpo *o; void *fn, *ctx; int kind; u32 result; kio_packet io; env e; } item;
typedef struct instance { item *it; void *free_lib; HANDLE set_event, release_sem, release_mutex; u32 sem_count; void *leave_cs; } instance;

static ulock_t q_lock;
static item *q_first, *q_last;
static volatile u32 q_seq;                /* futex of the idle workers */
static int n_workers, n_idle;
#define MAX_WORKERS 64

static HANDLE new_thread(void *fn, void *arg)
{
    u32 tid;
    return (HANDLE)sys_create_thread(U(fn), U(arg), 1u << 20, U(0), &tid);
}

static void busy_end(tpo *o)
{
    if (__atomic_sub_fetch(&o->busy, 1, __ATOMIC_SEQ_CST)) return;
    sys_futex_wake(&o->busy, 1);
    if (o->closed) { HANDLE ev = o->done_event; proc_free(o); if (ev) sys_event_op(U(ev), 0); }
}

static void after_callback(instance *in)
{
    typedef BOOL (WINAPI *cs_fn)(void *);
    if (in->leave_cs) ((cs_fn)find_export(find_dll("kernel32.dll"), "LeaveCriticalSection"))(in->leave_cs);
    if (in->release_mutex) sys_release_mutex(U(in->release_mutex));
    if (in->release_sem) sys_release_sem(U(in->release_sem), in->sem_count, NULL);
    if (in->set_event) sys_event_op(U(in->set_event), 0);
    if (in->free_lib) ((cs_fn)find_export(find_dll("kernel32.dll"), "FreeLibrary"))(in->free_lib);
}

static void run(item *it)
{
    instance in;
    memset(&in, 0, sizeof in);
    in.it = it;
    tpo *o = it->o;
    if (o) __atomic_sub_fetch(&o->queued, 1, __ATOMIC_SEQ_CST);
    switch (it->kind) {
    case K_SIMPLE: ((void (WINAPI *)(void *, void *))it->fn)(&in, it->ctx); break;
    case K_WORK: case K_TIMER: ((void (WINAPI *)(void *, void *, void *))it->fn)(&in, it->ctx, o); break;
    case K_WAIT: ((void (WINAPI *)(void *, void *, void *, u64))it->fn)(&in, it->ctx, o, it->result); break;
    case K_IO: ((void (WINAPI *)(void *, void *, void *, u32, u64, void *))it->fn)(&in, it->ctx, (void *)it->io.ctx, kio_status_error((u32)it->io.status), it->io.info, o); break;
    case K_ITEM: ((u32 (WINAPI *)(void *))it->fn)(it->ctx); break;
    case K_WAITREG: case K_TQTIMER: ((void (WINAPI *)(void *, u8))it->fn)(it->ctx, (u8)it->result); break;     /* WAITORTIMERCALLBACK(ctx, timed out) */
    }
    if (it->e.Finalize) it->e.Finalize(&in, it->ctx);
    after_callback(&in);
    if (o) busy_end(o);
    proc_free(it);
}

static u32 WINAPI worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulock(&q_lock);
        item *it = q_first;
        if (it) { q_first = it->next; if (!q_first) q_last = NULL; uunlock(&q_lock); run(it); continue; }
        u32 seq = q_seq;
        n_idle++;
        uunlock(&q_lock);
        u64 woken = sys_futex_wait(&q_seq, seq, 4, 15000);
        ulock(&q_lock);
        n_idle--;
        if (!woken && !q_first) { n_workers--; uunlock(&q_lock); return 0; }
        uunlock(&q_lock);
    }
}

static int enqueue(item *it)
{
    int make = 0;
    if (it->o) { __atomic_add_fetch(&it->o->busy, 1, __ATOMIC_SEQ_CST); __atomic_add_fetch(&it->o->queued, 1, __ATOMIC_SEQ_CST); }
    ulock(&q_lock);
    it->next = NULL;
    int waiting = 0;
    for (item *i = q_first; i; i = i->next) waiting++;
    if (q_last) q_last->next = it; else q_first = it;
    q_last = it;
    q_seq++;
    if (waiting >= n_idle && n_workers < MAX_WORKERS) { n_workers++; make = 1; }
    uunlock(&q_lock);
    sys_futex_wake(&q_seq, 0);
    if (make) {
        HANDLE h = new_thread(worker, NULL);
        if (h) sys_close(U(h)); else { ulock(&q_lock); n_workers--; uunlock(&q_lock); }
    }
    return 1;
}
static int submit(tpo *o, int kind, void *fn, void *ctx, u32 result, const env *e)
{
    item *it = proc_alloc(sizeof *it);
    if (!it) { set_err(8); return 0; }
    memset(it, 0, sizeof *it);
    it->o = o; it->kind = kind; it->fn = fn; it->ctx = ctx; it->result = result;
    if (e && kind == K_SIMPLE) it->e = *e;
    return enqueue(it);
}

/* Take o's callbacks that did not start out of the queue. */
static void cancel_queued(tpo *o)
{
    ulock(&q_lock);
    item *gone = NULL, *last = NULL;
    for (item **pp = &q_first; *pp; ) {
        item *it = *pp;
        if (it->o != o) { last = it; pp = &it->next; continue; }
        *pp = it->next;
        it->next = gone; gone = it;
    }
    q_last = last;
    uunlock(&q_lock);
    while (gone) { item *it = gone; gone = it->next; proc_free(it); __atomic_sub_fetch(&o->queued, 1, __ATOMIC_SEQ_CST); busy_end(o); }
}
static void wait_idle(tpo *o, int cancel)
{
    if (cancel) cancel_queued(o);
    for (u32 b; (b = o->busy) != 0; ) sys_futex_wait(&o->busy, b, 4, 0xFFFFFFFF);
}

/* ---- the watchers: timers and waits ------------------------------------------------ */
#define PER_WATCHER 63
typedef struct watcher { struct watcher *next; tpo *first; int n; HANDLE wake; } watcher;
static ulock_t watch_lock;
static watcher *watchers;

static u32 WINAPI watch(void *arg)
{
    watcher *w = arg;
    for (;;) {
        u64 hs[PER_WATCHER + 1], now = tick_ms(), next = ~0ull;
        tpo *os[PER_WATCHER + 1];
        u32 n = 1;
        hs[0] = U(w->wake);
        ulock(&watch_lock);
        for (tpo **pp = &w->first; *pp; ) {
            tpo *o = *pp;
            if (o->due <= now) {                               /* a timer, or a wait that timed out */
                if (o->kind == K_TIMER || o->kind == K_TQTIMER) {
                    if (o->period) { o->due += o->period; if (o->due <= now) o->due = now + o->period; }
                    else { *pp = o->next; o->watched = 0; w->n--; }
                    submit(o, o->kind, o->fn, o->ctx, 1, NULL);
                    if (!o->watched) continue;
                } else {
                    if (o->once) { *pp = o->next; o->watched = 0; w->n--; }
                    else o->due = now + o->timeout;
                    submit(o, o->kind, o->fn, o->ctx, o->kind == K_WAITREG ? 1 : 258, NULL);
                    if (!o->watched) continue;
                }
            }
            if (o->due < next) next = o->due;
            if (o->h && n <= PER_WATCHER) { os[n] = o; hs[n++] = U(o->h); }
            pp = &o->next;
        }
        uunlock(&watch_lock);
        u64 r = kio_wait(n, hs, 0, next == ~0ull ? 0xFFFFFFFFu : next - now > 0x7FFFFFFF ? 0x7FFFFFFF : (u32)(next - now), 0, 0);
        u32 i = r < n ? (u32)r : r >= 0x80 && r < 0x80 + n ? (u32)r - 0x80 : 0;
        if (!i) { if (r == 0xFFFFFFFF) sys_sleep(1); continue; }   /* woken to look again, or nothing (a handle was closed: Unregister follows) */
        ulock(&watch_lock);
        for (tpo **pp = &w->first; *pp; pp = &(*pp)->next)
            if (*pp == os[i]) {
                tpo *o = *pp;
                if (o->once) { *pp = o->next; o->watched = 0; w->n--; }
                else if (o->timeout != 0xFFFFFFFFu) o->due = tick_ms() + o->timeout;
                submit(o, o->kind, o->fn, o->ctx, 0, NULL);
                break;
            }
        uunlock(&watch_lock);
    }
    return 0;
}
static void watch_remove(tpo *o)                               /* watch_lock held */
{
    if (!o->watched) return;
    for (watcher *w = watchers; w; w = w->next)
        for (tpo **pp = &w->first; *pp; pp = &(*pp)->next)
            if (*pp == o) { *pp = o->next; o->watched = 0; w->n--; if (o->h) sys_event_op(U(w->wake), 0); return; }
}
static int watch_add(tpo *o)                                   /* watch_lock held */
{
    watcher *w = watchers;
    while (w && w->n >= PER_WATCHER) w = w->next;
    if (!w) {
        w = proc_alloc(sizeof *w);
        if (!w) return 0;
        memset(w, 0, sizeof *w);
        w->wake = (HANDLE)sys_create_event(0, 0);
        HANDLE t = w->wake ? new_thread(watch, w) : NULL;
        if (!t) { if (w->wake) sys_close(U(w->wake)); proc_free(w); return 0; }
        sys_close(U(t));
        w->next = watchers; watchers = w;
    }
    o->next = w->first; w->first = o; o->watched = 1; w->n++;
    sys_event_op(U(w->wake), 0);
    return 1;
}
static u64 due_of(const s64 *ft)                               /* FILETIME, negative: relative -> tick_ms */
{
    u64 now = tick_ms();
    if (*ft <= 0) return now + (u64)(-*ft + 9999) / 10000;
    s64 d = *ft - (s64)filetime_now();
    return d > 0 ? now + (u64)(d + 9999) / 10000 : now;
}

/* ---- objects -------------------------------------------------------------------------- */
static tpo *obj_new(int kind, void *fn, void *ctx, const env *e)
{
    tpo *o = proc_alloc(sizeof *o);
    if (!o) { set_err(8); return NULL; }
    memset(o, 0, sizeof *o);
    o->kind = kind; o->fn = fn; o->ctx = ctx; o->due = ~0ull; o->once = 1; o->timeout = 0xFFFFFFFFu;
    if (e) {
        o->e = *e;
        if (e->CleanupGroup) { o->g = e->CleanupGroup; ulock(&o->g->lk); o->gnext = o->g->first; o->g->first = o; uunlock(&o->g->lk); }
    }
    return o;
}
static void obj_close(tpo *o)
{
    if (o->g) {
        ulock(&o->g->lk);
        for (tpo **pp = &o->g->first; *pp; pp = &(*pp)->gnext) if (*pp == o) { *pp = o->gnext; break; }
        uunlock(&o->g->lk);
        o->g = NULL;
    }
    ulock(&watch_lock);
    watch_remove(o);
    uunlock(&watch_lock);
    __atomic_add_fetch(&o->busy, 1, __ATOMIC_SEQ_CST);
    o->closed = 1;
    busy_end(o);                                               /* freed now, or after its last callback */
}
static BOOL WINAPI TrySubmitThreadpoolCallback(void *fn, void *ctx, const env *e) { return submit(NULL, K_SIMPLE, fn, ctx, 0, e); }
static void *WINAPI CreateThreadpoolWork(void *fn, void *ctx, const env *e) { return obj_new(K_WORK, fn, ctx, e); }
static void WINAPI SubmitThreadpoolWork(tpo *o) { submit(o, K_WORK, o->fn, o->ctx, 0, NULL); }
static void WINAPI WaitForThreadpoolCallbacks(tpo *o, BOOL cancel) { if (o) wait_idle(o, cancel); }
static void WINAPI CloseThreadpoolObject(tpo *o) { if (o) obj_close(o); }
static void *WINAPI CreateThreadpoolTimer(void *fn, void *ctx, const env *e) { return obj_new(K_TIMER, fn, ctx, e); }
static BOOL WINAPI SetThreadpoolTimerEx(tpo *o, const s64 *due, DWORD period, DWORD window)
{
    (void)window;
    ulock(&watch_lock);
    BOOL was = o->watched;
    watch_remove(o);
    if (due) { o->due = due_of(due); o->period = period; watch_add(o); }
    uunlock(&watch_lock);
    return was;
}
static void WINAPI SetThreadpoolTimer(tpo *o, const s64 *due, DWORD period, DWORD window) { SetThreadpoolTimerEx(o, due, period, window); }
static BOOL WINAPI IsThreadpoolTimerSet(tpo *o) { return o->watched; }
static void *WINAPI CreateThreadpoolWait(void *fn, void *ctx, const env *e) { return obj_new(K_WAIT, fn, ctx, e); }
static BOOL WINAPI SetThreadpoolWaitEx(tpo *o, HANDLE h, const s64 *timeout, void *r)
{
    (void)r;
    ulock(&watch_lock);
    BOOL was = o->watched;
    watch_remove(o);
    o->h = h;
    if (h) { o->due = timeout ? due_of(timeout) : ~0ull; watch_add(o); }
    uunlock(&watch_lock);
    return was;
}
static void WINAPI SetThreadpoolWait(tpo *o, HANDLE h, const s64 *timeout) { SetThreadpoolWaitEx(o, h, timeout, NULL); }

static u32 WINAPI io_thread(void *arg)
{
    tpo *o = arg;
    typedef BOOL (WINAPI *get_fn)(HANDLE, void *, DWORD, DWORD *, DWORD, BOOL);
    get_fn get = (get_fn)find_export(find_dll("kernel32.dll"), "GetQueuedCompletionStatusEx");
    for (;;) {
        struct { u64 key; void *ovl; u64 st; DWORD n; } e;
        DWORD n = 0;
        if (!get(o->port, &e, 1, &n, 0xFFFFFFFF, FALSE)) return 0;
        if (!e.ovl && e.key == 1) { sys_close(U(o->port)); busy_end(o); return 0; }     /* CloseThreadpoolIo */
        item *it = proc_alloc(sizeof *it);
        if (!it) continue;
        memset(it, 0, sizeof *it);
        it->o = o; it->kind = K_IO; it->fn = o->fn; it->ctx = o->ctx;
        it->io.ctx = U(e.ovl); it->io.status = e.st; it->io.info = e.n;
        enqueue(it);
        if (o->pending_io) { __atomic_sub_fetch(&o->pending_io, 1, __ATOMIC_SEQ_CST); busy_end(o); }
    }
}
typedef HANDLE (WINAPI *iocp_fn)(HANDLE, HANDLE, u64, DWORD);
typedef BOOL (WINAPI *post_fn)(HANDLE, DWORD, u64, void *);
static void *WINAPI CreateThreadpoolIo(HANDLE file, void *fn, void *ctx, const env *e)
{
    tpo *o = obj_new(K_IO, fn, ctx, e);
    if (!o) return NULL;
    o->port = ((iocp_fn)find_export(find_dll("kernel32.dll"), "CreateIoCompletionPort"))(file, NULL, 0, 0);
    if (!o->port) { u32 er = TEB_LAST_ERROR(teb()); obj_close(o); set_err(er); return NULL; }
    o->busy++;                                                 /* its thread */
    HANDLE t = new_thread(io_thread, o);
    if (t) sys_close(U(t));
    return o;
}
static void WINAPI StartThreadpoolIo(tpo *o) { __atomic_add_fetch(&o->pending_io, 1, __ATOMIC_SEQ_CST); __atomic_add_fetch(&o->busy, 1, __ATOMIC_SEQ_CST); }
static void WINAPI CancelThreadpoolIo(tpo *o) { if (o->pending_io) { __atomic_sub_fetch(&o->pending_io, 1, __ATOMIC_SEQ_CST); busy_end(o); } }
static void WINAPI WaitForThreadpoolIoCallbacks(tpo *o, BOOL cancel)
{
    if (cancel) cancel_queued(o);
    for (u32 b; (b = o->busy) > 1; ) sys_futex_wait(&o->busy, b, 4, 100);     /* (1: its thread) */
}
static void WINAPI CloseThreadpoolIo(tpo *o)
{
    ((post_fn)find_export(find_dll("kernel32.dll"), "PostQueuedCompletionStatus"))(o->port, 0, 1, NULL);
    obj_close(o);
}

/* ---- pools, cleanup groups, instances --------------------------------------------------- */
static void *WINAPI CreateThreadpool(void *r) { (void)r; return proc_alloc(16); }     /* (all pools share the process's threads) */
static void WINAPI CloseThreadpool(void *p) { proc_free(p); }
static void WINAPI SetThreadpoolThreadMaximum(void *p, DWORD n) { (void)p; (void)n; }
static BOOL WINAPI SetThreadpoolThreadMinimum(void *p, DWORD n) { (void)p; (void)n; return TRUE; }
static void *WINAPI CreateThreadpoolCleanupGroup(void) { cgroup *g = proc_alloc(sizeof *g); if (g) memset(g, 0, sizeof *g); return g; }
static void WINAPI CloseThreadpoolCleanupGroupMembers(cgroup *g, BOOL cancel, void *ctx)
{
    for (;;) {
        ulock(&g->lk);
        tpo *o = g->first;
        if (o) g->first = o->gnext;
        uunlock(&g->lk);
        if (!o) return;
        o->g = NULL;
        ulock(&watch_lock);
        watch_remove(o);
        uunlock(&watch_lock);
        if (cancel && o->queued && o->e.CleanupCancel) o->e.CleanupCancel(o->ctx, ctx);
        if (o->kind == K_IO) { WaitForThreadpoolIoCallbacks(o, cancel); CloseThreadpoolIo(o); }
        else { wait_idle(o, cancel); obj_close(o); }
    }
}
static void WINAPI CloseThreadpoolCleanupGroup(void *g) { proc_free(g); }
static BOOL WINAPI CallbackMayRunLong(instance *i) { (void)i; return TRUE; }
static void WINAPI DisassociateCurrentThreadFromCallback(instance *i) { if (i->it && i->it->o) { tpo *o = i->it->o; i->it->o = NULL; busy_end(o); } }
static void WINAPI FreeLibraryWhenCallbackReturns(instance *i, void *m) { i->free_lib = m; }
static void WINAPI SetEventWhenCallbackReturns(instance *i, HANDLE h) { i->set_event = h; }
static void WINAPI ReleaseSemaphoreWhenCallbackReturns(instance *i, HANDLE h, u32 n) { i->release_sem = h; i->sem_count = n; }
static void WINAPI ReleaseMutexWhenCallbackReturns(instance *i, HANDLE h) { i->release_mutex = h; }
static void WINAPI LeaveCriticalSectionWhenCallbackReturns(instance *i, void *cs) { i->leave_cs = cs; }

/* ---- the older functions ------------------------------------------------------------------- */
static BOOL WINAPI QueueUserWorkItem(void *fn, void *ctx, u32 flags) { (void)flags; return submit(NULL, K_ITEM, fn, ctx, 0, NULL); }
static BOOL WINAPI RegisterWaitForSingleObject(HANDLE *out, HANDLE h, void *fn, void *ctx, u32 ms, u32 flags)
{
    tpo *o = obj_new(K_WAITREG, fn, ctx, NULL);
    if (!o) return FALSE;
    o->h = h; o->once = (flags & 8) != 0; o->timeout = ms;     /* WT_EXECUTEONLYONCE */
    if (ms != 0xFFFFFFFFu) o->due = tick_ms() + ms;
    ulock(&watch_lock);
    int ok = watch_add(o);
    uunlock(&watch_lock);
    if (!ok) { proc_free(o); set_err(8); return FALSE; }
    *out = (void *)o;
    return TRUE;
}
static BOOL unregister(tpo *o, HANDLE ev)                      /* ev: 0 do not wait, -1 wait, or an event to set */
{
    if (!o) { set_err(6); return FALSE; }
    ulock(&watch_lock);
    watch_remove(o);
    uunlock(&watch_lock);
    if (ev == (HANDLE)~0ull) { wait_idle(o, 1); obj_close(o); return TRUE; }
    int busy = o->busy != 0;
    o->done_event = ev;
    obj_close(o);
    if (busy && !ev) { set_err(997); return FALSE; }           /* ERROR_IO_PENDING: a callback still runs */
    return TRUE;
}
static BOOL WINAPI UnregisterWaitEx(HANDLE w, HANDLE ev) { return unregister((void *)w, ev); }
static BOOL WINAPI UnregisterWait(HANDLE w) { return unregister((void *)w, NULL); }
static HANDLE WINAPI CreateTimerQueue(void) { cgroup *g = CreateThreadpoolCleanupGroup(); return (void *)g; }
static BOOL WINAPI CreateTimerQueueTimer(HANDLE *out, HANDLE queue, void *fn, void *ctx, DWORD due, DWORD period, u32 flags)
{
    (void)flags;
    env e;
    memset(&e, 0, sizeof e);
    e.CleanupGroup = (void *)queue;
    tpo *o = obj_new(K_TQTIMER, fn, ctx, &e);
    if (!o) return FALSE;
    o->due = tick_ms() + due; o->period = period;
    ulock(&watch_lock);
    *out = (void *)o;
    int ok = watch_add(o);
    uunlock(&watch_lock);
    if (!ok) { *out = NULL; obj_close(o); set_err(8); }
    return ok;
}
static BOOL WINAPI ChangeTimerQueueTimer(HANDLE q, tpo *o, u32 due, u32 period)
{
    (void)q;
    ulock(&watch_lock);
    watch_remove(o);
    o->due = tick_ms() + due; o->period = period;
    watch_add(o);
    uunlock(&watch_lock);
    return TRUE;
}
static BOOL WINAPI DeleteTimerQueueTimer(HANDLE q, tpo *o, HANDLE ev) { (void)q; return unregister(o, ev); }
static BOOL WINAPI DeleteTimerQueueEx(cgroup *g, HANDLE ev)
{
    if (!g) { set_err(6); return FALSE; }
    CloseThreadpoolCleanupGroupMembers(g, TRUE, NULL);
    if (ev && ev != (HANDLE)~0ull) sys_event_op(U(ev), 0);
    proc_free(g);
    return TRUE;
}
static BOOL WINAPI DeleteTimerQueue(HANDLE g) { return DeleteTimerQueueEx((void *)g, NULL); }

/* ==== fibers ================================================================================== */
typedef struct fiber {
    void *param;                          /* first: GetFiberData reads it through the TEB */
    uptr rsp;
    uptr base, limit, dealloc;            /* TEB: StackBase, StackLimit, DeallocationStack */
    void *fls;
    void *fn;
    int is_thread;
} fiber;
#define TEB_FIBER(t) (*(fiber **)((t) + ON64(0x20, 0x10)))                  /* NT_TIB.FiberData */
#define TEB_FLSDATA(t) (*(void **)((t) + ON64(0x17C8, 0xFB4)))
void fiber_switch(uptr *save, uptr to);
void fiber_main(void);
#ifdef __i386__
__asm__(".text\n.globl _fiber_entry\n_fiber_entry:\n call _fiber_main\n int3\n");                                /* fiber_switch: sys32.S */
#else
__asm__(".text\n.globl fiber_switch\n.def fiber_switch; .scl 2; .type 32; .endef\nfiber_switch:\n"
        " push %rbx\n push %rbp\n push %rdi\n push %rsi\n push %r12\n push %r13\n push %r14\n push %r15\n"
        " sub $184, %rsp\n"
        " movaps %xmm6, (%rsp)\n movaps %xmm7, 16(%rsp)\n movaps %xmm8, 32(%rsp)\n movaps %xmm9, 48(%rsp)\n movaps %xmm10, 64(%rsp)\n"
        " movaps %xmm11, 80(%rsp)\n movaps %xmm12, 96(%rsp)\n movaps %xmm13, 112(%rsp)\n movaps %xmm14, 128(%rsp)\n movaps %xmm15, 144(%rsp)\n"
        " stmxcsr 160(%rsp)\n fnstcw 164(%rsp)\n"
        " mov %rsp, (%rcx)\n mov %rdx, %rsp\n"
        " ldmxcsr 160(%rsp)\n fldcw 164(%rsp)\n"
        " movaps (%rsp), %xmm6\n movaps 16(%rsp), %xmm7\n movaps 32(%rsp), %xmm8\n movaps 48(%rsp), %xmm9\n movaps 64(%rsp), %xmm10\n"
        " movaps 80(%rsp), %xmm11\n movaps 96(%rsp), %xmm12\n movaps 112(%rsp), %xmm13\n movaps 128(%rsp), %xmm14\n movaps 144(%rsp), %xmm15\n"
        " add $184, %rsp\n"
        " pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rsi\n pop %rdi\n pop %rbp\n pop %rbx\n ret\n"
        ".globl fiber_entry\n.def fiber_entry; .scl 2; .type 32; .endef\nfiber_entry:\n sub $32, %rsp\n call fiber_main\n int3\n");
#endif
void fiber_entry(void);

void WINAPI thread_exit_current(u32 code);
__attribute__((used)) void fiber_main(void)
{
    fiber *f = TEB_FIBER(teb());
    ((void (WINAPI *)(void *))f->fn)(f->param);
    thread_exit_current(0);                                    /* a fiber function that returns ends the thread */
}
static fiber *WINAPI ConvertThreadToFiberEx(void *param, DWORD flags)
{
    (void)flags;
    u8 *t = teb();
    if (TEB_FIBER(t)) { set_err(1280); return NULL; }          /* ERROR_ALREADY_FIBER */
    fiber *f = proc_alloc(sizeof *f);
    if (!f) { set_err(8); return NULL; }
    memset(f, 0, sizeof *f);
    f->param = param; f->is_thread = 1;
    TEB_FIBER(t) = f;
    return f;
}
static fiber *WINAPI ConvertThreadToFiber(void *param) { return ConvertThreadToFiberEx(param, 0); }
static BOOL WINAPI ConvertFiberToThread(void)
{
    u8 *t = teb();
    fiber *f = TEB_FIBER(t);
    if (!f) { set_err(1281); return FALSE; }                   /* ERROR_ALREADY_THREAD */
    TEB_FIBER(t) = NULL;
    if (f->is_thread) proc_free(f);
    return TRUE;
}
static fiber *WINAPI CreateFiberEx(size_t commit, size_t reserve, DWORD flags, void *fn, void *param)
{
    (void)flags;
    size_t size = reserve > commit ? reserve : commit;
    if (!size) size = 1u << 20;
    size = (size + 0xFFFF) & ~0xFFFFull;
    fiber *f = proc_alloc(sizeof *f);
    u64 s = f ? sys_vm_alloc(0, size, 0x3000, 0x04) : 0;
    if (!s) { proc_free(f); set_err(8); return NULL; }
    u32 old;
    sys_vm_protect(s, 0x1000, 0x01, &old);                     /* the lowest page stops an overflow */
    memset(f, 0, sizeof *f);
    f->param = param; f->fn = fn;
    f->base = s + size; f->limit = s + 0x1000; f->dealloc = s;
#ifdef __i386__
    u32 *sp = (u32 *)(f->base - 64 + 4);                       /* (a call leaves it like this) */
    *--sp = (u32)fiber_entry;                                  /* ebp ebx esi edi, fs:[0], fcw, mxcsr */
    sp -= 7;
    memset(sp, 0, 28);
    sp[0] = 0x1F80; sp[1] = 0x37F; sp[2] = 0xFFFFFFFF;
#else
    u64 *sp = (u64 *)(f->base - 64);                           /* 16-aligned */
    *--sp = U(fiber_entry);                                    /* fiber_switch returns here */
    sp -= 8;
    memset(sp, 0, 64);
    sp = (u64 *)((u8 *)sp - 184);
    memset(sp, 0, 184);
    *(u32 *)((u8 *)sp + 160) = 0x1F80; *(u16 *)((u8 *)sp + 164) = 0x37F;
#endif
    f->rsp = (uptr)sp;
    return f;
}
static fiber *WINAPI CreateFiber(size_t stack, void *fn, void *param) { return CreateFiberEx(0, stack, 0, fn, param); }
static void WINAPI SwitchToFiber(fiber *to)
{
    u8 *t = teb();
    fiber *me = TEB_FIBER(t);
    if (!me || me == to) return;
    me->base = TEB_STACK_BASE(t); me->limit = TEB_STACK_LIMIT(t); me->dealloc = TEB_DEALLOC(t); me->fls = TEB_FLSDATA(t);
    TEB_STACK_BASE(t) = to->base; TEB_STACK_LIMIT(t) = to->limit; TEB_DEALLOC(t) = to->dealloc; TEB_FLSDATA(t) = to->fls;
    TEB_FIBER(t) = to;
    fiber_switch(&me->rsp, to->rsp);
}
void fls_free_data(void *d);                                   /* k32x.c */
static void WINAPI DeleteFiber(fiber *f)
{
    if (!f) return;
    if (f == TEB_FIBER(teb())) thread_exit_current(1);         /* as documented: the running fiber ends its thread */
    if (f->fls) fls_free_data(f->fls);
    if (!f->is_thread) sys_vm_free(f->dealloc, 0, 0x8000);
    proc_free(f);
}
static BOOL WINAPI IsThreadAFiber(void) { return TEB_FIBER(teb()) != NULL; }

#define E(f) { #f, (void *)f }
static const export_t pool_exports[] = {
    E(TrySubmitThreadpoolCallback), E(CreateThreadpoolWork), E(SubmitThreadpoolWork), { "WaitForThreadpoolWorkCallbacks", (void *)WaitForThreadpoolCallbacks },
    { "CloseThreadpoolWork", (void *)CloseThreadpoolObject }, E(CreateThreadpoolTimer), E(SetThreadpoolTimer), E(SetThreadpoolTimerEx),
    E(IsThreadpoolTimerSet), { "WaitForThreadpoolTimerCallbacks", (void *)WaitForThreadpoolCallbacks }, { "CloseThreadpoolTimer", (void *)CloseThreadpoolObject },
    E(CreateThreadpoolWait), E(SetThreadpoolWait), E(SetThreadpoolWaitEx), { "WaitForThreadpoolWaitCallbacks", (void *)WaitForThreadpoolCallbacks },
    { "CloseThreadpoolWait", (void *)CloseThreadpoolObject }, E(CreateThreadpoolIo), E(StartThreadpoolIo), E(CancelThreadpoolIo),
    E(WaitForThreadpoolIoCallbacks), E(CloseThreadpoolIo), E(CreateThreadpool), E(CloseThreadpool), E(SetThreadpoolThreadMaximum),
    E(SetThreadpoolThreadMinimum), E(CreateThreadpoolCleanupGroup), E(CloseThreadpoolCleanupGroupMembers), E(CloseThreadpoolCleanupGroup),
    E(CallbackMayRunLong), E(DisassociateCurrentThreadFromCallback), E(FreeLibraryWhenCallbackReturns), E(SetEventWhenCallbackReturns),
    E(ReleaseSemaphoreWhenCallbackReturns), E(ReleaseMutexWhenCallbackReturns), E(LeaveCriticalSectionWhenCallbackReturns),
    E(QueueUserWorkItem), E(RegisterWaitForSingleObject), E(UnregisterWaitEx), E(UnregisterWait), E(CreateTimerQueue), E(CreateTimerQueueTimer),
    E(ChangeTimerQueueTimer), E(DeleteTimerQueueTimer), E(DeleteTimerQueueEx), E(DeleteTimerQueue),
    E(ConvertThreadToFiber), E(ConvertThreadToFiberEx), E(ConvertFiberToThread), E(CreateFiber), E(CreateFiberEx), E(SwitchToFiber), E(DeleteFiber),
    E(IsThreadAFiber),
    { NULL, NULL }
};
USER_DLL(pool_k32, "kernel32.dll", pool_exports);
