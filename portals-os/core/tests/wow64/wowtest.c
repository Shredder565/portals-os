/* wowtest.c - Windows around 32-bit programs: who is what (IsWow64Process2, GetNativeSystemInfo), the folders and the part
 * of the registry each kind has its own of, the environment, programs of one kind that start the other (standard and
 * inherited handles, exit codes), and NSIS installers. tests/wow64/build.sh compiles it for both kinds:
 *   wowtest                 the checks (wowtest.exe: 32-bit, wowtest64.exe: 64-bit; each also starts the other)
 *   wowtest child H         started by the other kind: reads a line from stdin, writes to stdout, sets the event H
 *   wowtest nsis FILE.exe   the installer FILE (setup.nsi) without its windows, what it installed, its uninstaller */
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
static int bad, n;
#define CHECK(c) do { n++; if (!(c)) { bad++; printf("  %s:%d: %s (error %lu)\n", __FILE__, __LINE__, #c, GetLastError()); } } while (0)
#define IS32 (sizeof(void *) == 4)
#define OTHER (IS32 ? "wowtest64.exe" : "wowtest.exe")
typedef BOOL (WINAPI *iw2_fn)(HANDLE, USHORT *, USHORT *);
#define K32(t, f) ((t)GetProcAddress(GetModuleHandleA("kernel32.dll"), f))
static int is(const char *var, const char *v) { char b[300] = ""; GetEnvironmentVariableA(var, b, sizeof b); if (strcmp(b, v)) printf("  %s=%s\n", var, b); return !strcmp(b, v); }
static int there(const char *f) { return GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES; }
static int reg_put(HKEY r, const char *k, REGSAM view, const char *v)
{
    HKEY h;
    if (RegCreateKeyExA(r, k, 0, NULL, 0, KEY_ALL_ACCESS | view, NULL, &h, NULL)) return 0;
    const LONG e = RegSetValueExA(h, "who", 0, REG_SZ, (const BYTE *)v, (DWORD)strlen(v) + 1);
    RegCloseKey(h);
    return !e;
}
static const char *reg_at(HKEY r, const char *k, REGSAM view, const char *name)
{
    static char b[300];
    DWORD z = sizeof b;
    HKEY h;
    b[0] = 0;
    if (RegOpenKeyExA(r, k, 0, KEY_READ | view, &h)) return "(no key)";
    if (RegQueryValueExA(h, name, NULL, NULL, (BYTE *)b, &z)) strcpy(b, "(no value)");
    RegCloseKey(h);
    return b;
}
static void reg_del(HKEY r, const char *k, REGSAM view) { RegDeleteKeyExA(r, k, view, 0); }
static DWORD run(char *cmd, int wait_ms)
{
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD c = 0xDEAD;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0xDEAD0000 | GetLastError();
    if (WaitForSingleObject(pi.hProcess, (DWORD)wait_ms)) { TerminateProcess(pi.hProcess, 1); c = 0xDEADDEAD; } else GetExitCodeProcess(pi.hProcess, &c);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return c;
}

static int child(const char *h)                               /* of the other kind: the environment was converted for us */
{
    char l[64] = "";
    if (!fgets(l, sizeof l, stdin)) return 90;
    l[strcspn(l, "\r\n")] = 0;
    char pf[100], pa[40], p6[40] = "(none)";
    GetEnvironmentVariableA("ProgramFiles", pf, sizeof pf); GetEnvironmentVariableA("PROCESSOR_ARCHITECTURE", pa, sizeof pa); GetEnvironmentVariableA("PROCESSOR_ARCHITEW6432", p6, sizeof p6);
    printf("got [%s] bits=%d pf=%s arch=%s w6432=%s kept=%s\n", l, (int)sizeof(void *) * 8, pf, pa, p6, getenv("KEPT") ? getenv("KEPT") : "");
    fflush(stdout);
    return SetEvent((HANDLE)(ULONG_PTR)strtoul(h, NULL, 10)) ? 77 : 78;
}
static void other_kind(void)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE ev = CreateEventA(&sa, TRUE, FALSE, NULL), ir, iw, or, ow;
    CHECK(CreatePipe(&ir, &iw, &sa, 0) && CreatePipe(&or, &ow, &sa, 0));
    SetHandleInformation(iw, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(or, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = { sizeof si };
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = ir; si.hStdOutput = ow; si.hStdError = ow;
    PROCESS_INFORMATION pi;
    char cmd[100], out[400], want[400];
    SetEnvironmentVariableA("KEPT", "yes");
    snprintf(cmd, sizeof cmd, "%s child %lu", OTHER, (unsigned long)(ULONG_PTR)ev);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    CHECK(ok);
    if (!ok) return;
    CloseHandle(ir); CloseHandle(ow);
    DWORD k, t = 0, code = 0;
    CHECK(WriteFile(iw, "line one\r\n", 10, &k, NULL));
    CloseHandle(iw);
    while (t < sizeof out - 1 && ReadFile(or, out + t, (DWORD)sizeof out - 1 - t, &k, NULL) && k) t += k;
    out[t] = 0;
    CHECK(WaitForSingleObject(pi.hProcess, 60000) == 0 && GetExitCodeProcess(pi.hProcess, &code) && code == 77);
    CHECK(WaitForSingleObject(ev, 0) == 0);                   /* the handle has the same number there */
    BOOL w = 9;
    CHECK(IsWow64Process(pi.hProcess, &w) && w == !IS32);
    snprintf(want, sizeof want, "got [line one] bits=%d pf=%s arch=%s w6432=%s kept=yes\r\n", IS32 ? 64 : 32, IS32 ? "C:\\Program Files" : "C:\\Program Files (x86)",
             IS32 ? "AMD64" : "x86", IS32 ? "(none)" : "AMD64");
    CHECK(!strcmp(out, want));
    if (strcmp(out, want)) printf("  its output: %s  expected:   %s", out, want);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); CloseHandle(or); CloseHandle(ev);
}

static int checks(void)
{
    USHORT pm = 1, nm = 1;
    BOOL w = 9;
    SYSTEM_INFO si, sn;
    char d[300], p[300];
    iw2_fn iw2 = K32(iw2_fn, "IsWow64Process2");
    CHECK(IsWow64Process(GetCurrentProcess(), &w) && w == IS32);
    CHECK(iw2 && iw2(GetCurrentProcess(), &pm, &nm) && pm == (IS32 ? IMAGE_FILE_MACHINE_I386 : 0) && nm == IMAGE_FILE_MACHINE_AMD64);
    GetSystemInfo(&si); GetNativeSystemInfo(&sn);
    CHECK(si.wProcessorArchitecture == (IS32 ? PROCESSOR_ARCHITECTURE_INTEL : PROCESSOR_ARCHITECTURE_AMD64) && sn.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64);
    CHECK(si.dwNumberOfProcessors == sn.dwNumberOfProcessors && (IS32 ? (ULONG_PTR)si.lpMaximumApplicationAddress == 0x7FFEFFFF : 1));

    /* folders */
    char sys[200], win[200], wow[200];
    CHECK(GetSystemDirectoryA(sys, 200) && GetWindowsDirectoryA(win, 200) && GetSystemWow64DirectoryA(wow, 200));
    snprintf(p, sizeof p, "%s\\SYSWOW64", win); CHECK(!lstrcmpiA(wow, p));
    snprintf(p, sizeof p, "%s\\portals32.dll", sys); CHECK(there(p) == IS32);            /* the system folder is the other one for 32-bit programs */
    snprintf(p, sizeof p, "%s\\portals32.dll", wow); CHECK(there(p));
    snprintf(p, sizeof p, "%s\\Sysnative\\explorer.exe", win); CHECK(there(p) == IS32);
    snprintf(p, sizeof p, "%s\\Sysnative\\portals32.dll", win); CHECK(!there(p));
    if (IS32) {
        PVOID old = (PVOID)5;
        snprintf(p, sizeof p, "%s\\portals32.dll", sys);
        CHECK(Wow64DisableWow64FsRedirection(&old) && !old && !there(p));
        CHECK(Wow64RevertWow64FsRedirection(old) && there(p));
    }
    CHECK(SHGetFolderPathA(NULL, CSIDL_PROGRAM_FILES, NULL, 0, d) == S_OK && !strcmp(d, IS32 ? "C:\\Program Files (x86)" : "C:\\Program Files") && there(d));
    CHECK(SHGetFolderPathA(NULL, CSIDL_PROGRAM_FILESX86, NULL, 0, d) == S_OK && !strcmp(d, "C:\\Program Files (x86)"));
    CHECK(is("ProgramFiles", IS32 ? "C:\\Program Files (x86)" : "C:\\Program Files") && is("ProgramFiles(x86)", "C:\\Program Files (x86)") && is("ProgramW6432", "C:\\Program Files"));
    CHECK(is("PROCESSOR_ARCHITECTURE", IS32 ? "x86" : "AMD64") && is("PROCESSOR_ARCHITEW6432", IS32 ? "AMD64" : ""));

    /* titles of every length (one of 40 characters and more used to damage the kernel's stack) */
    HWND top = CreateWindowExA(0, "STATIC", "x", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 400, 100, NULL, NULL, NULL, NULL);
    int good = top != NULL;
    for (int i = 1; i < 300; i += 7) { char t[300], u[300]; memset(t, 'A' + i % 26, sizeof t); t[i] = 0; SetWindowTextA(top, t); if (GetWindowTextA(top, u, sizeof u) != i || strcmp(t, u)) good = 0; }
    CHECK(good && DestroyWindow(top));

    /* registry */
#define T "Software\\Portals WoW test"
    const char *me = IS32 ? "32" : "64", *it = IS32 ? "64" : "32";
    const REGSAM ov = IS32 ? KEY_WOW64_64KEY : KEY_WOW64_32KEY, mv = IS32 ? KEY_WOW64_32KEY : KEY_WOW64_64KEY;
    CHECK(reg_put(HKEY_LOCAL_MACHINE, T, 0, me) && !strcmp(reg_at(HKEY_LOCAL_MACHINE, T, ov, "who"), "(no key)"));
    CHECK(reg_put(HKEY_LOCAL_MACHINE, T, ov, it) && !strcmp(reg_at(HKEY_LOCAL_MACHINE, T, 0, "who"), me) && !strcmp(reg_at(HKEY_LOCAL_MACHINE, T, mv, "who"), me));
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, "Software\\WOW6432Node\\Portals WoW test", 0, "who"), "32"));
    { HKEY s, t; char b[10] = ""; DWORD z = sizeof b;                                    /* one key at a time */
      CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE", 0, KEY_READ, &s) && !RegOpenKeyExA(s, "Portals WoW test", 0, KEY_READ, &t) && !RegQueryValueExA(t, "who", NULL, NULL, (BYTE *)b, &z) && !strcmp(b, me));
      RegCloseKey(t); RegCloseKey(s); }
    reg_del(HKEY_LOCAL_MACHINE, T, mv); reg_del(HKEY_LOCAL_MACHINE, T, ov);
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, T, mv, "who"), "(no key)") && !strcmp(reg_at(HKEY_LOCAL_MACHINE, T, ov, "who"), "(no key)"));
    CHECK(reg_put(HKEY_CURRENT_USER, T, 0, me) && !strcmp(reg_at(HKEY_CURRENT_USER, T, ov, "who"), me));       /* the user's part is the same for both */
    reg_del(HKEY_CURRENT_USER, T, 0);
#define C "Software\\Classes\\CLSID\\{0F0A0B0C-0001-0002-0003-000000000001}"
    CHECK(reg_put(HKEY_LOCAL_MACHINE, C, 0, me) && !strcmp(reg_at(HKEY_LOCAL_MACHINE, C, ov, "who"), "(no key)"));
    CHECK(!strcmp(reg_at(HKEY_CLASSES_ROOT, C + 17, 0, "who"), me) && !strcmp(reg_at(HKEY_CLASSES_ROOT, C + 17, ov, "who"), "(no key)"));
    reg_del(HKEY_LOCAL_MACHINE, C, mv);
    CHECK(reg_put(HKEY_LOCAL_MACHINE, "Software\\Classes\\.wowtest", 0, me) && !strcmp(reg_at(HKEY_CLASSES_ROOT, ".wowtest", ov, "who"), me));
    reg_del(HKEY_LOCAL_MACHINE, "Software\\Classes\\.wowtest", mv);
#define AP "Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\wowtest.exe"
    CHECK(reg_put(HKEY_LOCAL_MACHINE, AP, 0, me) && !strcmp(reg_at(HKEY_LOCAL_MACHINE, AP, ov, "who"), me));   /* shared */
    reg_del(HKEY_LOCAL_MACHINE, AP, 0);
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion", 0, "ProgramFilesDir"), IS32 ? "C:\\Program Files (x86)" : "C:\\Program Files"));
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, "CurrentBuild"), "22631"));

    other_kind();
    /* a DLL of the other kind does not load, but its resources do */
    CHECK(!LoadLibraryA(IS32 ? "C:\\PORTALS\\Sysnative\\msi.dll" : "C:\\PORTALS\\SYSWOW64\\msi.dll") && GetLastError() == ERROR_BAD_EXE_FORMAT);
    HMODULE m = LoadLibraryExA(IS32 ? "C:\\PORTALS\\APPS\\wowtest64.exe" : "C:\\PORTALS\\APPS\\wowtest.exe", NULL, LOAD_LIBRARY_AS_DATAFILE);
    CHECK(m != NULL);
    if (m) FreeLibrary(m);
    DWORD bt = 99;
    CHECK(GetBinaryTypeA(IS32 ? "C:\\PORTALS\\APPS\\wowtest64.exe" : "C:\\PORTALS\\APPS\\wowtest.exe", &bt) && bt == (IS32 ? SCS_64BIT_BINARY : SCS_32BIT_BINARY));
    /* 32-bit programs have 2 GB */
    if (IS32) {
        MEMORY_BASIC_INFORMATION mbi;
        CHECK(!VirtualAlloc((void *)0x80000000, 4096, MEM_RESERVE, PAGE_READWRITE) && !VirtualQuery((void *)0x80000000, &mbi, sizeof mbi));
        CHECK(!VirtualAlloc(NULL, 0x7F000000, MEM_RESERVE, PAGE_READWRITE));
        void *big = VirtualAlloc(NULL, 0x30000000, MEM_RESERVE, PAGE_READWRITE);
        CHECK(big && (ULONG_PTR)big < 0x50000000);
        VirtualFree(big, 0, MEM_RELEASE);
    }
    return bad;
}

static int nsis(const char *exe)                              /* setup.nsi with X86: into Program Files (x86) */
{
    static const char I[] = "C:\\Program Files (x86)\\NsisTest", U[] = "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NsisTest";
    char cmd[400], p[300], b[2000] = "";
    snprintf(cmd, sizeof cmd, "%s /S", exe);
    DWORD e = run(cmd, 300000);
    CHECK(e == 0);
    if (e) { printf("  %s: %lx\n", exe, e); return bad; }
    snprintf(p, sizeof p, "%s\\big.dat", I); CHECK(there(p));
    snprintf(p, sizeof p, "%s\\sub folder\\extra.txt", I); CHECK(there(p));
    snprintf(p, sizeof p, "%s\\rare.txt", I); CHECK(!there(p));
    snprintf(p, sizeof p, "%s\\log.txt", I);
    FILE *f = fopen(p, "rb");
    if (f) { b[fread(b, 1, sizeof b - 1, f)] = 0; fclose(f); }
    CHECK(strstr(b, "ini=C:\\Program Files (x86)\\NsisTest") && strstr(b, "exec=3") && strstr(b, "system=ok") && strstr(b, "muldiv=21") && strstr(b, "account=Admin") && strstr(b, "full=ok") && strstr(b, "wow=1"));
    if (!strstr(b, "wow=1")) printf("%s\n", b);
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, "Software\\WOW6432Node\\NsisTest", KEY_WOW64_64KEY, "Dir"), I));
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, U, KEY_WOW64_32KEY, "DisplayName"), "Nsis Test") && !strcmp(reg_at(HKEY_LOCAL_MACHINE, U, KEY_WOW64_64KEY, "DisplayName"), "(no key)"));
    snprintf(cmd, sizeof cmd, "\"%s\\ca.exe\" \"%s\\ran.txt\" \"it runs\" 5", I, I); CHECK(run(cmd, 60000) == 5);
    snprintf(p, sizeof p, "%s\\ran.txt", I); CHECK(there(p));
    snprintf(cmd, sizeof cmd, "\"%s\\uninstall.exe\" /S _?=%s", I, I);                    /* (_?=: in place, so that we can wait for it) */
    CHECK(run(cmd, 300000) == 0);
    snprintf(p, sizeof p, "%s\\big.dat", I); CHECK(!there(p));
    snprintf(p, sizeof p, "%s\\sub folder", I); CHECK(!there(p));
    CHECK(!strcmp(reg_at(HKEY_LOCAL_MACHINE, U, KEY_WOW64_32KEY, "DisplayName"), "(no key)"));
    snprintf(p, sizeof p, "%s\\uninstall.exe", I); DeleteFileA(p); RemoveDirectoryA(I);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "child")) return child(argv[2]);
    const int r = argc > 2 && !strcmp(argv[1], "nsis") ? nsis(argv[2]) : checks();
    printf("RESULT wowtest%s%s%s %s %d checks\n", IS32 ? "" : "64", argc > 2 ? " " : "", argc > 2 ? argv[2] : "", r ? "FAIL" : "OK", n);
    return r != 0;
}
