/*
 * job.c - job objects: groups of processes that are counted, limited and
 * ended together (CreateJobObject, AssignProcessToJobObject,
 * TerminateJobObject, SetInformationJobObject, QueryInformationJobObject).
 *
 * The job itself (job_core) lives as long as a handle or a process refers to
 * it. The handle object is separate, so that the last CloseHandle can end
 * the processes of a job with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE. A child is
 * in its creator's job (unless CREATE_BREAKAWAY_FROM_JOB and the job allows
 * it). One job per process: a second AssignProcessToJobObject moves the
 * process only if the new job has no processes of other jobs in it (Windows
 * nests jobs; here the inner job simply takes the process over).
 */
#include "kio.h"

#define LIMIT_ACTIVE     0x0008
#define LIMIT_BREAKAWAY  0x0800
#define LIMIT_KILL_CLOSE 0x2000
#define MSG_LIMIT      3
#define MSG_ZERO       4
#define MSG_NEW        6
#define MSG_EXIT       7
#define MSG_ABNORMAL   8

typedef struct job_core {
    int refs;                                /* handles' object + processes + callers */
    u32 flags, max_active;
    u32 total, active, terminated;
    u64 cpu_ms;                              /* of the processes that ended */
    process_t *procs;                        /* p->job_next */
    struct kport *port; u64 key;
} job_core;
typedef struct job_obj { kobj_ext x; job_core *j; } job_obj;
static spinlock_t lk = SPINLOCK_INIT;

void job_core_unref(job_core *j)
{
    if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_SEQ_CST)) return;
    if (j->port) kobj_unref((kobj *)j->port);
    kfree(j);
}

static void tell(job_core *j, u32 msg, u64 pid) { if (j->port) kport_post(j->port, j->key, pid, 0, msg); }   /* lpOverlapped = the process id, bytes = the message */

static void kill_all(job_core *j, u32 code)
{
    for (int guard = 0; guard < 100000; guard++) {
        u64 f = spin_lock_irqsave(&lk);
        process_t *p = j->procs;
        while (p && p->exiting) p = p->job_next;
        if (p) { kobj_ref(&p->h); j->terminated++; }
        spin_unlock_irqrestore(&lk, f);
        if (!p) return;
        process_terminate(p, code);
        kobj_unref(&p->h);
    }
}

static void job_destroy(kobj_ext *x)
{
    job_obj *o = (job_obj *)x;
    if (o->j->flags & LIMIT_KILL_CLOSE) kill_all(o->j, 0);
    job_core_unref(o->j);
    kfree(o);
}

int job_add_process(job_core *j, process_t *p)
{
    u64 f = spin_lock_irqsave(&lk);
    if ((j->flags & LIMIT_ACTIVE) && j->active >= j->max_active) { spin_unlock_irqrestore(&lk, f); tell(j, MSG_LIMIT, 0); return -1; }
    job_core *old = p->job;
    if (old == j) { spin_unlock_irqrestore(&lk, f); return 0; }
    if (old) { for (process_t **pp = &old->procs; *pp; pp = &(*pp)->job_next) if (*pp == p) { *pp = p->job_next; break; } old->active--; }
    __atomic_add_fetch(&j->refs, 1, __ATOMIC_SEQ_CST);
    p->job = j; p->job_next = j->procs; j->procs = p;
    j->total++; j->active++;
    spin_unlock_irqrestore(&lk, f);
    if (old) job_core_unref(old);
    tell(j, MSG_NEW, p->pid);
    return 0;
}

void job_process_exit(process_t *p, u32 code)
{
    u64 f = spin_lock_irqsave(&lk);
    job_core *j = p->job;
    u32 left = 0;
    if (j) {
        for (process_t **pp = &j->procs; *pp; pp = &(*pp)->job_next) if (*pp == p) { *pp = p->job_next; break; }
        p->job = NULL;
        left = --j->active;
        j->cpu_ms += p->cpu_ms;
    }
    spin_unlock_irqrestore(&lk, f);
    if (!j) return;
    tell(j, code >= 0xC0000000u ? MSG_ABNORMAL : MSG_EXIT, p->pid);
    if (!left) tell(j, MSG_ZERO, 0);
    job_core_unref(j);
}

static job_obj *job_get(u64 h)
{
    kobj *o = handle_get(current_process(), h, OBJ_EXT);
    if (o && ((kobj_ext *)o)->destroy != job_destroy) { kobj_unref(o); o = NULL; }
    return (job_obj *)o;
}
job_core *job_of_handle(u64 h)
{
    job_obj *o = job_get(h);
    if (!o) return NULL;
    job_core *j = o->j;
    __atomic_add_fetch(&j->refs, 1, __ATOMIC_SEQ_CST);
    kobj_unref(&o->x.h);
    return j;
}

u64 job_syscall(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)e; (void)d;
    process_t *me = current_process();
    if (op == KJ_CREATE) {
        job_obj *o = kzalloc(sizeof *o);
        job_core *j = kzalloc(sizeof *j);
        if (!o || !j) { kfree(o); kfree(j); return 0; }
        j->refs = 1;
        obj_init(&o->x.h, OBJ_EXT);
        o->x.destroy = job_destroy;
        o->j = j;
        u64 h = handle_add(me, &o->x.h);
        kobj_unref(&o->x.h);
        return h;
    }
    if (op == KJ_IN) {
        process_t *p = (process_t *)handle_get(me, a, OBJ_PROCESS);
        job_core *j = b ? job_of_handle(b) : NULL;
        u64 r = p && p->job && (!b || p->job == j);
        if (j) job_core_unref(j);
        if (p) kobj_unref(&p->h);
        return r;
    }
    job_core *j;
    if (!a && op == KJ_QUERY) { j = me->job; if (j) __atomic_add_fetch(&j->refs, 1, __ATOMIC_SEQ_CST); }
    else j = job_of_handle(a);
    if (!j) return ST_INVALID_HANDLE;
    u64 r = 0;
    switch (op) {
    case KJ_ASSIGN: {
        process_t *p = (process_t *)handle_get(me, b, OBJ_PROCESS);
        if (!p) { r = ST_INVALID_HANDLE; break; }
        if (!(handle_access(me, b) & 0x100) || p->exiting) r = ST_ACCESS_DENIED;                /* PROCESS_SET_QUOTA */
        else if (job_add_process(j, p)) { process_terminate(p, 0xC0000044u); r = 0xC0000044u; }  /* STATUS_QUOTA_EXCEEDED: over the limit, it is ended */
        kobj_unref(&p->h);
        break;
    }
    case KJ_TERMINATE: kill_all(j, (u32)b); break;
    case KJ_LIMITS: j->flags = (u32)b; j->max_active = (u32)c; break;
    case KJ_PORT: {
        struct kport *pt = b ? kport_get(b) : NULL, *old;
        if (b && !pt) { r = ST_INVALID_HANDLE; break; }
        old = j->port; j->key = c; j->port = pt;
        if (old) kobj_unref((kobj *)old);
        u64 f = spin_lock_irqsave(&lk);
        u32 pids[64], n = 0;
        for (process_t *p = j->procs; p && n < 64; p = p->job_next) pids[n++] = p->pid;
        spin_unlock_irqrestore(&lk, f);
        for (u32 i = 0; i < n; i++) tell(j, MSG_NEW, pids[i]);
        break;
    }
    case KJ_QUERY: {
        u64 v[8] = { j->total, j->active, j->terminated, j->flags, j->max_active, j->cpu_ms, 0, 0 };
        u64 f = spin_lock_irqsave(&lk);
        for (process_t *p = j->procs; p; p = p->job_next) v[5] += p->cpu_ms;
        spin_unlock_irqrestore(&lk, f);
        r = copy_to_user((void *)b, v, sizeof v) ? ST_ACCESS_VIOLATION : 0;
        break;
    }
    case KJ_PIDS: {
        u32 pids[256], n = 0;
        u64 f = spin_lock_irqsave(&lk);
        for (process_t *p = j->procs; p; p = p->job_next, n++) if (n < 256) pids[n] = p->pid;
        spin_unlock_irqrestore(&lk, f);
        u32 k = n < 256 ? n : 256;
        if (k > c) k = (u32)c;
        r = k && copy_to_user((void *)b, pids, k * 4) ? 0 : n;
        break;
    }
    default: r = ST_INVALID_PARAM;
    }
    job_core_unref(j);
    return r;
}
