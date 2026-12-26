/* threads.c - threads and synchronization: two worker threads add to one
 * counter under a critical section (the total must be exact), signal events
 * that main waits for with WaitForMultipleObjects, then a mutex, a
 * semaphore, an SRW lock + condition variable (producer/consumer), and two
 * CPU-bound threads that must both make progress (preemptive scheduling). */
#include <stdio.h>
#include <windows.h>

#define ITER 20000
static CRITICAL_SECTION cs;
static volatile long counter;
static HANDLE done[2];

static DWORD WINAPI adder(void *arg) {
    int id = (int)(INT_PTR)arg;
    for (int i = 0; i < ITER; i++) {
        EnterCriticalSection(&cs);
        long v = counter;            /* deliberately not atomic: the lock must make it exact */
        if ((i & 1023) == 0) Sleep(0);
        counter = v + 1;
        LeaveCriticalSection(&cs);
    }
    SetEvent(done[id]);
    return 100 + id;
}

static HANDLE mutex, sem;
static int in_mutex, mutex_bad;
static DWORD WINAPI mutex_user(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; i++) {
        WaitForSingleObject(mutex, INFINITE);
        if (in_mutex++) mutex_bad = 1;
        Sleep(0);
        in_mutex--;
        ReleaseMutex(mutex);
    }
    return 0;
}

static SRWLOCK srw = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static int queue[16], qn, produced_sum, consumed_sum;
static DWORD WINAPI producer(void *arg) {
    (void)arg;
    for (int i = 1; i <= 100; i++) {
        AcquireSRWLockExclusive(&srw);
        while (qn == 16) SleepConditionVariableSRW(&cv, &srw, INFINITE, 0);
        queue[qn++] = i;
        produced_sum += i;
        WakeAllConditionVariable(&cv);
        ReleaseSRWLockExclusive(&srw);
    }
    return 0;
}

static volatile int stop;
/* a cache line pair each: counters side by side make two CPUs fight over one line, and on some the same one always wins */
static struct { volatile unsigned long long n; char pad[248]; } __attribute__((aligned(256))) spins[2];
static DWORD WINAPI spinner(void *arg) {
    int id = (int)(INT_PTR)arg;
    while (!stop) spins[id].n++;
    return 0;
}

int main(void) {
    InitializeCriticalSection(&cs);
    done[0] = CreateEventA(NULL, TRUE, FALSE, NULL);
    done[1] = CreateEventA(NULL, TRUE, FALSE, NULL);
    DWORD tid[2];
    HANDLE t[2];
    for (int i = 0; i < 2; i++) t[i] = CreateThread(NULL, 0, adder, (void *)(INT_PTR)i, 0, &tid[i]);
    DWORD w = WaitForMultipleObjects(2, done, TRUE, 10000);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    DWORD c0 = 0, c1 = 0;
    GetExitCodeThread(t[0], &c0);
    GetExitCodeThread(t[1], &c1);
    printf("counter=%ld wait=%lu exitcodes=%lu,%lu tids=%lu,%lu main=%lu\n", counter, w, c0, c1,
           tid[0], tid[1], GetCurrentThreadId());
    int ok = counter == 2 * ITER && w == WAIT_OBJECT_0 && c0 == 100 && c1 == 101 && tid[0] != tid[1];

    /* WaitForSingleObject with a timeout on an event nobody sets */
    HANDLE never = CreateEventA(NULL, FALSE, FALSE, NULL);
    DWORD t0 = GetTickCount();
    DWORD wt = WaitForSingleObject(never, 100);
    DWORD el = GetTickCount() - t0;
    ok &= wt == WAIT_TIMEOUT && el >= 90 && el < 1000;

    /* mutex: only one owner at a time */
    mutex = CreateMutexA(NULL, FALSE, NULL);
    HANDLE m[3];
    for (int i = 0; i < 3; i++) m[i] = CreateThread(NULL, 0, mutex_user, NULL, 0, NULL);
    WaitForMultipleObjects(3, m, TRUE, INFINITE);
    ok &= !mutex_bad;

    /* semaphore: count 2, a third wait times out */
    sem = CreateSemaphoreA(NULL, 2, 2, NULL);
    int s1 = WaitForSingleObject(sem, 0) == WAIT_OBJECT_0, s2 = WaitForSingleObject(sem, 0) == WAIT_OBJECT_0;
    int s3 = WaitForSingleObject(sem, 0) == WAIT_TIMEOUT;
    LONG prev = -1;
    ReleaseSemaphore(sem, 2, &prev);
    ok &= s1 && s2 && s3 && prev == 0;

    /* producer / consumer on an SRW lock and a condition variable */
    HANDLE p = CreateThread(NULL, 0, producer, NULL, 0, NULL);
    for (int got = 0; got < 100; got++) {
        AcquireSRWLockExclusive(&srw);
        while (qn == 0) SleepConditionVariableSRW(&cv, &srw, INFINITE, 0);
        consumed_sum += queue[--qn];
        WakeAllConditionVariable(&cv);
        ReleaseSRWLockExclusive(&srw);
    }
    WaitForSingleObject(p, INFINITE);
    ok &= produced_sum == 5050 && consumed_sum == 5050;

    /* two CPU-bound threads: both must run (the timer preempts them) */
    HANDLE sp[2];
    for (int i = 0; i < 2; i++) sp[i] = CreateThread(NULL, 0, spinner, (void *)(INT_PTR)i, 0, NULL);
    Sleep(300);
    stop = 1;
    WaitForMultipleObjects(2, sp, TRUE, INFINITE);
    unsigned long long a = spins[0].n, b = spins[1].n;
    double ratio = a > b ? (double)b / a : (double)a / b;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    printf("spinners: %llu %llu (ratio %.2f)\n", a, b, ratio);
    /* one CPU: our scheduler shares it. More: each has its own, and how fast that is, is up to the machine (a busy host) */
    ok &= a > 0 && b > 0 && ratio > (si.dwNumberOfProcessors > 1 ? 0.02 : 0.2);

    for (int i = 0; i < 2; i++) { CloseHandle(t[i]); CloseHandle(done[i]); CloseHandle(sp[i]); }
    for (int i = 0; i < 3; i++) CloseHandle(m[i]);
    CloseHandle(p); CloseHandle(never); CloseHandle(mutex); CloseHandle(sem);
    DeleteCriticalSection(&cs);
    printf("RESULT threads %s counter=%ld\n", ok ? "OK" : "FAIL", counter);
    return ok ? 0 : 1;
}
