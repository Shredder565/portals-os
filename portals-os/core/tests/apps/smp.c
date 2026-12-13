/* smp.c - several CPUs: four CPU-bound threads record on which processors
 * (GetCurrentProcessorNumber) they run. With more than one CPU they must
 * land on different ones; with one CPU the test only checks they all ran. */
#include <stdio.h>
#include <windows.h>

static volatile LONG stop;
static volatile LONG64 masks[4];
static volatile unsigned long long work[4];

static DWORD WINAPI worker(void *arg) {
    int id = (int)(INT_PTR)arg;
    while (!stop) {
        work[id]++;
        if ((work[id] & 0xFFF) == 0) InterlockedOr64(&masks[id], 1LL << (GetCurrentProcessorNumber() & 63));
    }
    return 0;
}

int main(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    HANDLE t[4];
    for (int i = 0; i < 4; i++) t[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL);
    Sleep(600);
    stop = 1;
    WaitForMultipleObjects(4, t, TRUE, INFINITE);
    LONG64 all = 0;
    int ran = 1;
    for (int i = 0; i < 4; i++) { all |= masks[i]; ran &= work[i] > 0; CloseHandle(t[i]); }
    int cpus_used = __builtin_popcountll((unsigned long long)all);
    int ok = ran && (si.dwNumberOfProcessors < 2 || cpus_used >= 2);
    printf("RESULT smp %s cpus=%lu used=%d mask=0x%llx\n", ok ? "OK" : "FAIL", si.dwNumberOfProcessors, cpus_used,
           (unsigned long long)all);
    return ok ? 0 : 1;
}
