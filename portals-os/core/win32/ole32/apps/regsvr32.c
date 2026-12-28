/*
 * regsvr32.c - register or unregister a COM in-process server (built by
 * build.sh into \PORTALS\APPS, so the shell runs it as "regsvr32"):
 *
 *   regsvr32 [/u] [/s] [/i[:cmdline]] [/n] DLL...
 *
 * Loads the DLL, calls DllRegisterServer (or DllUnregisterServer with /u,
 * DllInstall with /i), prints the result on the console (Windows shows a
 * message box; /s is accepted and only keeps the success line short).
 * Exit code 0 on success, 3 if the DLL cannot be loaded, 4 if the entry
 * point is missing, 5 if the call failed (like Windows' regsvr32).
 */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

typedef HRESULT (WINAPI *entry_fn)(void);
static const char *u8(const wchar_t *w)            /* for printf: UTF-8 (the console's code page) */
{
    static char b[2][600];
    static int k;
    k ^= 1;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], sizeof b[k], NULL, NULL);
    return b[k];
}
typedef HRESULT (WINAPI *install_fn)(BOOL, LPCWSTR);

/* A 64-bit DLL in the 32-bit regsvr32 or the other way round (setup programs are 32-bit, their shell extensions 64-bit):
 * as in Windows, the other regsvr32 does it, with the same command line. */
static int other_kind(int *rc)
{
    const wchar_t *exe = sizeof(void *) == 4 ? L"C:\\PORTALS\\APPS\\regsvr32.exe" : L"C:\\PORTALS\\SYSWOW64\\regsvr32.exe";
    wchar_t b[2];
    if (GetEnvironmentVariableW(L"REGSVR32_OTHER", b, 2) || GetLastError() != ERROR_ENVVAR_NOT_FOUND) return 0;      /* we are the other one already */
    SetEnvironmentVariableW(L"REGSVR32_OTHER", L"1");
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 3;
    if (!CreateProcessW(exe, GetCommandLineW(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { SetLastError(ERROR_BAD_EXE_FORMAT); return 0; }
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    *rc = (int)code;
    return 1;
}

int wmain(int argc, wchar_t **argv)
{
    int unreg = 0, silent = 0, install = 0, noreg = 0, done = 0, rc = 0;
    const wchar_t *cmdline = L"";
    for (int i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if ((a[0] == '/' || a[0] == '-') && a[1]) {
            wchar_t c = (wchar_t)towlower(a[1]);
            if (c == 'u') unreg = 1;
            else if (c == 's') silent = 1;
            else if (c == 'n') noreg = 1;
            else if (c == 'i') { install = 1; if (a[2] == ':') cmdline = a + 3; }
            else { printf("regsvr32: unknown option %s\n", u8(a)); return 1; }
            continue;
        }
        done = 1;
        HMODULE h = LoadLibraryExW(a, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!h && GetLastError() == ERROR_BAD_EXE_FORMAT && other_kind(&rc)) return rc;
        if (!h) { printf("regsvr32: the module \"%s\" failed to load (error %lu)\n", u8(a), GetLastError()); rc = 3; continue; }
        HRESULT r = S_OK;
        if (!noreg) {
            const char *name = unreg ? "DllUnregisterServer" : "DllRegisterServer";
            entry_fn fn = (entry_fn)GetProcAddress(h, name);
            if (!fn) { printf("regsvr32: \"%s\" was loaded, but the entry point %s was not found\n", u8(a), name); rc = 4; FreeLibrary(h); continue; }
            r = fn();
            if (FAILED(r)) { printf("regsvr32: %s in \"%s\" failed with error code 0x%08lx\n", name, u8(a), (unsigned long)r); rc = 5; FreeLibrary(h); continue; }
        }
        if (install) {
            install_fn fi = (install_fn)GetProcAddress(h, "DllInstall");
            if (!fi) { printf("regsvr32: \"%s\" has no DllInstall\n", u8(a)); rc = 4; FreeLibrary(h); continue; }
            r = fi(!unreg, cmdline);
            if (FAILED(r)) { printf("regsvr32: DllInstall in \"%s\" failed with error code 0x%08lx\n", u8(a), (unsigned long)r); rc = 5; FreeLibrary(h); continue; }
        }
        if (silent) printf("regsvr32: %s: %s\n", u8(a), unreg ? "unregistered" : "registered");
        else printf("regsvr32: %s in %s succeeded.\n", unreg ? "DllUnregisterServer" : "DllRegisterServer", u8(a));
        FreeLibrary(h);
    }
    if (!done) { printf("usage: regsvr32 [/u] [/s] [/i[:cmdline]] [/n] dllname\n"); return 1; }
    return rc;
}
