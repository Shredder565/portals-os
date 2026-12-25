/* waits.c - APCs, timers, thread pool, fibers, and the user-mode locks. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include "t.h"

static volatile LONG apcs, timers, works, waits_, once_n, fls_n;
static VOID CALLBACK apc(ULONG_PTR p) { apcs += (LONG)p; }
static VOID CALLBACK tapc(void *a, DWORD lo, DWORD hi) { (void)lo; (void)hi; (*(volatile LONG *)a)++; }
static VOID CALLBACK tq(void *a, BOOLEAN f) { (void)f; InterlockedIncrement((LONG *)a); }
static VOID CALLBACK work(PTP_CALLBACK_INSTANCE i, void *c, PTP_WORK w) { (void)i; (void)w; Sleep(1); InterlockedIncrement((LONG *)c); }
static VOID CALLBACK pt(PTP_CALLBACK_INSTANCE i, void *c, PTP_TIMER t) { (void)i; (void)t; InterlockedIncrement((LONG *)c); }
static VOID CALLBACK pw(PTP_CALLBACK_INSTANCE i, void *c, PTP_WAIT w, TP_WAIT_RESULT r) { (void)i; (void)w; if (r == WAIT_OBJECT_0) InterlockedIncrement((LONG *)c); }
static BOOL CALLBACK once(INIT_ONCE *o, void *p, void **ctx) { (void)o; (void)p; Sleep(5); InterlockedIncrement(&once_n); *ctx = (void *)0x40; return TRUE; }
static VOID CALLBACK fls_gone(void *v) { fls_n += (LONG)(LONG_PTR)v; }

static SRWLOCK srw = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static INIT_ONCE io = INIT_ONCE_STATIC_INIT;
static volatile LONG shared_now, shared_max, total, go;
static DWORD fls;
static DWORD WINAPI locker(void *a)
{
    (void)a;
    void *ctx;
    FlsSetValue(fls, (void *)1);
    InitOnceExecuteOnce(&io, once, NULL, &ctx);
    AcquireSRWLockShared(&srw);
    while (!go) SleepConditionVariableSRW(&cv, &srw, INFINITE, CONDITION_VARIABLE_LOCKMODE_SHARED);
    LONG k = InterlockedIncrement(&shared_now);
    while (k > shared_max) shared_max = k;
    Sleep(20);
    InterlockedDecrement(&shared_now);
    ReleaseSRWLockShared(&srw);
    for (int i = 0; i < 2000; i++) { AcquireSRWLockExclusive(&srw); total++; ReleaseSRWLockExclusive(&srw); }
    return ctx == (void *)0x40;
}
static volatile LONG addr;
static DWORD WINAPI waker(void *a) { (void)a; Sleep(20); addr = 1; WakeByAddressAll((void *)&addr); return 0; }

static void *main_fiber;
static int trail[8], nt;
static VOID CALLBACK fiber(void *p) { for (int i = 0; ; i++) { trail[nt++] = (int)(LONG_PTR)p * 10 + i; double d = 1.5 * i; (void)d; SwitchToFiber(main_fiber); } }

int main(void)
{
    HANDLE me;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CHECK(QueueUserAPC(apc, me, 1) && QueueUserAPC(apc, me, 10));
    Sleep(5);
    CHECK(apcs == 0);                                       /* not an alertable wait */
    CHECK(SleepEx(100, TRUE) == WAIT_IO_COMPLETION && apcs == 11);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL), ev2 = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(SignalObjectAndWait(ev, ev2, 10, FALSE) == WAIT_TIMEOUT && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
    /* waitable timers */
    HANDLE tm = CreateWaitableTimerA(NULL, FALSE, NULL);
    LARGE_INTEGER due;
    due.QuadPart = -200000;
    volatile LONG hits = 0;
    ULONGLONG t0 = GetTickCount64();
    CHECK(SetWaitableTimer(tm, &due, 10, tapc, (void *)&hits, FALSE));
    CHECK(WaitForSingleObject(tm, 2000) == WAIT_OBJECT_0 && GetTickCount64() - t0 >= 19);
    CHECK(SleepEx(500, TRUE) == WAIT_IO_COMPLETION && hits >= 1);
    CHECK(CancelWaitableTimer(tm));
    while (SleepEx(0, TRUE) == WAIT_IO_COMPLETION) { }
    CHECK(WaitForSingleObject(tm, 0) == WAIT_TIMEOUT || WaitForSingleObject(tm, 40) == WAIT_TIMEOUT);
    /* the timer queue and the thread pool */
    HANDLE q;
    CHECK(CreateTimerQueueTimer(&q, NULL, tq, (void *)&timers, 5, 5, 0));
    Sleep(200);
    CHECK(DeleteTimerQueueTimer(NULL, q, INVALID_HANDLE_VALUE) && timers >= 3);
    LONG was = timers;
    Sleep(30);
    CHECK(timers == was);
    PTP_WORK w = CreateThreadpoolWork(work, (void *)&works, NULL);
    for (int i = 0; i < 50; i++) SubmitThreadpoolWork(w);
    WaitForThreadpoolWorkCallbacks(w, FALSE);
    CHECK(works == 50);
    CloseThreadpoolWork(w);
    PTP_TIMER pti = CreateThreadpoolTimer(pt, (void *)&timers, NULL);
    LONGLONG d = -50000;
    timers = 0;
    SetThreadpoolTimer(pti, (FILETIME *)&d, 0, 0);
    Sleep(100);
    WaitForThreadpoolTimerCallbacks(pti, FALSE);
    CHECK(timers == 1);
    CloseThreadpoolTimer(pti);
    PTP_WAIT pwa = CreateThreadpoolWait(pw, (void *)&waits_, NULL);
    SetThreadpoolWait(pwa, ev, NULL);
    SetEvent(ev);
    Sleep(100);
    WaitForThreadpoolWaitCallbacks(pwa, FALSE);
    CHECK(waits_ == 1);
    CloseThreadpoolWait(pwa);
    HANDLE rw;
    CHECK(RegisterWaitForSingleObject(&rw, ev, tq, (void *)&waits_, INFINITE, WT_EXECUTEDEFAULT));
    SetEvent(ev);
    Sleep(100);
    CHECK(waits_ == 2 && UnregisterWaitEx(rw, INVALID_HANDLE_VALUE));
    /* shared and exclusive locks, a condition variable, one-time initialisation, fiber-local storage */
    fls = FlsAlloc(fls_gone);
    HANDLE th[8];
    for (int i = 0; i < 8; i++) th[i] = CreateThread(NULL, 0, locker, NULL, 0, NULL);
    Sleep(30);
    AcquireSRWLockExclusive(&srw); go = 1; ReleaseSRWLockExclusive(&srw);
    WakeAllConditionVariable(&cv);
    CHECK(WaitForMultipleObjects(8, th, TRUE, 20000) == WAIT_OBJECT_0);
    DWORD code, all = 1;
    for (int i = 0; i < 8; i++) { GetExitCodeThread(th[i], &code); all &= code; }
    CHECK(all == 1 && once_n == 1 && total == 16000 && shared_max > 1 && fls_n == 8);
    CHECK(TryAcquireSRWLockShared(&srw) && TryAcquireSRWLockShared(&srw) && !TryAcquireSRWLockExclusive(&srw));
    ReleaseSRWLockShared(&srw); ReleaseSRWLockShared(&srw);
    LONG zero = 0;
    HANDLE wk = CreateThread(NULL, 0, waker, NULL, 0, NULL);
    while (addr == 0) CHECK(WaitOnAddress(&addr, &zero, 4, 5000));
    CHECK(!WaitOnAddress(&addr, (LONG[]){ 1 }, 4, 10) && GetLastError() == ERROR_TIMEOUT);
    WaitForSingleObject(wk, INFINITE);
    /* fibers */
    CHECK(!IsThreadAFiber());
    main_fiber = ConvertThreadToFiber((void *)5);
    CHECK(main_fiber && IsThreadAFiber() && GetFiberData() == (void *)5);
    void *f1 = CreateFiber(0, fiber, (void *)1), *f2 = CreateFiber(0, fiber, (void *)2);
    SwitchToFiber(f1); SwitchToFiber(f2); SwitchToFiber(f1); SwitchToFiber(f2);
    CHECK(nt == 4 && trail[0] == 10 && trail[1] == 20 && trail[2] == 11 && trail[3] == 21);
    DeleteFiber(f1); DeleteFiber(f2);
    CHECK(ConvertFiberToThread() && !IsThreadAFiber());
    DONE("waits");
}
