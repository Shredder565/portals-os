/* plat_posix.c - the platform layer on the build host (conformance harness): pthreads. */
#ifndef _WIN32
#define _GNU_SOURCE
#include "pgl.h"
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <sys/mman.h>

#define MAXT 16
static struct { plat_task_fn fn; void *ctx; int n; volatile int next; } job;
static pthread_t th[MAXT];
static sem_t sem_go[MAXT], sem_done;
static int pool_n, pool_up;

int plat_ncpu(void)
{
    const char *e = getenv("PGL_THREADS");
    if (e && atoi(e) > 0) return atoi(e);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 1 : (int)n;
}
u64 plat_usec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000u + (u64)t.tv_nsec / 1000u; }
void plat_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
void plat_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
static void run(int w) { for (;;) { int i = __atomic_fetch_add(&job.next, 1, __ATOMIC_SEQ_CST); if (i >= job.n) break; job.fn(job.ctx, i, w); } }
static void *worker(void *arg)
{
    int w = (int)(intptr_t)arg;
    for (;;) { sem_wait(&sem_go[w]); run(w); sem_post(&sem_done); }
    return NULL;
}
int plat_pool_size(void)
{
    if (!pool_up) {
        pool_n = plat_ncpu(); if (pool_n > MAXT) pool_n = MAXT;
        sem_init(&sem_done, 0, 0);
        for (int i = 1; i < pool_n; i++) { sem_init(&sem_go[i], 0, 0); pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i); }
        pool_up = 1;
    }
    return pool_n;
}
void plat_parallel(plat_task_fn fn, void *ctx, int n)
{
    int p = plat_pool_size();
    job.fn = fn; job.ctx = ctx; job.n = n; job.next = 0;
    if (p <= 1 || n <= 1) { run(0); return; }
    for (int i = 1; i < p; i++) sem_post(&sem_go[i]);
    run(0);
    for (int i = 1; i < p; i++) sem_wait(&sem_done);
}
void plat_pool_shutdown(void) { }
void *plat_exec_alloc(size_t n) { void *p = mmap(NULL, n, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? NULL : p; }
void plat_exec_ready(void *p, size_t n) { (void)p; (void)n; }
void plat_exec_free(void *p, size_t n) { if (p) munmap(p, n); }
void plat_lock(plat_mutex *m) { while (__atomic_exchange_n(&m->v, 1, __ATOMIC_ACQUIRE)) sched_yield(); }
void plat_unlock(plat_mutex *m) { __atomic_store_n(&m->v, 0, __ATOMIC_RELEASE); }
#endif
