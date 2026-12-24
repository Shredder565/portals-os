/* plat_win32.c - the platform layer on Windows / Portals Core: Win32 threads and semaphores. */
#ifdef _WIN32
#include "pgl.h"
#include <windows.h>
#include <stdarg.h>

#define MAXT 16
static struct { plat_task_fn fn; void *ctx; int n; volatile LONG next; } job;
static HANDLE th[MAXT], sem_go[MAXT], sem_done;
static int pool_n, pool_up;

int plat_ncpu(void) { SYSTEM_INFO si; GetSystemInfo(&si); return si.dwNumberOfProcessors < 1 ? 1 : (int)si.dwNumberOfProcessors; }
u64 plat_usec(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (u64)(c.QuadPart / f.QuadPart) * 1000000u + (u64)(c.QuadPart % f.QuadPart) * 1000000u / (u64)f.QuadPart;
}
void plat_sleep_ms(int ms) { Sleep((DWORD)ms); }
void plat_log(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    OutputDebugStringA(b);
}
static void run(int w) { for (;;) { LONG i = InterlockedIncrement(&job.next) - 1; if (i >= job.n) break; job.fn(job.ctx, (int)i, w); } }
static DWORD WINAPI worker(LPVOID arg)
{
    int w = (int)(INT_PTR)arg;
    for (;;) { WaitForSingleObject(sem_go[w], INFINITE); run(w); ReleaseSemaphore(sem_done, 1, NULL); }
    return 0;
}
int plat_pool_size(void)
{
    if (!pool_up) {
        pool_n = plat_ncpu(); if (pool_n > MAXT) pool_n = MAXT;
        sem_done = CreateSemaphoreA(NULL, 0, 64, NULL);
        for (int i = 1; i < pool_n; i++) {
            sem_go[i] = CreateSemaphoreA(NULL, 0, 64, NULL);
            th[i] = CreateThread(NULL, 0, worker, (LPVOID)(INT_PTR)i, 0, NULL);
            if (!th[i] || !sem_go[i]) { pool_n = i; break; }
        }
        pool_up = 1;
    }
    return pool_n;
}
void plat_parallel(plat_task_fn fn, void *ctx, int n)
{
    int p = plat_pool_size();
    job.fn = fn; job.ctx = ctx; job.n = n; job.next = 0;
    if (p <= 1 || n <= 1) { run(0); return; }
    for (int i = 1; i < p; i++) ReleaseSemaphore(sem_go[i], 1, NULL);
    run(0);
    for (int i = 1; i < p; i++) WaitForSingleObject(sem_done, INFINITE);
}
void plat_pool_shutdown(void) { }
void *plat_exec_alloc(size_t n) { return VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE); }
void plat_exec_ready(void *p, size_t n) { FlushInstructionCache(GetCurrentProcess(), p, n); }
void plat_exec_free(void *p, size_t n) { (void)n; if (p) VirtualFree(p, 0, MEM_RELEASE); }
void plat_lock(plat_mutex *m) { while (InterlockedExchange(&m->v, 1)) Sleep(0); }
void plat_unlock(plat_mutex *m) { InterlockedExchange(&m->v, 0); }
#endif
