/*
 * object.c - waitable kernel objects and waiting.
 *
 * Events, mutexes, semaphores, processes and threads share one header
 * (kobj): a type, a reference count, a list of waiting threads and a
 * "signalled" state. WaitForSingleObject / WaitForMultipleObjects map to
 * kwait_multiple(): check the objects; if the wait is not satisfied, put a
 * wait block on every object's list, block, and check again when woken
 * (whoever changes an object's state wakes all its waiters). Acquiring has
 * the Windows side effects: an auto-reset event resets, a mutex gets an
 * owner, a semaphore's count drops.
 *
 * The futex (WaitOnAddress / WakeByAddress) is a list of threads waiting on
 * a user address; critical sections, SRW locks and condition variables in
 * portals.dll are built on it.
 */
#include "core.h"

void process_free(process_t *p);
void ktimer_free(kobj *o);                       /* kio.c */
void kport_free(kobj *o);

/* ---- klock: a lock whose holder may block -------------------------------------- */
void klock(klock_t *l)
{
    thread_t *t = current_thread();
    u64 fl = spin_lock_irqsave(&sched_lock);
    if (!l->owner) l->owner = t;
    else {
        kwaiter w = { NULL, NULL, t };
        if (l->last) l->last->next = &w; else l->first = &w;
        l->last = &w;
        while (l->owner != t) { t->state = T_BLOCKED; schedule(); }    /* (being terminated does not end this wait) */
    }
    spin_unlock_irqrestore(&sched_lock, fl);
}
void kunlock(klock_t *l)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    kwaiter *w = l->first;
    if (w) {
        l->first = w->next;
        if (!l->first) l->last = NULL;
        l->owner = w->thread;                            /* handed over: nobody else can take it first */
        if (w->thread->state == T_BLOCKED) sched_ready(w->thread);
    } else l->owner = NULL;
    spin_unlock_irqrestore(&sched_lock, fl);
}

void obj_init(kobj *o, int type)
{
    o->type = type;
    o->refs = 1;
    o->waiters = NULL;
    o->signaled = 0;
    if (type == OBJ_EXT) { kobj_ext *x = (kobj_ext *)o; x->io = NULL; x->async = 0; x->port = NULL; x->port_key = 0; x->port_modes = 0; }
}

void kobj_ref(kobj *o) { __atomic_add_fetch(&o->refs, 1, __ATOMIC_SEQ_CST); }

void kobj_unref(kobj *o)
{
    if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_SEQ_CST) != 0) return;
    switch (o->type) {
    case OBJ_THREAD: thread_free((thread_t *)o); break;
    case OBJ_PROCESS: process_free((process_t *)o); break;
    case OBJ_EXT: { struct kport *pt = ((kobj_ext *)o)->port; ((kobj_ext *)o)->destroy((kobj_ext *)o); if (pt) kobj_unref((kobj *)pt); break; }
    case OBJ_MUTEX: { u64 f = spin_lock_irqsave(&sched_lock); if (((kmutex *)o)->owner) mutex_unown((kmutex *)o); spin_unlock_irqrestore(&sched_lock, f); kfree(o); break; }
    case OBJ_TIMER: ktimer_free(o); break;
    case OBJ_PORT: kport_free(o); break;
    default: kfree(o); break;
    }
}

static void wake(thread_t *t)
{
    if (t->state == T_BLOCKED) { t->wake_time = 0; sched_ready(t); }
}

void kobj_signal(kobj *o)
{
    for (kwaiter *w = o->waiters; w; w = w->next) wake(w->thread);
}

/* ---- kevent (kapi.h) --------------------------------------------------------- */
void kevent_init(kevent_t *e, int manual_reset, int signaled)
{
    obj_init((kobj *)e, OBJ_EVENT);
    e->manual_reset = manual_reset;
    e->signaled = signaled;
}

void kevent_set(kevent_t *e)
{
    u64 f = spin_lock_irqsave(&sched_lock);
    e->signaled = 1;
    kobj_signal((kobj *)e);
    spin_unlock_irqrestore(&sched_lock, f);
}

void kevent_reset(kevent_t *e) { e->signaled = 0; }

int kevent_wait(kevent_t *e, u64 timeout_ms)
{
    kobj *o = (kobj *)e;
    u32 r = kwait_multiple(&o, 1, 0, timeout_ms);
    return r == WAIT_OBJECT_0 ? 0 : r == WAIT_TIMEOUT ? 1 : -1;
}

/* ---- waiting (sched_lock held in the helpers) ------------------------------ */
static int ready_for(kobj *o, thread_t *t)
{
    switch (o->type) {
    case OBJ_MUTEX: { kmutex *m = (kmutex *)o; return !m->owner || m->owner == t; }
    case OBJ_SEMAPHORE: return ((ksem *)o)->count > 0;
    default: return o->signaled;
    }
}

static int acquire(kobj *o, thread_t *t)
{
    int abandoned = 0;
    switch (o->type) {
    case OBJ_EVENT: if (!((kevent_t *)o)->manual_reset) o->signaled = 0; break;
    case OBJ_MUTEX: {
        kmutex *m = (kmutex *)o;
        if (!m->owner) { m->owner = t; m->count = 0; abandoned = m->abandoned; m->abandoned = 0; m->next_owned = t->mutexes; t->mutexes = m; }
        m->count++;
        break;
    }
    case OBJ_SEMAPHORE: ((ksem *)o)->count--; break;
    case OBJ_TIMER: if (!((kevent_t *)o)->manual_reset) o->signaled = 0; break;     /* (a timer begins like an event) */
    }
    return abandoned;
}

/* Wait for one (wait_all = 0) or all objects. Returns WAIT_OBJECT_0 + i,
 * WAIT_ABANDONED + i, WAIT_TIMEOUT, or WAIT_KILLED. */
u32 kwait_multiple(kobj **objs, int n, int wait_all, u64 timeout_ms)
{
    thread_t *t = current_thread();
    kwaiter wb[64];
    if (n < 1 || n > 64) return WAIT_FAILED;
    u64 deadline = (timeout_ms == KWAIT_INFINITE) ? 0 : g_ticks + timeout_ms + 1;
    u64 fl = spin_lock_irqsave(&sched_lock);
    u32 r;
    for (;;) {
        r = WAIT_FAILED;
        if (wait_all) {
            int all = 1;
            for (int i = 0; i < n && all; i++) all = ready_for(objs[i], t);
            if (all) {
                int ab = 0;
                for (int i = 0; i < n; i++) ab |= acquire(objs[i], t);
                r = ab ? WAIT_ABANDONED : WAIT_OBJECT_0;
            }
        } else {
            for (int i = 0; i < n; i++)
                if (ready_for(objs[i], t)) { r = (acquire(objs[i], t) ? WAIT_ABANDONED : WAIT_OBJECT_0) + (u32)i; break; }
        }
        if (r != WAIT_FAILED) break;
        if (t->terminating && t->proc) { r = WAIT_KILLED; break; }
        if (t->alertable && t->apcs) { r = WAIT_APC; break; }
        if (timeout_ms == 0 || (deadline && g_ticks >= deadline)) { r = WAIT_TIMEOUT; break; }
        for (int i = 0; i < n; i++) {
            wb[i].thread = t;
            wb[i].next = objs[i]->waiters;
            wb[i].pprev = &objs[i]->waiters;
            if (wb[i].next) wb[i].next->pprev = &wb[i].next;
            objs[i]->waiters = &wb[i];
        }
        t->state = T_BLOCKED;
        t->wake_time = deadline;
        schedule();
        t->wake_time = 0;
        for (int i = 0; i < n; i++) {
            *wb[i].pprev = wb[i].next;
            if (wb[i].next) wb[i].next->pprev = wb[i].pprev;
        }
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return r;
}

/* Timer tick (interrupts off): wake threads whose wait timed out. */
void wake_timeouts(void)
{
    spin_lock(&sched_lock);
    u64 now = g_ticks;
    for (thread_t *t = all_threads; t; t = t->next_all)
        if (t->state == T_BLOCKED && t->wake_time && now >= t->wake_time) wake(t);
    spin_unlock(&sched_lock);
}

void sleep_ms(u64 ms)
{
    extern int sched_running;
    if (!sched_running || !current_thread() || current_thread() == this_cpu()->idle) { udelay(ms * 1000); return; }
    thread_t *t = current_thread();
    u64 deadline = g_ticks + ms + 1;
    u64 fl = spin_lock_irqsave(&sched_lock);
    while (g_ticks < deadline && !(t->terminating && t->proc)) {
        t->state = T_BLOCKED;
        t->wake_time = deadline;
        schedule();
        t->wake_time = 0;
    }
    spin_unlock_irqrestore(&sched_lock, fl);
}

/* ---- mutexes and semaphores ------------------------------------------------- */
int kmutex_release(kmutex *m)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    int r = -1;
    if (m->owner == current_thread()) {
        r = 0;
        if (--m->count == 0) { mutex_unown(m); m->owner = NULL; kobj_signal(&m->h); }
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return r;
}

void kmutex_own(kmutex *m)
{
    thread_t *t = current_thread();
    u64 fl = spin_lock_irqsave(&sched_lock);
    m->owner = t; m->count = 1;
    m->next_owned = t->mutexes; t->mutexes = m;
    spin_unlock_irqrestore(&sched_lock, fl);
}
void mutex_unown(kmutex *m)                         /* sched_lock held */
{
    if (m->owner) for (kmutex **pp = &m->owner->mutexes; *pp; pp = &(*pp)->next_owned) if (*pp == m) { *pp = m->next_owned; break; }
}

/* A thread ended: every mutex it owns becomes abandoned (sched_lock held). */
void mutexes_abandon(thread_t *t)
{
    for (kmutex *m = t->mutexes, *n; m; m = n) {
        n = m->next_owned;
        m->owner = NULL; m->count = 0; m->abandoned = 1; m->next_owned = NULL;
        kobj_signal(&m->h);
    }
    t->mutexes = NULL;
}

/* ---- user APCs ---------------------------------------------------------------- */
int thread_queue_apc(thread_t *t, u64 fn, u64 a, u64 b, u64 c)
{
    kapc_t *x = kzalloc(sizeof *x);
    if (!x) return -1;
    x->fn = fn; x->arg[0] = a; x->arg[1] = b; x->arg[2] = c;
    u64 fl = spin_lock_irqsave(&sched_lock);
    int r = t->terminating || t->state == T_DEAD ? -1 : 0;
    if (!r) {
        kapc_t **pp = &t->apcs;
        while (*pp) pp = &(*pp)->next;
        *pp = x;
        if (t->alertable) wake(t);
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    if (r) kfree(x);
    return r;
}

int thread_take_apc(u64 out[4])
{
    thread_t *t = current_thread();
    u64 fl = spin_lock_irqsave(&sched_lock);
    kapc_t *x = t->apcs;
    if (x) t->apcs = x->next;
    spin_unlock_irqrestore(&sched_lock, fl);
    if (!x) return 0;
    out[0] = x->fn; out[1] = x->arg[0]; out[2] = x->arg[1]; out[3] = x->arg[2];
    kfree(x);
    return 1;
}

int ksem_release(ksem *s, s32 n, s32 *prev)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    int r = -1;
    if (n > 0 && s->count + n <= s->max) {
        if (prev) *prev = s->count;
        s->count += n;
        kobj_signal(&s->h);
        r = 0;
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return r;
}

void kevent_pulse(kevent_t *e)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    e->signaled = 1;
    kobj_signal((kobj *)e);
    spin_unlock_irqrestore(&sched_lock, fl);
    /* waiters re-check when they run; a pulse that nobody consumed is reset */
    kthread_yield();
    e->signaled = 0;
}

/* ---- futex ---------------------------------------------------------------- */
static thread_t *futex_list;

/* WaitOnAddress: block while *addr == expected (size 1, 2, 4 or 8 bytes).
 * Returns 1 if woken (or the value differed), 0 on timeout, -1 if killed. */
int futex_wait_user(u64 addr, u64 expected, u32 size, u64 timeout_ms)
{
    thread_t *t = current_thread();
    addr = uaddr(current_process(), addr);
    if (!user_ok((void *)addr, size, 0)) return 1;
    u64 deadline = (timeout_ms == KWAIT_INFINITE) ? 0 : g_ticks + timeout_ms + 1;
    u64 fl = spin_lock_irqsave(&sched_lock);
    u64 v = size == 1 ? *(volatile u8 *)addr : size == 2 ? *(volatile u16 *)addr :
            size == 4 ? *(volatile u32 *)addr : *(volatile u64 *)addr;
    int r = 1;
    if (v == expected) {
        t->futex_addr = addr;
        t->next_futex = futex_list;
        futex_list = t;
        for (;;) {
            if (!t->futex_addr) { r = 1; break; }
            if (t->terminating) { r = -1; break; }
            if (timeout_ms == 0 || (deadline && g_ticks >= deadline)) { r = 0; break; }
            t->state = T_BLOCKED;
            t->wake_time = deadline;
            schedule();
            t->wake_time = 0;
        }
        if (t->futex_addr) {                      /* still listed: remove */
            for (thread_t **pp = &futex_list; *pp; pp = &(*pp)->next_futex)
                if (*pp == t) { *pp = t->next_futex; break; }
            t->futex_addr = 0;
        }
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return r;
}

int futex_wake(process_t *p, u64 addr, int all)
{
    addr = uaddr(p, addr);
    int n = 0;
    u64 fl = spin_lock_irqsave(&sched_lock);
    for (thread_t **pp = &futex_list; *pp; ) {
        thread_t *t = *pp;
        if (t->proc == p && t->futex_addr == addr) {
            *pp = t->next_futex;
            t->futex_addr = 0;
            wake(t);
            n++;
            if (!all) break;
        } else pp = &t->next_futex;
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    return n;
}
