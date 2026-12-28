/* dllimp.exe - imports tdll.dll implicitly (import library): the loader
 * maps it before main, DllMain gets DLL_PROCESS_ATTACH (static load),
 * threads get DLL_THREAD_ATTACH/DETACH and their own copy of the DLL's TLS
 * variable, C++ exceptions thrown in the DLL are caught here, an
 * ordinal-only export and a data export are found with GetProcAddress, and
 * a CPU exception inside DLL code unwinds to an __except1 block here. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdexcept>

extern "C" {
__declspec(dllimport) int tdll_add(int, int);
__declspec(dllimport) void tdll_counts(int *);
__declspec(dllimport) int tdll_tls_get(void);
__declspec(dllimport) void tdll_tls_set(int);
__declspec(dllimport) void tdll_throw(int);
__declspec(dllimport) int tdll_static_load(void);
__declspec(dllimport) int tdll_fault(volatile int *);
}

static volatile LONG tls_ok;
static DWORD WINAPI worker(void *arg)
{
    int id = (int)(INT_PTR)arg;
    if (tdll_tls_get() == 100) { tdll_tls_set(id); if (tdll_tls_get() == id) InterlockedIncrement(&tls_ok); }
    Sleep(20);
    if (tdll_tls_get() != id) InterlockedDecrement(&tls_ok);
    return 0;
}

static DWORD fault_code;
extern "C" long WINAPI fault_filter(EXCEPTION_POINTERS *ep, void *frame)
{
    (void)frame;
    fault_code = ep->ExceptionRecord->ExceptionCode;
    return EXCEPTION_EXECUTE_HANDLER;
}
static volatile int *volatile bad_ptr;
static __attribute__((noinline)) int fault_in_dll(void)
{
    volatile int reached = 0;
#ifndef _WIN64                    /* GCC has no __try for i386; tests/wow64/msvc/seh32.cpp does this there */
    fault_code = EXCEPTION_ACCESS_VIOLATION; return 0;
#endif
    __try1(fault_filter)
    tdll_fault(bad_ptr);
    reached = 1;
    __except1
    return reached;
}

int main(void)
{
    int c0[4], c1[4], fails = 0;
    tdll_counts(c0);
    if (c0[0] != 1 || tdll_static_load() != 1) { printf("attach count %d static %d\n", c0[0], tdll_static_load()); fails++; }
    if (tdll_add(40, 2) != 42) fails++;

    tdll_tls_set(5);
    HANDLE t[2];
    for (int i = 0; i < 2; i++) t[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)(i + 7), 0, NULL);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    for (int i = 0; i < 2; i++) CloseHandle(t[i]);
    tdll_counts(c1);
    int tattach = c1[2] - c0[2], tdetach = c1[3] - c0[3];
    if (tls_ok != 2 || tdll_tls_get() != 5) { printf("tls_ok %ld main %d\n", tls_ok, tdll_tls_get()); fails++; }
    if (tattach != 2 || tdetach != 2) fails++;

    int caught = 0;
    try { tdll_throw(1); } catch (const std::exception &e) { if (!strcmp(e.what(), "thrown in tdll")) caught++; }
    try { tdll_throw(2); } catch (int v) { if (v == 42) caught++; }
    if (caught != 2) fails++;

    int reached = fault_in_dll();
    if (reached || fault_code != EXCEPTION_ACCESS_VIOLATION) { printf("fault in dll: reached %d code 0x%lx\n", reached, fault_code); fails++; }

    HMODULE h = GetModuleHandleA("tdll.dll");
    typedef int (*ifn)(void);
    ifn secret = (ifn)GetProcAddress(h, MAKEINTRESOURCEA(7));
    int sv = secret ? secret() : 0;
    int *data = (int *)GetProcAddress(h, "tdll_data");
    if (sv != 777 || !data || *data != 1234) fails++;
    if ((void *)GetProcAddress(h, "tdll_add") != (void *)tdll_add) fails++;
    if ((void *)GetProcAddress(h, MAKEINTRESOURCEA(1)) != (void *)tdll_add) fails++;
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(h, path, sizeof path);
    if (n < 9 || _stricmp(path + n - 9, "\\tdll.dll")) { printf("module file name %s\n", path); fails++; }

    printf("RESULT dllimp %s attach=%d threads=%d/%d caught=%d ordinal=%d\n", fails ? "FAIL" : "OK",
           c1[0], tattach, tdetach, caught, sv);
    return fails;
}
