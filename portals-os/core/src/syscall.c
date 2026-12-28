/*
 * syscall.c - the system call layer and CPU exceptions from user mode.
 *
 * Programs run in ring 3. The Win32 functions they import live in
 * portals.dll (user mode); for privileged work portals.dll executes the
 * SYSCALL instruction (stubs in src/user/sys.S). arch.S saves the user
 * registers in an intr_frame on the thread's kernel stack and calls
 * syscall_dispatch() below, which looks the number up in the table.
 *
 * CPU exceptions in ring 3 (page faults that are not demand-zero pages,
 * invalid opcodes, divide errors, breakpoints...) become Windows
 * exceptions: the kernel writes an EXCEPTION_RECORD and the CONTEXT of the
 * faulting instruction onto the user stack and continues the thread in
 * portals.dll's exception dispatcher, which runs vectored handlers, the
 * frame-based SEH handlers (C++ catch, __try/__except) and the unhandled
 * exception filter. Only if nothing handles it does the dispatcher call
 * SYS_FATAL, which prints the report and ends that one process.
 */
#include "core.h"
#include "ntdefs.h"

int  kmutex_release(kmutex *m);
int  ksem_release(ksem *s, s32 n, s32 *prev);
void kevent_pulse(kevent_t *e);
int  futex_wait_user(u64 addr, u64 expected, u32 size, u64 timeout_ms);
thread_t *thread_create_user(process_t *p, u64 rip, u64 rcx, u64 rdx, u64 stack_reserve, int suspended);

typedef u64 (*sys_fn)(u64, u64, u64, u64, u64, u64);
static ksyscall_fn ext_table[0x1000];

int ksyscall_register(u32 nr, ksyscall_fn fn)
{
    if (nr < 0x1000 || nr >= 0x2000 || ext_table[nr - 0x1000]) return -1;
    ext_table[nr - 0x1000] = fn;
    return 0;
}

#define ERR (~0ull)
static process_t *P(void) { return current_process(); }

/* ---- threads and processes ----------------------------------------------------- */
static u64 sys_exit_thread(u64 code, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = current_thread();
    if (!t->terminating) t->exit_code = (u32)code;
    sched_exit_current();
}

static u64 sys_exit_process(u64 code, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    process_terminate(P(), (u32)code);
    sched_exit_current();
}

static u64 sys_create_thread(u64 start, u64 param, u64 stack, u64 flags, u64 tidp, u64 a6)
{
    (void)a6;
    process_t *p = P();
    if (!p->user_thread_start) return 0;
    thread_t *t = thread_create_user(p, p->user_thread_start, start, param, stack ? stack : p->stack_reserve, 1);
    if (!t) return 0;
    kobj_ref(&t->h);
    u64 h = handle_add(p, &t->h);
    if (tidp) { u32 tid = t->tid; copy_to_user((void *)tidp, &tid, 4); }
    if (!(flags & 4)) {                                    /* it starts when its handle and id are there, as the last thing */
        u64 fl = spin_lock_irqsave(&sched_lock);
        if (t->suspend > 0 && --t->suspend == 0 && t->state == T_SUSPENDED) sched_ready(t);
        spin_unlock_irqrestore(&sched_lock, fl);
    }
    kobj_unref(&t->h);
    return h;
}

static u64 sys_create_process(u64 ucmd, u64 uenv, u64 flags, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    char *cmd = kmalloc(1024);
    wchar *env = NULL;
    u64 r = 87;                                            /* ERROR_INVALID_PARAMETER */
    if (!cmd) return 8;
    if (strncpy_from_user(cmd, (const char *)ucmd, 1024) < 0) goto out;
    if (uenv) {
        env = kmalloc(32768);
        if (!env) { r = 8; goto out; }
        size_t i = 0;
        for (; i < 16382; i++) {
            if (copy_from_user(&env[i], (wchar *)uenv + i, 2) < 0) goto out;
            if (i && !env[i] && !env[i - 1]) break;
        }
        env[i] = 0; env[i + 1] = 0;
    }
    thread_t *t;
    u32 err;
    process_t *np = process_create(cmd, env, (flags & 4) != 0, &t, &err);   /* CREATE_SUSPENDED */
    if (!np) { r = err; goto out; }
    np->parent = P();
    u64 out[4] = { handle_add(P(), &np->h), handle_add(P(), &t->h), np->pid, t->tid };
    kobj_unref(&np->h);
    kobj_unref(&t->h);
    copy_to_user((void *)uout, out, sizeof out);
    r = 0;
out:
    kfree(cmd);
    kfree(env);
    return r;
}

static u64 sys_exit_code(u64 h, u64 ucode, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *o = handle_get(P(), h, 0);
    if (!o) return ERR;
    u32 code = 259;                                        /* STILL_ACTIVE */
    if (o->type == OBJ_PROCESS) { if (o->signaled) code = ((process_t *)o)->exit_code; }
    else if (o->type == OBJ_THREAD) { if (o->signaled) code = ((thread_t *)o)->exit_code; }
    else { kobj_unref(o); return ERR; }
    kobj_unref(o);
    return copy_to_user((void *)ucode, &code, 4) < 0 ? ERR : 0;
}

static u64 sys_terminate(u64 h, u64 code, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *o = handle_get(P(), h, 0);
    if (!o) return ERR;
    u64 r = 0;
    if ((o->type == OBJ_PROCESS || o->type == OBJ_THREAD) && !(handle_access(P(), h) & 1)) r = ERR;   /* PROCESS_/THREAD_TERMINATE */
    else if (o->type == OBJ_PROCESS) {
        process_t *p = (process_t *)o;
        process_terminate(p, (u32)code);
        if (p == P()) { kobj_unref(o); sched_exit_current(); }
    } else if (o->type == OBJ_THREAD) {
        thread_t *t = (thread_t *)o;
        thread_terminate(t, (u32)code);
        if (t == current_thread()) { kobj_unref(o); sched_exit_current(); }
    } else r = ERR;
    kobj_unref(o);
    return r;
}

static u64 sys_get_id(u64 h, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *o = handle_get(P(), h, 0);
    if (!o) return 0;
    u64 id = o->type == OBJ_PROCESS ? ((process_t *)o)->pid : o->type == OBJ_THREAD ? ((thread_t *)o)->tid : 0;
    kobj_unref(o);
    return id;
}

static u64 sys_suspend(u64 h, u64 resume, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = (thread_t *)handle_get(P(), h, OBJ_THREAD);
    if (!t) return ERR;
    u64 fl = spin_lock_irqsave(&sched_lock);
    u64 prev = (u64)t->suspend;
    if (resume) {
        if (t->suspend > 0 && --t->suspend == 0 && t->state == T_SUSPENDED) sched_ready(t);
    } else {
        t->suspend++;
        if (t->state == T_RUNNING && t->cpu != (int)this_cpu()->id) lapic_send_ipi(cpus[t->cpu].apic_id, VEC_RESCHED);   /* it stops now, not at its next tick */
    }
    spin_unlock_irqrestore(&sched_lock, fl);
    kobj_unref(&t->h);
    return prev;                                           /* a self-suspend happens on the way out */
}

static u64 sys_priority(u64 h, u64 set, u64 prio, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    thread_t *t = (thread_t *)handle_get(P(), h, OBJ_THREAD);
    if (!t) return ERR;
    if (set) {
        int pr = 8 + (int)(s64)prio;                       /* THREAD_PRIORITY_* -2..2, 15, -15 */
        if ((s64)prio == 15) pr = 15;
        if ((s64)prio == -15) pr = 1;
        if (pr < 1) pr = 1;
        if (pr > 15) pr = 15;
        t->prio = pr;                                      /* applies from its next turn */
    }
    u64 r = (u64)(s64)(t->prio - 8);
    kobj_unref(&t->h);
    return r;
}

static u64 sys_set_entries(u64 tstart, u64 edisp, u64 eret, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    P()->user_thread_start = tstart;
    P()->user_exc_dispatch = edisp;
    P()->user_exc_return = eret;
    return 0;
}

/* ---- console -------------------------------------------------------------------------- */
/* Console windows (win32/conhost/kernel): a process attached to a console
 * session writes to and reads from that session's host program (console.exe)
 * instead of the kernel console. Each returns 0 when the process has none. */
int conhost_write(const char *buf, u64 n) __attribute__((weak));
int conhost_readline(char *buf, int size, int *len) __attribute__((weak));
int conhost_console(u64 op, u64 arg, int v[4], u64 *ret) __attribute__((weak));
int conhost_raw(u64 op, u64 arg, u8 *buf, u64 *ret) __attribute__((weak));
static u64 sys_write(u64 fd, u64 buf, u64 len, u64 a4, u64 a5, u64 a6)
{
    (void)fd; (void)a4; (void)a5; (void)a6;
    char tmp[512];
    if (len > (1u << 20) || !user_ok((void *)buf, len, 0)) return ERR;
    for (u64 done = 0; done < len; ) {                     /* copy first: con_write holds a lock */
        u64 n = len - done < sizeof tmp ? len - done : sizeof tmp;
        if (copy_from_user(tmp, (const char *)buf + done, n) < 0) return ERR;
        if (!conhost_write || !conhost_write(tmp, n)) con_write(tmp, n);   /* a console window's session (win32/conhost), else the kernel console */
        done += n;
    }
    return len;
}

static u64 sys_readline(u64 buf, u64 size, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    char tmp[260];
    if (size > sizeof tmp) size = sizeof tmp;
    if (!size || !user_ok((void *)buf, size, 1)) return ERR;
    int n;
    if (!conhost_readline || !conhost_readline(tmp, (int)size, &n)) n = con_readline(tmp, (int)size);
    if (n < 0) return ERR;
    copy_to_user((void *)buf, tmp, (size_t)n + 1);
    return (u64)n;
}

static u64 sys_console(u64 op, u64 arg, u64 out, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    int cv[4];
    u64 cr = 0;
    if (op == 4) {                                         /* typed bytes without waiting: arg = max, bit 32 = leave them in the queue */
        u8 b[256];
        u32 max = (u32)arg > sizeof b ? sizeof b : (u32)arg;
        if (!conhost_raw || !conhost_raw(op, max | (arg >> 32) << 32, b, &cr)) cr = (u64)con_read_raw(b, (int)max, (arg >> 32) != 0);
        return cr && copy_to_user((void *)out, b, cr) < 0 ? 0 : cr;
    }
    if (op == 5) {                                         /* CON_RAW_* */
        if (!conhost_raw || !conhost_raw(op, arg & 3, NULL, &cr)) con_raw = (u32)arg & 3;
        return 0;
    }
    if (op == 6) { P()->user_ctrl_event = arg; return 0; }
    if (conhost_console && conhost_console(op, arg, cv, &cr)) {
        if (op == 2) return copy_to_user((void *)out, cv, sizeof cv) < 0 ? ERR : 0;
        return cr;
    }
    switch (op) {
    case 0: con_set_attr((u8)arg); return 0;
    case 1: return con_get_attr();
    case 2: { int v[4]; con_get_size(&v[0], &v[1], &v[2], &v[3]); return copy_to_user((void *)out, v, sizeof v) < 0 ? ERR : 0; }
    case 3: con_clear(); return 0;
    }
    return ERR;
}

static u64 sys_debug(u64 s, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    char buf[256];
    if (strncpy_from_user(buf, (const char *)s, sizeof buf) < 0) return ERR;
    kprintf("[debug] %s", buf);
    return 0;
}

/* ---- memory ----------------------------------------------------------------------------- */
static u64 sys_vm_alloc(u64 addr, u64 size, u64 type, u64 prot, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    if (!(type & (MEM_COMMIT | MEM_RESERVE))) return 0;
    if (!addr && (type & MEM_COMMIT)) type |= MEM_RESERVE;
    return uvm_alloc(P(), addr, size, (u32)type, (u32)prot, MEM_PRIVATE);
}
static u64 sys_vm_free(u64 addr, u64 size, u64 type, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    return uvm_free(P(), addr, size, (u32)type) < 0 ? ERR : 0;
}
static u64 sys_vm_protect(u64 addr, u64 size, u64 prot, u64 uold, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    u32 old = 0;
    if (uvm_protect(P(), addr, size, (u32)prot, &old) < 0) return ERR;
    if (uold) copy_to_user((void *)uold, &old, 4);
    return 0;
}
static u64 sys_vm_query(u64 addr, u64 umbi, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    u8 m[48];
    if (uvm_query(P(), addr, m) < 0) return ERR;
    return copy_to_user((void *)umbi, m, sizeof m) < 0 ? ERR : 0;
}

/* ---- time ---------------------------------------------------------------------------------- */
static u64 sys_time(u64 op, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return op == 0 ? tick_ms() : op == 1 ? filetime_now() : g_tsc_hz;
}
static u64 sys_sleep(u64 ms, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (ms == 0) kthread_yield();
    else sleep_ms(ms == 0xFFFFFFFF ? KWAIT_INFINITE / 2 : ms);
    return 0;
}
static u64 sys_proc_info(u64 op, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    switch (op) {
    case 0: return (u64)n_cpus;
    case 1: return this_cpu()->id;
    case 2: return mm_total_pages();
    case 3: return mm_free_pages();
    case 4: { u64 idle = 0; for (int i = 0; i < n_cpus; i++) idle += cpus[i].idle_ticks; return idle; }   /* idle ms, all CPUs (GetSystemTimes) */
    case 6: return a2 < (u64)n_cpus ? cpus[a2].idle_ticks : ERR;   /* (6, cpu) -> idle ms of one CPU (per-processor graphs) */
    case 5: {                                              /* (5, kproc_info *out, max) -> number of processes: task managers */
        if (a3 > 512) a3 = 512;
        kproc_info *k = a3 ? kmalloc(a3 * sizeof *k) : NULL;
        if (a3 && !k) return ERR;
        int n = process_snapshot(k, (int)a3);
        u64 r = (u64)n;
        if (k && copy_to_user((void *)a2, k, (size_t)(n < (int)a3 ? n : (int)a3) * sizeof *k) < 0) r = ERR;
        kfree(k);
        return r;
    }
    }
    return ERR;
}

/* Map a PE file (a DLL) into the calling process: process.c reads it
 * through the VFS (or the RAM disk) and maps it like a program. */
int process_map_image(process_t *p, const char *path, int any_kind, u64 *base, u64 *size);
static u64 sys_map_image(u64 upath, u64 uout, u64 data, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    char path[520];
    if (strncpy_from_user(path, (const char *)upath, sizeof path) < 0) return 87;
    path[sizeof path - 1] = 0;
    wow_redirect(path, sizeof path);
    u64 out[2] = { 0, 0 };
    int r = process_map_image(P(), path, data == 1, &out[0], &out[1]);
    if (r) return (u64)r;
    if (copy_to_user((void *)uout, out, sizeof out) < 0) { uvm_free(P(), out[0], 0, MEM_RELEASE); return 998; }
    return 0;
}

/* ---- synchronization objects ------------------------------------------------------------- */
static u64 new_handle(kobj *o)
{
    if (!o) return 0;
    u64 h = handle_add(P(), o);
    kobj_unref(o);                                         /* the handle holds it now */
    return h;
}
static u64 sys_create_event(u64 manual, u64 initial, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kevent_t *e = kmalloc(sizeof *e);
    if (!e) return 0;
    kevent_init(e, (int)manual, initial != 0);
    return new_handle((kobj *)e);
}
static u64 sys_event_op(u64 h, u64 op, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    kevent_t *e = (kevent_t *)handle_get(P(), h, OBJ_EVENT);
    if (!e) return ERR;
    if (!(handle_access(P(), h) & 2)) { kobj_unref((kobj *)e); return ERR; }     /* EVENT_MODIFY_STATE */
    if (op == 0) kevent_set(e); else if (op == 1) kevent_reset(e); else kevent_pulse(e);
    kobj_unref((kobj *)e);
    return 0;
}
static u64 sys_create_mutex(u64 owned, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kmutex *m = kzalloc(sizeof *m);
    if (!m) return 0;
    obj_init(&m->h, OBJ_MUTEX);
    if (owned) kmutex_own(m);
    return new_handle(&m->h);
}
static u64 sys_release_mutex(u64 h, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kmutex *m = (kmutex *)handle_get(P(), h, OBJ_MUTEX);
    if (!m) return ERR;
    int r = kmutex_release(m);
    kobj_unref(&m->h);
    return r < 0 ? ERR : 0;
}
static u64 sys_create_sem(u64 initial, u64 max, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    if ((s32)max <= 0 || (s32)initial < 0 || (s32)initial > (s32)max) return 0;
    ksem *s = kzalloc(sizeof *s);
    if (!s) return 0;
    obj_init(&s->h, OBJ_SEMAPHORE);
    s->count = (s32)initial;
    s->max = (s32)max;
    return new_handle(&s->h);
}
static u64 sys_release_sem(u64 h, u64 n, u64 uprev, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    ksem *s = (ksem *)handle_get(P(), h, OBJ_SEMAPHORE);
    if (!s) return ERR;
    s32 prev = 0;
    int r = ksem_release(s, (s32)n, &prev);
    kobj_unref(&s->h);
    if (r == 0 && uprev) copy_to_user((void *)uprev, &prev, 4);
    return r < 0 ? ERR : 0;
}
static u64 sys_wait(u64 n, u64 uh, u64 all, u64 timeout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    u64 hs[64];
    kobj *objs[64];
    if (n < 1 || n > 64 || copy_from_user(hs, (void *)uh, n * 8) < 0) return WAIT_FAILED;
    for (u64 i = 0; i < n; i++) {
        objs[i] = handle_get(P(), hs[i], 0);
        if (objs[i] && !(handle_access(P(), hs[i]) & 0x100000)) { kobj_unref(objs[i]); objs[i] = NULL; }   /* SYNCHRONIZE */
        if (!objs[i]) { while (i--) kobj_unref(objs[i]); return WAIT_FAILED; }
    }
    u32 r = kwait_multiple(objs, (int)n, (int)all, (u32)timeout == 0xFFFFFFFF ? KWAIT_INFINITE : (u32)timeout);
    for (u64 i = 0; i < n; i++) kobj_unref(objs[i]);
    return r == WAIT_KILLED ? WAIT_FAILED : r;
}
static u64 sys_close(u64 h, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return handle_close(P(), h) < 0 ? ERR : 0;
}
static u64 sys_duplicate(u64 sproc, u64 h, u64 dproc, u64 uout, u64 options, u64 a6)
{
    (void)a6;
    process_t *sp = (process_t *)handle_get(P(), sproc, OBJ_PROCESS);
    process_t *dp = (process_t *)handle_get(P(), dproc, OBJ_PROCESS);
    u64 r = ERR;
    if (sp && dp && (handle_access(P(), sproc) & 0x40) && (handle_access(P(), dproc) & 0x40)) {     /* PROCESS_DUP_HANDLE */
        kobj *o = handle_get(sp, h, 0);
        if (o) {
            u64 nh = handle_add_access(dp, o, handle_access(sp, h));
            kobj_unref(o);
            if (nh && (!uout || copy_to_user((void *)uout, &nh, 8) == 0)) r = 0;
            if (options & 1) handle_close(sp, h);              /* DUPLICATE_CLOSE_SOURCE */
        }
    }
    if (sp) kobj_unref(&sp->h);
    if (dp) kobj_unref(&dp->h);
    return r;
}
static u64 sys_futex_wait(u64 addr, u64 expected, u64 size, u64 timeout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    if (size != 1 && size != 2 && size != 4 && size != 8) return 1;
    int r = futex_wait_user(addr, expected, (u32)size, (u32)timeout == 0xFFFFFFFF ? KWAIT_INFINITE : (u32)timeout);
    return r < 0 ? 1 : (u64)r;
}
static u64 sys_futex_wake(u64 addr, u64 all, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    return (u64)futex_wake(P(), addr, (int)all);
}

/* ---- exceptions -------------------------------------------------------------------------------- */
void crash_report(thread_t *t, u32 code, u64 rip)
{
    process_t *p = t->proc;
    u64 image = p->wow ? (u32)p->image_base : p->image_base;
    if (t->fault_code == code && t->fault_vector < 32) {
        kprintf("\n[portals] %s crashed: CPU exception %d (%s) at %s=0x%llx", p->name, (int)t->fault_vector,
                cpu_exception_name((int)t->fault_vector), p->wow ? "EIP" : "RIP", t->fault_rip);
        if (t->fault_rip >= image && t->fault_rip < image + p->image_size)
            kprintf(" (image+0x%llx)", t->fault_rip - image);
        if (t->fault_vector == 14) kprintf(", address 0x%llx", p->wow ? (u32)t->fault_addr : t->fault_addr);
        if (code == STATUS_STACK_OVERFLOW) kprintf(" (stack overflow)");
        kprintf("\n");
    } else {
        kprintf("\n[portals] %s: unhandled exception 0x%08X at 0x%llx", p->name, code, rip);
        if (rip >= image && rip < image + p->image_size) kprintf(" (image+0x%llx)", rip - image);
        kprintf("\n");
    }
}

static u64 sys_fatal(u64 urec, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    EXCEPTION_RECORD_ rec;
    if (P()->wow) {
        EXCEPTION_RECORD32 r32;
        if (copy_from_user(&r32, (void *)urec, sizeof r32) < 0) { r32.ExceptionCode = STATUS_ACCESS_VIOLATION; r32.ExceptionAddress = 0; }
        rec.ExceptionCode = r32.ExceptionCode;
        rec.ExceptionAddress = r32.ExceptionAddress;
    } else if (copy_from_user(&rec, (void *)urec, sizeof rec) < 0) { rec.ExceptionCode = STATUS_ACCESS_VIOLATION; rec.ExceptionAddress = 0; }
    thread_t *t = current_thread();
#ifdef WOW_TRACE                                     /* make a build with -DWOW_TRACE to see where a 32-bit program was: return addresses on its stack */
    if (P()->wow) {
        CONTEXT32 *c = kzalloc(sizeof *c);
        u32 w, n = 0;
        if (c && !copy_from_user(c, (void *)a2, sizeof *c)) {
            kprintf("[wow] eax %x ebx %x ecx %x edx %x esi %x edi %x ebp %x esp %x:", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
            for (u32 i = 0; i < 600 && n < 24 && !copy_from_user(&w, (void *)(WOW_BASE + c->Esp + 4ull * i), 4); i++) if ((w >= 0x77001000 && w < 0x77400000) || (w - (u32)P()->image_base < P()->image_size)) { kprintf(" %x", w); n++; }
            kprintf("\n");
        }
        kfree(c);
    }
#endif
    crash_report(t, rec.ExceptionCode, rec.ExceptionAddress);
    process_terminate(t->proc, rec.ExceptionCode);
    sched_exit_current();
}

void exception_from_user(intr_frame *f, u64 cr2, u8 *fx)
{
    thread_t *t = current_thread();
    process_t *p = t->proc;
    u32 code;
    EXCEPTION_RECORD_ rec;
    memset(&rec, 0, sizeof rec);
    if (p->wow && !(cr2 >> 32)) cr2 += WOW_BASE;            /* the program's address -> ours (mm.c as_create) */
    if (f->vector == 14) {
        int why;
        if (uvm_fault(p, cr2, f->error, &why)) return;          /* the page is there now: retry */
        if (why == UVM_F_GUARD) code = (cr2 >= t->stack_base && cr2 < t->stack_base + t->stack_size) ? STATUS_STACK_OVERFLOW : STATUS_GUARD_PAGE_VIOLATION;
        else if (why == UVM_F_MEMORY)                           /* a stack cannot grow: like Windows, that is a stack overflow */
            code = (cr2 >= t->stack_base && cr2 < t->stack_base + t->stack_size) ? STATUS_STACK_OVERFLOW : STATUS_COMMITMENT_LIMIT;
        else code = why == UVM_F_IO ? STATUS_IN_PAGE_ERROR : STATUS_ACCESS_VIOLATION;
        rec.NumberParameters = why == UVM_F_IO ? 3 : 2;
        rec.ExceptionInformation[2] = why == UVM_F_IO ? 0xC0000185u : 0;     /* STATUS_IO_DEVICE_ERROR */
        rec.ExceptionInformation[0] = (f->error & 0x10) ? 8 : (f->error & 2) ? 1 : 0;
        rec.ExceptionInformation[1] = cr2;
    } else {
        switch (f->vector) {
        case 0: code = STATUS_INTEGER_DIVIDE_BY_ZERO; break;
        case 1: code = STATUS_SINGLE_STEP; break;
        case 3: code = STATUS_BREAKPOINT; f->rip--; break;     /* report the int3 itself */
        case 4: code = STATUS_INTEGER_OVERFLOW; break;
        case 5: code = STATUS_ARRAY_BOUNDS_EXCEEDED; break;
        case 6: code = STATUS_ILLEGAL_INSTRUCTION; break;
        case 7: code = STATUS_ILLEGAL_INSTRUCTION; break;
        case 13: code = (f->error == 0) ? STATUS_PRIVILEGED_INSTRUCTION : STATUS_ACCESS_VIOLATION;
                 if (code == STATUS_ACCESS_VIOLATION) { rec.NumberParameters = 2; rec.ExceptionInformation[1] = ~0ull; }
                 break;
        case 16: code = STATUS_FLOAT_INVALID_OPERATION; break;
        case 17: code = STATUS_DATATYPE_MISALIGNMENT; break;
        case 19: code = STATUS_FLOAT_MULTIPLE_TRAPS; break;
        default: code = STATUS_ACCESS_VIOLATION; break;
        }
        /* a privileged instruction (cli, hlt, in/out...) looks like #GP with error 0;
         * Windows reports most of them as an access violation or privileged instruction */
    }
    t->fault_vector = f->vector;
    t->fault_rip = f->rip;
    t->fault_addr = cr2;
    t->fault_code = code;
    rec.ExceptionCode = code;
    rec.ExceptionAddress = f->rip;
    if (p->wow) { wow_exception(f, &rec, fx); return; }

    /* Build the CONTEXT and hand everything to portals.dll's
     * KiUserExceptionDispatcher, Windows style: RSP = the CONTEXT, followed by
     * the EXCEPTION_RECORD and a machine frame (RIP/RSP of the fault) that
     * the dispatcher's unwind info (UWOP_PUSH_MACHFRAME) points the unwinder at. */
    EXC_STACK_LAYOUT_ *lay = kzalloc(sizeof *lay);
    u64 new_rsp = (f->rsp - 128 - sizeof(EXC_STACK_LAYOUT_)) & ~63ull;
    int ok = lay && p->user_exc_dispatch;
    if (ok) {
        CONTEXT_ *ctx = &lay->context;
        ctx->ContextFlags = CONTEXT_AMD64_ALL;
        ctx->SegCs = USER_CS; ctx->SegSs = USER_SS; ctx->SegDs = ctx->SegEs = USER_SS; ctx->SegGs = USER_SS;
        ctx->EFlags = (u32)f->rflags;
        ctx->Rax = f->rax; ctx->Rcx = f->rcx; ctx->Rdx = f->rdx; ctx->Rbx = f->rbx;
        ctx->Rsp = f->rsp; ctx->Rbp = f->rbp; ctx->Rsi = f->rsi; ctx->Rdi = f->rdi;
        ctx->R8 = f->r8; ctx->R9 = f->r9; ctx->R10 = f->r10; ctx->R11 = f->r11;
        ctx->R12 = f->r12; ctx->R13 = f->r13; ctx->R14 = f->r14; ctx->R15 = f->r15;
        ctx->Rip = f->rip;
        if (fx) { memcpy(ctx->FltSave, fx, 512); ctx->MxCsr = *(u32 *)(fx + 24); }
        lay->rec = rec;
        lay->mf_rip = f->rip; lay->mf_cs = USER_CS; lay->mf_eflags = f->rflags;
        lay->mf_rsp = f->rsp; lay->mf_ss = USER_SS;
        ok = copy_to_user((void *)new_rsp, lay, sizeof *lay) == 0;
    }
    kfree(lay);
    if (!ok) {                                              /* no stack left (or no dispatcher yet) */
        crash_report(t, code, f->rip);
        process_terminate(p, code);
        sched_exit_current();
    }
    f->rip = p->user_exc_dispatch;
    f->rsp = new_rsp;
    f->rcx = new_rsp + __builtin_offsetof(EXC_STACK_LAYOUT_, rec);
    f->rdx = new_rsp;
    f->rflags &= ~0x100ull;                                 /* no single-step in the dispatcher */
}

/* ---- the table ---------------------------------------------------------------------------- */
static const sys_fn table[SYS_COUNT] = {
    [SYS_EXIT_THREAD] = sys_exit_thread, [SYS_EXIT_PROCESS] = sys_exit_process, [SYS_WRITE] = sys_write,
    [SYS_READLINE] = sys_readline, [SYS_CONSOLE] = sys_console, [SYS_VM_ALLOC] = sys_vm_alloc,
    [SYS_VM_FREE] = sys_vm_free, [SYS_VM_PROTECT] = sys_vm_protect, [SYS_VM_QUERY] = sys_vm_query,
    [SYS_TIME] = sys_time, [SYS_SLEEP] = sys_sleep, [SYS_CREATE_EVENT] = sys_create_event,
    [SYS_EVENT_OP] = sys_event_op, [SYS_CREATE_MUTEX] = sys_create_mutex, [SYS_RELEASE_MUTEX] = sys_release_mutex,
    [SYS_CREATE_SEM] = sys_create_sem, [SYS_RELEASE_SEM] = sys_release_sem, [SYS_WAIT] = sys_wait,
    [SYS_CLOSE] = sys_close, [SYS_DUPLICATE] = sys_duplicate, [SYS_CREATE_THREAD] = sys_create_thread,
    [SYS_CREATE_PROCESS] = sys_create_process, [SYS_EXIT_CODE] = sys_exit_code, [SYS_TERMINATE] = sys_terminate,
    [SYS_FUTEX_WAIT] = sys_futex_wait, [SYS_FUTEX_WAKE] = sys_futex_wake, [SYS_FATAL] = sys_fatal,
    [SYS_SET_ENTRIES] = sys_set_entries, [SYS_DEBUG] = sys_debug, [SYS_GET_ID] = sys_get_id,
    [SYS_SUSPEND] = sys_suspend, [SYS_PRIORITY] = sys_priority, [SYS_PROC_INFO] = sys_proc_info,
    [SYS_MAP_IMAGE] = sys_map_image,
};

u64 syscall_call(u32 nr, const u64 a[6])
{
    sys_fn fn = NULL;
    if (nr < SYS_COUNT) fn = table[nr];
    else if (nr >= 0x1000 && nr < 0x2000) fn = (sys_fn)ext_table[nr - 0x1000];
    return fn ? fn(a[0], a[1], a[2], a[3], a[4], a[5]) : (u64)-1;
}

void syscall_dispatch(intr_frame *f)
{
    thread_t *t = current_thread();
    t->uframe = f;
    t->ufx = NULL;
    u64 a[6] = { f->r10, f->rdx, f->r8, f->r9, 0, 0 };
    if (copy_from_user(&a[4], (void *)(f->rsp + 0x28), 16)) a[4] = a[5] = 0;
    u64 r = syscall_call((u32)f->rax, a);
    if (f->vector == VEC_SYSCALL) f->rax = r;               /* (not if SetThreadContext gave it new registers meanwhile) */
    user_return_work(f);
}
