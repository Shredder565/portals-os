/*
 * s3app.c - a Win32 program that sends the machine to sleep and lives through
 * it: SetSuspendState returns after waking, the window gets WM_POWERBROADCAST
 * (PBT_APMSUSPEND, then PBT_APMRESUMEAUTOMATIC), an open file, a thread, the
 * FPU, the clocks and a thread that keeps the disk busy go on.
 *   s3app [FILE]       (FILE: kept open across the sleep; default C:\S3APP.TXT)
 */
#include <windows.h>
#include <stdio.h>

typedef BOOLEAN (WINAPI *suspend_fn)(BOOLEAN, BOOLEAN, BOOLEAN);
static volatile LONG got_suspend, got_resume, got_user, order, ticks_ok = 1, stop;

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_POWERBROADCAST) {
        if (w == 4) { got_suspend = InterlockedIncrement(&order); printf("s3app: PBT_APMSUSPEND\n"); }
        if (w == 0x12) { got_resume = InterlockedIncrement(&order); printf("s3app: PBT_APMRESUMEAUTOMATIC\n"); }
        if (w == 7) { got_user = InterlockedIncrement(&order); printf("s3app: PBT_APMRESUMESUSPEND\n"); }
        fflush(stdout);
        return TRUE;
    }
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI spin(void *p)                      /* a thread that computes all the time; clocks never go back */
{
    (void)p;
    LARGE_INTEGER a, b;
    volatile double x = 1.0;
    DWORD t = GetTickCount();
    QueryPerformanceCounter(&a);
    while (!stop) {
        for (int i = 0; i < 1000; i++) x = x * 1.0000001 + 0.5 / x;
        QueryPerformanceCounter(&b);
        DWORD t2 = GetTickCount();
        if (b.QuadPart < a.QuadPart || t2 < t || !(x > 0)) ticks_ok = 0;
        a = b; t = t2;
    }
    return 0;
}

static char io_path[300];
static volatile LONG io_ok = 1, io_rounds;
static DWORD WINAPI disk_work(void *p)                 /* the disk is busy when the machine falls asleep */
{
    (void)p;
    static unsigned char a[65536], b[65536];
    for (unsigned r = 0; !stop; r++) {
        for (unsigned i = 0; i < sizeof a; i++) a[i] = (unsigned char)(i * 7 + r);
        HANDLE f = CreateFileA(io_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        DWORD n = 0, k = 0;
        BOOL w = f != INVALID_HANDLE_VALUE;
        for (int i = 0; w && i < 8; i++) w = WriteFile(f, a, sizeof a, &n, NULL) && n == sizeof a;
        w = w && FlushFileBuffers(f) && SetFilePointer(f, 3 * sizeof a, NULL, FILE_BEGIN) == 3 * sizeof a && ReadFile(f, b, sizeof b, &k, NULL);
        if (!w || memcmp(a, b, sizeof a)) io_ok = 0;
        CloseHandle(f);
        if (!DeleteFileA(io_path)) io_ok = 0;
        io_rounds++;
    }
    return 0;
}

static volatile LONG ret = -1;
static DWORD WINAPI sleeper(void *p)
{
    Sleep(500);
    printf("s3app: calling SetSuspendState\n"); fflush(stdout);
    ret = ((suspend_fn)p)(FALSE, FALSE, FALSE);
    printf("s3app: SetSuspendState returned %ld\n", ret); fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "C:\\S3APP.TXT";
    suspend_fn f = (suspend_fn)(void *)GetProcAddress(LoadLibraryA("powrprof.dll"), "SetSuspendState");
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "s3app";
    RegisterClassA(&wc);
    HWND h = CreateWindowA("s3app", "S3", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 300, 200, NULL, NULL, wc.hInstance, NULL);
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    WriteFile(file, "before ", 7, &n, NULL);
    FILETIME t0, t1;
    GetSystemTimeAsFileTime(&t0);
    HANDLE th = CreateThread(NULL, 0, spin, NULL, 0, NULL);
    snprintf(io_path, sizeof io_path, "%s.IO", path);
    HANDLE io = CreateThread(NULL, 0, disk_work, NULL, 0, NULL);
    CreateThread(NULL, 0, sleeper, (void *)f, 0, NULL);
    DWORD end = GetTickCount() + 120000;
    MSG m;
    while (GetTickCount() < end && !(ret >= 0 && got_resume)) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        Sleep(20);
    }
    Sleep(500);
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
    stop = 1;
    WaitForSingleObject(th, 5000);
    if (WaitForSingleObject(io, 60000)) io_ok = 0;    /* the round that was under way when the machine slept must end, and be right */
    LONG rounds = io_rounds;
    GetSystemTimeAsFileTime(&t1);
    BOOL w = WriteFile(file, "after\r\n", 7, &n, NULL) && FlushFileBuffers(file);
    char back[32] = "";
    SetFilePointer(file, 0, NULL, FILE_BEGIN);
    ReadFile(file, back, 14, &n, NULL);
    CloseHandle(file);
    unsigned long long secs = ((((unsigned long long)t1.dwHighDateTime << 32) | t1.dwLowDateTime) - (((unsigned long long)t0.dwHighDateTime << 32) | t0.dwLowDateTime)) / 10000000;
    int ok = ret == 1 && got_suspend && got_resume > got_suspend && ticks_ok && io_ok && rounds > 0 && w && !strcmp(back, "before after\r\n");
    char line[400];                                          /* in one piece: the kernel logs from other CPUs meanwhile */
    int len = snprintf(line, sizeof line, "RESULT s3app %s ret=%ld suspend=%ld resume=%ld user=%ld clocks=%ld file=%d disk=%ld/%ld seconds=%llu\n", ok ? "OK" : "FAILED", ret, got_suspend, got_resume, got_user, ticks_ok, w, io_ok, rounds, secs);
    fflush(stdout);
    DWORD wrote;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)len, &wrote, NULL);
    if (h) DestroyWindow(h);
    return ok ? 0 : 1;
}
