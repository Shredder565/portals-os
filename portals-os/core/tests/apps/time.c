#include <stdio.h>
#include <windows.h>
int main(void) {
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    DWORD k0 = GetTickCount();
    ULONGLONG k64 = GetTickCount64();
    Sleep(50);
    QueryPerformanceCounter(&t1);
    DWORD k1 = GetTickCount();
    long long ms = (t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    int ok = f.QuadPart > 0 && t1.QuadPart > t0.QuadPart && k1 >= k0 && k64 >= k0 && ms >= 40 && ft.dwHighDateTime != 0;
    printf("freq=%lld elapsed_ms=%lld ticks=%lu\n", (long long)f.QuadPart, ms, (unsigned long)(k1 - k0));
    printf("RESULT time %s\n", ok ? "OK" : "FAIL");
    return 0;
}
