/* dllload.exe - LoadLibrary / GetProcAddress / FreeLibrary at run time:
 * reference counts and DllMain, TLS of a DLL loaded after threads exist,
 * the search order (program folder, C:\PORTALS\SYSTEM), errors, two DLLs
 * with the same preferred base (one is relocated), forwarded exports (to a
 * DLL by name and by ordinal, to the built-in kernel32) and a delay-load
 * import (dly.dll is loaded on the first call). */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef int (*add_fn)(int, int);
typedef int (*ifn)(void);
typedef void (*counts_fn)(int *);
typedef DWORD (*pid_fn)(void);

static ifn tls_get;
static volatile int thread_tls = -1;
static HANDLE go;
static DWORD WINAPI early_thread(void *arg)
{
    (void)arg;
    WaitForSingleObject(go, INFINITE);         /* tdll.dll is loaded while we wait */
    thread_tls = tls_get();
    return 0;
}

int main(void)
{
    int fails = 0;
    if (GetModuleHandleA("tdll.dll")) { printf("tdll loaded too early\n"); fails++; }
    go = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE th = CreateThread(NULL, 0, early_thread, NULL, 0, NULL);
    Sleep(10);

    HMODULE h = LoadLibraryA("tdll");          /* ".dll" is added */
    if (!h) { printf("LoadLibrary(tdll) failed: %lu\n", GetLastError()); return 1; }
    add_fn add = (add_fn)GetProcAddress(h, "tdll_add");
    ifn secret = (ifn)GetProcAddress(h, MAKEINTRESOURCEA(7));
    counts_fn counts = (counts_fn)GetProcAddress(h, "tdll_counts");
    ifn stat = (ifn)GetProcAddress(h, "tdll_static_load");
    tls_get = (ifn)GetProcAddress(h, "tdll_tls_get");
    int c[4];
    counts(c);
    if (add(2, 3) != 5 || secret() != 777 || c[0] != 1 || stat() != 0) { printf("calls %d %d %d\n", c[0], secret(), stat()); fails++; }
    if (tls_get() != 100) fails++;
    SetEvent(go);
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    if (thread_tls != 100) { printf("TLS in a thread that existed before LoadLibrary: %d\n", thread_tls); fails++; }

    HMODULE h2 = LoadLibraryW(L"TDLL.DLL");
    if (h2 != h) fails++;
    FreeLibrary(h);
    if (GetModuleHandleA("tdll.dll") != h) { printf("unloaded too early\n"); fails++; }
    FreeLibrary(h2);
    int unloaded = GetModuleHandleA("tdll.dll") == NULL;
    if (!unloaded) fails++;

    SetLastError(0);
    if (LoadLibraryA("nosuch.dll") || GetLastError() != ERROR_MOD_NOT_FOUND) { printf("nosuch: %lu\n", GetLastError()); fails++; }
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (GetProcAddress(k32, "NoSuchFunction") || GetLastError() != ERROR_PROC_NOT_FOUND) fails++;
    if (GetProcAddress(k32, "GetCurrentProcessId") == NULL) fails++;

    /* two DLLs with the same preferred base */
    HMODULE r1 = LoadLibraryA("reloc1.dll"), r2 = LoadLibraryA("reloc2.dll");
    ifn chk1 = r1 ? (ifn)GetProcAddress(r1, "rel_check") : NULL, chk2 = r2 ? (ifn)GetProcAddress(r2, "rel_check") : NULL;
    int relocated = r1 && r2 && r1 != r2 && chk1 && chk2 && chk1() == 6 && chk2() == 6 && chk1() == 7;
    if (!relocated) { printf("relocation: %p %p\n", (void *)r1, (void *)r2); fails++; }

    /* forwarders and a delay-load import */
    HMODULE f = LoadLibraryA("fwd.dll");
    int fwd_ok = 0, delay_ok = 0;
    if (f) {
        add_fn fadd = (add_fn)GetProcAddress(f, "fwd_add");
        ifn fsecret = (ifn)GetProcAddress(f, "fwd_secret");
        pid_fn fpid = (pid_fn)GetProcAddress(f, "fwd_pid");
        fwd_ok = fadd && fsecret && fpid && fadd(20, 22) == 42 && fsecret() == 777 && fpid() == GetCurrentProcessId() &&
                 GetModuleHandleA("tdll.dll") != NULL && (void *)fpid == (void *)GetProcAddress(k32, "GetCurrentProcessId");
        add_fn fdelay = (add_fn)GetProcAddress(f, "fwd_delay");
        int before = GetModuleHandleA("dly.dll") != NULL;
        int v = fdelay ? fdelay(6, 7) : 0;
        delay_ok = !before && v == 42 && GetModuleHandleA("dly.dll") != NULL;
        FreeLibrary(f);
    }
    if (!fwd_ok || !delay_ok) { printf("forwarders %d delay-load %d\n", fwd_ok, delay_ok); fails++; }

    /* found in C:\PORTALS\SYSTEM (through the file system) */
    HMODULE s = LoadLibraryA("sysdll.dll");
    char path[MAX_PATH] = "";
    if (s) GetModuleFileNameA(s, path, sizeof path);
    if (!s || _stricmp(path, sizeof(void *) == 4 ? "C:\\PORTALS\\SYSWOW64\\sysdll.dll" : "C:\\PORTALS\\SYSTEM\\sysdll.dll")) { printf("sysdll: %p %s\n", (void *)s, path); fails++; }

    printf("RESULT dllload %s unloaded=%d relocated=%d forwarders=%d delayload=%d\n", fails ? "FAIL" : "OK",
           unloaded, relocated, fwd_ok, delay_ok);
    return fails;
}
