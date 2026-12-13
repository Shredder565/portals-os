/* sleep.c - Sleep(500) must take about half a second, measured both with
 * GetTickCount (the timer interrupt) and QueryPerformanceCounter (the TSC). */
#include <stdio.h>
#include <windows.h>
int main(void) {
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    DWORD t0 = GetTickCount();
    QueryPerformanceCounter(&q0);
    Sleep(500);
    QueryPerformanceCounter(&q1);
    DWORD ms = GetTickCount() - t0;
    long long qms = (q1.QuadPart - q0.QuadPart) * 1000 / f.QuadPart;
    int ok = ms >= 450 && ms <= 700 && qms >= 450 && qms <= 700;
    printf("RESULT sleep %s ms=%lu qpc_ms=%lld\n", ok ? "OK" : "FAIL", (unsigned long)ms, qms);
    return ok ? 0 : 1;
}
