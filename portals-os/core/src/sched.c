/*
 * sched.c - threads and the scheduler.
 *
 * Every thread has its own kernel stack (32 KB + a guard page) and its own
 * save area for the FPU, SSE and AVX registers (XSAVE; cpu.c). Kernel threads (the shell, idle, drivers' threads) run
 * only in ring 0; user threads belong to a process and run in ring 3.
 *
 * Scheduling: 32 priority levels like Windows (normal = 8). The highest
 * non-empty level runs; threads of the same level take turns (round robin)
 * with a 20 ms quantum counted by the 1000 Hz APIC timer. When a quantum
 * ends, or a higher-priority thread wakes up, the switch happens the next
 * time the CPU returns to user mode (the kernel itself is not preempted;
 * it runs until it blocks or returns). Each CPU has an idle thread that
 * halts until the next interrupt.
 *
 * Locking: one scheduler lock (sched_lock, a spinlock taken with
 * interrupts off) protects the run queues, thread states and every wait
 * list. schedule() is called with it held; the lock is handed over to the
 * thread that runs next, which releases it.
 */
#include "core.h"

#define QUANTUM_MS 20
#define KSTACK_PAGES 8               /* a page fault may go through a file system down to a disk driver */

spinlock_t sched_lock = SPINLOCK_INIT;
thread_t *all_threads;
static thread_t *runq_head[32], *runq_tail[32];
static u32 ready_mask;
static u32 next_tid = 4;
int sched_running;
static void unlink_thread(thread_t *t);
void thread_free(thread_t *t);

/* ---- spinlocks ------------------------------------------------------------ */
void spin_lock(spinlock_t *l)
{
    while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE))
        while (l->locked) cpu_relax();
}
void spin_unlock(spinlock_t *l) { __atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE); }
u64 spin_lock_irqsave(spinlock_t *l) { u64 f = irq_save(); spin_lock(l); return f; }
void spin_unlock_irqrestore(spinlock_t *l, u64 f) { spin_unlock(l); irq_restore(f); }

thread_t *current_thread(void) { return this_cpu()->current; }
process_t *current_process(void) { thread_t *t = this_cpu()->current; return t ? t->proc : NULL; }
u32 current_pid(void) { process_t *p = current_process(); return p ? p->pid : 0; }
u32 current_tid(void) { thread_t *t = current_thread(); return t ? t->tid : 0; }

/* ---- run queues (sched_lock held) ------------------------------------------ */
static void enqueue(thread_t *t)
{
    int p = t->prio;
    t->next_run = NULL;
    if (runq_tail[p]) runq_tail[p]->next_run = t; else runq_head[p] = t;
    runq_tail[p] = t;
    ready_mask |= 1u << p;
}

static thread_t *volatile frozen_for;            /* S3: only this thread runs, on CPU 0 (sched_freeze) */

static thread_t *dequeue_frozen(void)
{
    if (this_cpu()->id) return NULL;
    for (int p = 0; p < 32; p++) {
        thread_t *prev = NULL;
        for (thread_t *t = runq_head[p]; t; prev = t, t = t->next_run) {
            if (t != frozen_for) continue;
            if (prev) prev->next_run = t->next_run; else runq_head[p] = t->next_run;
            if (runq_tail[p] == t) runq_tail[p] = prev;
            if (!runq_head[p]) ready_mask &= ~(1u << p);
            return t;
        }
    }
    return NULL;
}

static thread_t *dequeue(void)
{
    if (frozen_for) return dequeue_frozen();
    if (!ready_mask) return NULL;
    int p = 31 - __builtin_clz(ready_mask);
    thread_t *t = runq_head[p];
    runq_head[p] = t->next_run;
    if (!runq_head[p]) { runq_tail[p] = NULL; ready_mask &= ~(1u << p); }
    return t;
}

void sched_ready(thread_t *t)
{
    if (t->state == T_READY || t->state == T_RUNNING || t->state == T_DEAD) return;
    t->state = T_READY;
    enqueue(t);
    percpu_t *c = this_cpu();
    if (c->current && (c->current == c->idle || t->prio > c->current->prio)) c->need_resched = 1;
    /* another CPU may be idle: poke it */
    for (int i = 0; i < n_cpus; i++)
        if (cpus[i].online && &cpus[i] != c && cpus[i].current == cpus[i].idle) {
            lapic_send_ipi(cpus[i].apic_id, VEC_RESCHED);
            break;
        }
}

/* After a switch, in the thread that now runs: clean up a thread that died. */
static void after_switch(void)
{
    percpu_t *c = this_cpu();
    thread_t *d = c->prev_dead;
    if (d) {
        c->prev_dead = NULL;
        kstack_free(d->kstack, d->kstack_pages);
        d->kstack = NULL;
        kobj_unref(&d->h);                       /* its "running" reference */
    }
}

/* What this CPU needs for thread t besides its registers: page tables, the TEB. */
void thread_load_user(thread_t *t)
{
    percpu_t *c = this_cpu();
    process_t *p = t->proc && !t->as_left ? t->proc : NULL;
    int wow = p && p->wow;
    wrmsr(MSR_KERNEL_GS_BASE, wow ? (u32)t->teb : t->teb);
    cpu_user32(wow ? (u32)t->teb + TEB32_OFF : 0);
    c->kernel_cr3 = (u64)(p ? p->pml4 : kernel_pml4);
    c->user_cr3 = wow ? (u64)p->pml4_user : 0;
    as_switch(p ? p->pml4 : kernel_pml4);
}

/* Pick the next thread and switch to it. Interrupts off, sched_lock held. */
void schedule(void)
{
    percpu_t *c = this_cpu();
    thread_t *prev = c->current;
    if (prev->state == T_RUNNING && prev != c->idle) { prev->state = T_READY; enqueue(prev); }
    thread_t *next = dequeue();
    if (!next) next = c->idle;
    c->need_resched = 0;
    if (next == prev) { prev->state = T_RUNNING; return; }
    if (prev->state == T_RUNNING) prev->state = T_READY;     /* idle */
    next->state = T_RUNNING;
    next->cpu = (int)c->id;
    next->quantum = QUANTUM_MS;
    if (prev->state == T_DEAD) { c->prev_dead = prev; unlink_thread(prev); }
    c->current = next;
    c->kstack_top = next->kstack_top;
    cpu_set_rsp0(next->kstack_top);
    thread_load_user(next);
    switch_context(&prev->ksp, next->ksp, prev->fpu, next->fpu);
    after_switch();
}

/* The timer interrupt (interrupts off). */
void sched_tick(intr_frame *f)
{
    percpu_t *c = this_cpu();
    thread_t *t = c->current;
    (void)f;
    c->ticks++;
    if (!t) return;
    if (c->id == 0) { wake_timeouts(); kio_tick(); }
    if (t != c->idle) {
        t->cpu_ms++;
        if (--t->quantum <= 0) c->need_resched = 1;
    } else c->idle_ticks++;
}

/* Before returning to ring 3: end the thread if asked to, switch if the
 * quantum is over. Interrupts may be on or off. */
void user_return_work(intr_frame *f)
{
    (void)f;
    for (;;) {
        thread_t *t = current_thread();
        if (t->terminating) sched_exit_current();
        u64 fl = spin_lock_irqsave(&sched_lock);
        if (t->suspend > 0 && !t->terminating) {
            /* its user context is complete now: Get/SetThreadContext (kio.c) may use it. The FPU part of a
             * system call is what the registers hold; an interrupted thread's is on its stack (ufx). */
            u8 *keep = t->ufx, fx[512 + 16], *save = (u8 *)(((u64)fx + 15) & ~15ull);
            if (!keep) { __asm__ volatile("fxsave %0" : "=m"(*(u8 (*)[512])save)); t->ufx = save; }
            t->at_boundary = 1;
            t->state = T_SUSPENDED;
            schedule();
            t->at_boundary = 0;
            t->ufx = keep;
            spin_unlock_irqrestore(&sched_lock, fl);
            if (!keep) __asm__ volatile("fxrstor %0" : : "m"(*(u8 (*)[512])save));
            continue;
        }
        if (this_cpu()->need_resched) {
            schedule();
            spin_unlock_irqrestore(&sched_lock, fl);
            continue;
        }
        spin_unlock(&sched_lock);
        /* return with interrupts off: frame_return must not be interrupted
         * between swapgs and iretq */
        return;
    }
}

/* ---- freezing (suspend.c) ---- */
int sched_freeze(void)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    frozen_for = current_thread();
    for (int i = 0; i < n_cpus; i++)
        if (cpus[i].online && &cpus[i] != this_cpu()) lapic_send_ipi(cpus[i].apic_id, VEC_RESCHED);   /* leave user mode */
    spin_unlock_irqrestore(&sched_lock, fl);
    for (u64 end = tick_ms() + 3000; ; ) {
        int busy = this_cpu()->id != 0;                          /* (yielding brings us to CPU 0) */
        for (int i = 1; i < n_cpus; i++) if (cpus[i].online && cpus[i].current != cpus[i].idle) busy = 1;
        if (!busy) return 0;
        if (tick_ms() > end) return -1;
        sleep_ms(2);
    }
}

void sched_thaw(void)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    frozen_for = NULL;
    this_cpu()->need_resched = 1;
    for (int i = 0; i < n_cpus; i++)
        if (cpus[i].online && &cpus[i] != this_cpu()) lapic_send_ipi(cpus[i].apic_id, VEC_RESCHED);
    spin_unlock_irqrestore(&sched_lock, fl);
}

void kthread_yield(void)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    schedule();
    spin_unlock_irqrestore(&sched_lock, fl);
}

/* ---- creating and ending threads ------------------------------------------ */
static int fpu_alloc(thread_t *t)
{
    t->fpu_mem = kmalloc(fpu_size + 64);
    if (!t->fpu_mem) return -1;
    t->fpu = (u8 *)(((u64)t->fpu_mem + 63) & ~63ull);
    fpu_init_state(t->fpu);
    return 0;
}

thread_t *thread_alloc(const char *name, process_t *p)
{
    thread_t *t = kzalloc(sizeof *t);
    if (!t) return NULL;
    obj_init(&t->h, OBJ_THREAD);                  /* refs = 1: "running" */
    t->kstack = kstack_alloc(KSTACK_PAGES, &t->kstack_top);
    if (!t->kstack) { kfree(t); return NULL; }
    t->kstack_pages = KSTACK_PAGES;
    if (fpu_alloc(t)) { kstack_free(t->kstack, KSTACK_PAGES); kfree(t); return NULL; }
    strncpy(t->name, name, sizeof t->name - 1);
    t->proc = p;
    t->prio = 8;
    t->state = T_BLOCKED;                         /* not runnable until started */
    u64 fl = spin_lock_irqsave(&sched_lock);
    t->tid = next_tid;
    next_tid += 4;
    t->next_all = all_threads;
    all_threads = t;
    spin_unlock_irqrestore(&sched_lock, fl);
    /* initial kernel stack: switch_context pops 8 registers, then returns */
    u64 *sp = (u64 *)((t->kstack_top - sizeof(intr_frame) - 64) & ~15ull);   /* room for the first user frame */
    *--sp = 0;                                    /* alignment */
    *--sp = (u64)thread_entry_stub;
    for (int i = 0; i < 8; i++) *--sp = 0;
    t->ksp = (u64)sp;
    return t;
}

/* Called (by object.c) when the last reference goes. */
static void unlink_thread(thread_t *t)        /* sched_lock held */
{
    for (thread_t **pp = &all_threads; *pp; pp = &(*pp)->next_all)
        if (*pp == t) { *pp = t->next_all; break; }
}

/* A thread that never ran (creation failed). */
void thread_discard(thread_t *t)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    unlink_thread(t);
    spin_unlock_irqrestore(&sched_lock, fl);
    t->proc = NULL;
    thread_free(t);
}

/* Last reference gone (object.c); the thread is no longer in all_threads. */
void thread_free(thread_t *t)
{
    if (t->kstack) kstack_free(t->kstack, t->kstack_pages);
    if (t->proc) kobj_unref(&t->proc->h);
    while (t->apcs) { kapc_t *a = t->apcs; t->apcs = a->next; kfree(a); }
    kfree(t->fpu_mem);
    kfree(t);
}

void enter_frame(intr_frame *f) __attribute__((noreturn));

/* First code a new thread runs (from thread_entry_stub), lock held. */
void thread_first_run(void)
{
    after_switch();
    spin_unlock(&sched_lock);
    thread_t *t = current_thread();
    if (t->kfn) {
        sti();
        t->kfn(t->karg);
        sched_exit_current();
    }
    /* user thread: enter ring 3 through the frame thread_create_user made at the top of the kernel stack */
    intr_frame *f = (intr_frame *)(t->kstack_top - sizeof(intr_frame));
    u8 fxb[512 + 16], *fx = (u8 *)(((u64)fxb + 15) & ~15ull);
    memcpy(fx, t->fpu, 512);                             /* its FPU state: new, or from SetThreadContext */
    t->ufx = fx;
    cli();
    user_return_work(f);
    __asm__ volatile("fxrstor %0" : : "m"(*(u8 (*)[512])fx));
    enter_frame(f);
}

int kthread_create(const char *name, void (*fn)(void *), void *arg)
{
    thread_t *t = thread_alloc(name, NULL);
    if (!t) return -1;
    t->kfn = fn;
    t->karg = arg;
    u64 fl = spin_lock_irqsave(&sched_lock);
    sched_ready(t);
    spin_unlock_irqrestore(&sched_lock, fl);
    return (int)t->tid;
}

/* The current thread ends. */
void sched_exit_current(void)
{
    thread_t *t = current_thread();
    sti();
    if (t->proc) process_thread_exited(t);       /* may tear down the process */
    u64 fl = spin_lock_irqsave(&sched_lock);
    (void)fl;
    t->state = T_DEAD;
    t->h.signaled = 1;
    kobj_signal(&t->h);
    schedule();
    panic("a dead thread ran again");
}

/* Ask a thread to end (TerminateThread / TerminateProcess). It ends the next
 * time it is about to return to user mode; a waiting thread is woken. */
void thread_terminate(thread_t *t, u32 code)
{
    u64 fl = spin_lock_irqsave(&sched_lock);
    if (!t->terminating && t->state != T_DEAD) {
        t->terminating = 1;
        t->exit_code = code;
        if (t->state == T_BLOCKED && (t->kfn == NULL)) { t->wake_time = 0; t->wait_result = WAIT_KILLED; sched_ready(t); }
        else if (t->state == T_SUSPENDED) sched_ready(t);
        else if (t->state == T_RUNNING && t->cpu != (int)this_cpu()->id)
            lapic_send_ipi(cpus[t->cpu].apic_id, VEC_RESCHED);
    }
    spin_unlock_irqrestore(&sched_lock, fl);
}

/* ---- boot ------------------------------------------------------------------ */
static void idle_loop(void *arg)
{
    (void)arg;
    for (;;) {
        cli();
        if (ready_mask) {
            spin_lock(&sched_lock);
            schedule();
            spin_unlock(&sched_lock);
        }
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

/* Turn the code running now (kmain on the boot stack) into a thread:
 * the boot thread becomes this CPU's idle thread after it starts the rest. */
static void make_idle(percpu_t *c, const char *name)
{
    thread_t *t = kzalloc(sizeof *t);
    if (!t) panic("out of memory for the idle thread");
    obj_init(&t->h, OBJ_THREAD);
    strncpy(t->name, name, sizeof t->name - 1);
    if (fpu_alloc(t)) panic("out of memory for the idle thread");
    t->state = T_RUNNING;
    t->tid = 0;
    t->kfn = idle_loop;
    /* the boot/AP stack: an interrupt from ring 3 never arrives while idle runs */
    u64 rsp; __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    t->kstack_top = (rsp + 4096) & ~4095ull;
    c->idle = t;
    c->current = t;
    c->kstack_top = t->kstack_top;
}

void sched_init(void)
{
    __asm__ volatile("fninit");
    u32 mxcsr = 0x1F80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
    make_idle(&cpus[0], "idle0");
    sched_running = 1;
}

/* An application processor enters the scheduler (smp.c). */
void sched_start_ap(void)
{
    make_idle(this_cpu(), "idle");
    idle_loop(NULL);
}

/* The same after S3: the idle thread is there, its loop starts over. */
void sched_restart_ap(void)
{
    percpu_t *c = this_cpu();
    c->current = c->idle;
    c->idle->state = T_RUNNING;
    c->kstack_top = c->idle->kstack_top;
    cpu_set_rsp0(c->idle->kstack_top);
    c->need_resched = 0;
    idle_loop(NULL);
    for (;;) ;
}

/* The boot CPU: become idle forever. */
void sched_idle_forever(void) { idle_loop(NULL); }
