/*
 * msitest.exe machine|user DIR [ROUNDS SEED] - installs, changes, breaks and removes the packages of mkpkg.py through msi.dll and looks at what is there.
 * "machine" needs an elevated token; "user" (a standard token) installs only per-user packages. With ROUNDS and SEED: only damaged packages.
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <msi.h>
#include <msiquery.h>
#include <shlobj.h>
#include <stdio.h>

static int bad, good; static char D[260], T[260], prog[260];
#define CK(c, ...) do { const int ok_ = (c) != 0; char b_[400]; snprintf(b_, 400, __VA_ARGS__); printf("%s %s\n", ok_ ? "ok  " : "FAIL", b_); fflush(stdout); if (ok_) good++; else { bad++; showlog(); } } while (0)
static void showlog(void)
{
    static int shown; FILE *f = _wfopen(L"C:\\msitest.log", L"rb"); if (!f || shown++ > 3) return;
    MsiEnableLogA(0, NULL, 0); WCHAR l[400]; int n = 0, tot = 0; while (fgetws(l, 1, f) || 0) { }
    fseek(f, 0, SEEK_END); long z = ftell(f), a = z > 5000 ? z - 5000 : 2; fseek(f, a & ~1L, SEEK_SET); (void)n; (void)tot;
    WCHAR *b = calloc(1, 6000); const size_t k = fread(b, 2, 2500, f); b[k] = 0; printf("--- log ---\n%ls\n--- end ---\n", b); free(b); fclose(f);
}
static UINT inst(const char *pkg, const char *props)
{
    char p[300]; snprintf(p, 300, "%s\\%s.msi", D, pkg); MsiEnableLogA(INSTALLLOGMODE_VERBOSE, "C:\\msitest.log", 0);
    const UINT e = MsiInstallProductA(p, props); MsiEnableLogA(0, NULL, 0); return e;
}
static char *rd(const char *f, char *b, int n) { char p[400]; snprintf(p, 400, "%s\\%s", T, f); FILE *h = fopen(p, "rb"); b[0] = 0; if (!h) return NULL; const size_t k = fread(b, 1, (size_t)n - 1, h); b[k] = 0; fclose(h); return b; }
static int is(const char *f) { char p[400]; snprintf(p, 400, "%s\\%s", T, f); return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }
static int same(const char *f, const char *want) { char b[400]; return rd(f, b, 400) && !strcmp(b, want); }
static DWORD size(const char *f) { char p[400]; WIN32_FILE_ATTRIBUTE_DATA a; snprintf(p, 400, "%s\\%s", T, f); return GetFileAttributesExA(p, 0, &a) ? a.nFileSizeLow : (DWORD)-1; }
static char *reg(HKEY r, const char *k, const char *n, DWORD *t) { static BYTE b[2000]; HKEY h; DWORD z = 1998; memset(b, 0, sizeof b); if (RegOpenKeyExA(r, k, 0, KEY_READ, &h)) return NULL; const LONG e = RegQueryValueExA(h, n, NULL, t, b, &z); RegCloseKey(h); return e ? NULL : (char *)b; }
#define UNI "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
#define CODE(n) "{" n "-1111-4222-8333-0123456789AB}"
#define V1 CODE("00000100")
#define V2 CODE("00000200")
static void v1_there(const char *when)
{
    char b[400], w[400]; DWORD t;
    CK(same("readme.txt", "Read me, version 1\r\n") && same("old.txt", "only in 1.0") && same("extra.txt", "the extra feature\r\n") && !is("rare.txt"), "%s: files of 1.0", when);
    CK(size("big.dat") == 300000 && size("rnd.dat") == 70000 && size("empty.dat") == 0, "%s: sizes", when);
    snprintf(w, 400, "%s\\", T);
    char *v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Dir", &t); CK(v && t == REG_SZ && !strcmp(v, w), "%s: registry text %s", when, v ? v : "(none)");
    strcat(w, "readme.txt"); v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "File", &t); CK(v && !strcmp(v, w), "%s: registry [#file]", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Num", &t); CK(v && t == REG_DWORD && *(int *)v == 42, "%s: registry number", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Bin", &t); CK(v && t == REG_BINARY && !memcmp(v, "\x0A\x1B\xFF", 3), "%s: registry binary", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Exp", &t); CK(v && t == REG_EXPAND_SZ && !strcmp(v, "%SystemRoot%\\x"), "%s: registry expandable", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Multi", &t); CK(v && t == REG_MULTI_SZ && !memcmp(v, "one\0two\0", 9), "%s: registry list", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Hash", &t); CK(v && t == REG_SZ && !strcmp(v, "#5"), "%s: registry ##", when);
    v = reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "FromDll", &t); CK(v && (!strcmp(v, "Portals Test/1.0.0") || !strcmp(when, "after the rollback")), "%s: a DLL custom action set a property: %s", when, v ? v : "(none)");
    CK(same("deferred.txt", "deferred ok"), "%s: a deferred DLL action ran with CustomActionData", when);
    snprintf(w, 400, "%s\\test.ini", T); GetPrivateProfileStringA("Main", "Path", "", b, 400, w); snprintf(w, 400, "%s\\x", T); CK(!strcmp(b, w), "%s: INI value %s", when, b);
    const char *ek = "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment"; v = reg(HKEY_LOCAL_MACHINE, ek, "MSITEST_HOME", &t); snprintf(w, 400, "%s\\", T); CK(v && !strcmp(v, w), "%s: environment variable", when);
    v = reg(HKEY_LOCAL_MACHINE, ek, "Path", &t); CK(v && strstr(v, w), "%s: PATH %s", when, v ? v : "(none)");
    v = reg(HKEY_LOCAL_MACHINE, UNI V1, "DisplayName", &t); CK(v && !strcmp(v, "Portals Test"), "%s: the entry for Installed apps", when);
    v = reg(HKEY_LOCAL_MACHINE, UNI V1, "UninstallString", &t); CK(v && !_stricmp(v, "MsiExec.exe /X" V1), "%s: UninstallString %s", when, v ? v : "(none)");
    DWORD n = 400; CK(MsiQueryProductStateA(V1) == INSTALLSTATE_DEFAULT && !MsiGetProductInfoA(V1, INSTALLPROPERTY_VERSIONSTRING, b, &n) && !strcmp(b, "1.0.0"), "%s: MsiQueryProductState, MsiGetProductInfo", when);
    char lnk[300]; SHGetFolderPathA(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, lnk); strcat(lnk, "\\Msi Test.lnk"); CK(GetFileAttributesA(lnk) != INVALID_FILE_ATTRIBUTES, "%s: the shortcut %s", when, lnk);
}
static void gone(const char *when)
{
    char lnk[300]; DWORD t; char *v;
    CK(!is("readme.txt") && !is("big.dat") && !is("old.txt") && !is("extra.txt") && !is("new.txt"), "%s: the files are gone", when);
    CK(!reg(HKEY_LOCAL_MACHINE, "SOFTWARE\\MsiTest", "Dir", &t) && !reg(HKEY_LOCAL_MACHINE, UNI V1, "DisplayName", &t) && !reg(HKEY_LOCAL_MACHINE, UNI V2, "DisplayName", &t), "%s: the registry is clean", when);
    v = reg(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", "Path", &t); CK(!v || !strstr(v, "MsiTest"), "%s: PATH is as before", when);
    CK(!reg(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", "MSITEST_HOME", &t), "%s: the variable is gone", when);
    CK(MsiQueryProductStateA(V1) == INSTALLSTATE_UNKNOWN && MsiQueryProductStateA(V2) == INSTALLSTATE_UNKNOWN, "%s: no product", when);
    SHGetFolderPathA(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, lnk); strcat(lnk, "\\Msi Test.lnk"); CK(GetFileAttributesA(lnk) == INVALID_FILE_ATTRIBUTES, "%s: no shortcut", when);
}
static void small(const char *pkg, const char *code, const char *props, UINT want, const char *what)
{
    const UINT e = inst(pkg, props); CK(e == want, "%s: %s (%u)", pkg, what, e);
    if (!want) { CK(is("a.txt") && size("b.dat") == 300000, "%s: files", pkg); const UINT r = MsiConfigureProductA(code, 0, INSTALLSTATE_ABSENT); CK(!r && !is("a.txt") && !is("b.dat"), "%s: removed (%u)", pkg, r); }
    else CK(!is("a.txt") && !is("b.dat") && MsiQueryProductStateA(code) == INSTALLSTATE_UNKNOWN, "%s: nothing is left", pkg);
}
static void machine(void)
{
    char b[400]; UINT e; MSIHANDLE h, q, r; DWORD n;
    snprintf(b, 400, "%s\\v1.msi", D); e = MsiOpenDatabaseA(b, (LPCSTR)0, &h); CK(!e, "MsiOpenDatabase (%u)", e);
    e = MsiDatabaseOpenViewA(h, "SELECT `File`, `FileSize`, `Component`.`Attributes` FROM `File`, `Component` WHERE `File`.`Component_` = `Component`.`Component` AND `FileSize` > 100 ORDER BY `File`", &q); if (!e) e = MsiViewExecute(q, 0);
    char row[200] = ""; while (!e && !MsiViewFetch(q, &r)) { n = 60; char s[60]; MsiRecordGetStringA(r, 1, s, &n); sprintf(row + strlen(row), "%s:%d ", s, MsiRecordGetInteger(r, 2)); MsiCloseHandle(r); }
    MsiCloseHandle(q); MsiCloseHandle(h); CK(!strcmp(row, "big:300000 rnd:70000 "), "SQL: a join with a condition and an order: %s", row);

    e = inst("v1", ""); CK(!e, "1.0 installs (%u)", e); v1_there("1.0");
    snprintf(b, 400, "%s\\readme.txt", T); DeleteFileA(b); e = inst("v1", "REINSTALL=ALL REINSTALLMODE=omus"); CK(!e && same("readme.txt", "Read me, version 1\r\n"), "repair puts a deleted file back (%u)", e);
    e = inst("v1", "ADDLOCAL=Rare"); CK(!e && is("rare.txt") && is("extra.txt"), "a feature is added (%u)", e);
    e = inst("v1", "REMOVE=Extra"); CK(!e && !is("extra.txt") && is("readme.txt"), "a feature is removed (%u)", e);
    e = inst("v1", "ADDLOCAL=Extra"); CK(!e && is("extra.txt"), "and is added again (%u)", e);
    e = inst("v1", "REMOVE=Rare"); CK(!e && !is("rare.txt"), "the other one is removed (%u)", e);
    e = inst("v2bad", ""); CK(e == 1603, "an upgrade that fails at its end: 1603 (%u)", e); v1_there("after the rollback"); CK(!is("new.txt"), "after the rollback: nothing of 2.0");
    e = inst("v2", ""); CK(!e, "2.0 upgrades (%u)", e);
    CK(same("readme.txt", "Read me, version 2\r\n") && !is("old.txt") && !is("extra.txt") && is("new.txt") && size("big.dat") == 300000, "2.0: files");
    CK(MsiQueryProductStateA(V1) == INSTALLSTATE_UNKNOWN && MsiQueryProductStateA(V2) == INSTALLSTATE_DEFAULT, "2.0 replaced 1.0");
    char c[40]; CK(!MsiEnumRelatedProductsA(CODE("000000AA"), 0, 0, c) && !strcmp(c, V2) && MsiEnumRelatedProductsA(CODE("000000AA"), 0, 1, c) == ERROR_NO_MORE_ITEMS, "MsiEnumRelatedProducts");
    e = inst("v1", ""); CK(e == 1603 && same("readme.txt", "Read me, version 2\r\n"), "a downgrade is refused (%u)", e);
    n = 400; INSTALLSTATE st = MsiGetComponentPathA(V2, CODE("00000001"), b, &n); CK(st == INSTALLSTATE_LOCAL && strstr(b, "readme.txt"), "MsiGetComponentPath %s", b);
    e = MsiConfigureProductA(V2, 0, INSTALLSTATE_ABSENT); CK(!e, "2.0 is removed (%u)", e); gone("removed"); CK(same("keep.txt", "permanent"), "a permanent component stays");
    e = MsiConfigureProductA(V2, 0, INSTALLSTATE_ABSENT); CK(e == ERROR_UNKNOWN_PRODUCT, "removing it twice: 1605 (%u)", e);
    snprintf(b, 400, "INSTALLDIR=\"C:\\Other place\\x\" ADDLOCAL=Main"); strcpy(c, T); (void)c; e = inst("v1", b); strcpy(T, "C:\\Other place\\x"); CK(!e && is("readme.txt") && !is("extra.txt"), "another folder and ADDLOCAL on the command line (%u)", e);
    e = inst("v1", "REMOVE=ALL"); CK(!e && !is("readme.txt"), "removed from there (%u)", e); strcpy(T, prog);

    small("fail", CODE("00000300"), "", 1603, "a failing action at the end undoes everything"); CK(!is("deferred.txt"), "fail: the rollback action ran");
    small("crash", CODE("00000310"), "", 1603, "an action that crashes fails the installation, not the engine");
    small("script", CODE("00000330"), "", 1603, "a script action is refused, not skipped");
    e = inst("exe", ""); CK(!e && same("exe.txt", "ran 1.0\n"), "exe: an EXE custom action ran (%u)", e); snprintf(b, 400, "%s\\exe.txt", T); DeleteFileA(b); CK(!MsiConfigureProductA(CODE("00000340"), 0, INSTALLSTATE_ABSENT), "exe: removed");
    small("launch", CODE("00000350"), "", 1603, "a launch condition that is not met"); small("launch", CODE("00000350"), "FEATURE_X=1", 0, "and one that is");
    small("external", CODE("00000360"), "", 0, "a cabinet beside the package"); small("lzx", CODE("00000370"), "", 0, "an LZX cabinet"); small("missing", CODE("00000380"), "", 1603, "a cabinet that is not there");
    small("evil", CODE("00000390"), "", 1603, "a file name with ..\\ is refused"); CK(GetFileAttributesA("C:\\evil.txt") == INVALID_FILE_ATTRIBUTES && GetFileAttributesA("C:\\Program Files\\evil.txt") == INVALID_FILE_ATTRIBUTES, "evil: nothing outside the folder");
    small("evil2", CODE("000003A0"), "", 1603, "a folder name with ..\\ is refused"); CK(GetFileAttributesA("C:\\EvilDir") == INVALID_FILE_ATTRIBUTES, "evil2: nothing outside");
    e = inst("cut", ""); CK(e && e != 1603, "half a package: refused (%u)", e); e = inst("junk", ""); CK(e != 0, "a damaged package: refused (%u)", e); e = inst("nothere", ""); CK(e == ERROR_INSTALL_PACKAGE_OPEN_FAILED, "no package: 1619 (%u)", e);
}
/* damaged packages in a process of their own: any answer will do, but no crash and no hang. (The file readers are fuzzed on the host;
 * this is for what comes after them: conditions, formatted text, folders, sequences, actions.) */
static void damaged(int rounds, unsigned long long z)
{
    static const char *const src[] = { "plain", "plain", "exe", "launch" }; int crash = 0, hang = 0, in = 0;
#define RND(n) (z = z * 6364136223846793005ull + 1442695040888963407ull, (unsigned)(z >> 33) % (unsigned)(n))
    for (int i = 0; i < rounds; i++) {
        char p[300]; snprintf(p, 300, "%s\\%s.msi", D, src[i & 3]); FILE *f = fopen(p, "rb"); if (!f) break; fseek(f, 0, SEEK_END); const long n = ftell(f); unsigned char *b = malloc((size_t)n); rewind(f); fread(b, 1, (size_t)n, f); fclose(f);
        for (int k = 1 + (int)RND(12); k; k--) {
            long at = (long)RND(n); for (int t = 0; t < 100000 && i % 4 != 3; t++, at = (at + 1) % n) if (at > 4096 && at < n - 8 && b[at] >= '0' && b[at] < 127 && b[at + 1] >= '0' && b[at + 1] < 127 && b[at + 2] >= '0' && b[at + 2] < 127 && b[at - 1] >= ' ' && b[at - 1] < 127) break;       /* mostly within texts */
            if (at > 600) b[at] = (unsigned char)(RND(3) ? "()[]<>=!%~{}\\\"NOTANDR0123456789;:#$&?*-"[RND(42)] : RND(256));
        }
        f = fopen("C:\\DAMAGED.MSI", "wb"); fwrite(b, 1, (size_t)n, f); fclose(f); free(b);
        STARTUPINFOA si = { .cb = sizeof si }; PROCESS_INFORMATION pi; DWORD c = 0; char cl[] = "msiexec.exe /i C:\\DAMAGED.MSI /qn";
        if (!CreateProcessA(NULL, cl, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { crash++; break; }
        if (WaitForSingleObject(pi.hProcess, 60000)) { hang++; TerminateProcess(pi.hProcess, 1); printf("     round %d does not end\n", i); } GetExitCodeProcess(pi.hProcess, &c); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        if (c >= 0xC0000000u) { crash++; printf("     round %d: %08lx\n", i, c); } if (!c) { in++; char rm[] = "msiexec.exe /x C:\\DAMAGED.MSI /qn"; if (CreateProcessA(NULL, rm, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { WaitForSingleObject(pi.hProcess, 60000); GetExitCodeProcess(pi.hProcess, &c); if (c >= 0xC0000000u) crash++; CloseHandle(pi.hProcess); CloseHandle(pi.hThread); } }
    }
    DeleteFileA("C:\\DAMAGED.MSI"); CK(!crash && !hang, "%d damaged packages: %d crashes, %d do not end (%d were installed all the same)", rounds, crash, hang, in);
}
static void user(void)
{
    UINT e; DWORD t; char b[300]; SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, T); strcat(T, "\\MsiTest");
    e = inst("user", ""); CK(!e && is("a.txt") && size("b.dat") == 300000, "a per-user package installs without an administrator (%u)", e);
    char *v = reg(HKEY_CURRENT_USER, UNI CODE("00000320"), "DisplayName", &t); CK(v && !strcmp(v, "Msi user"), "its entry is in HKCU"); CK(!reg(HKEY_LOCAL_MACHINE, UNI CODE("00000320"), "DisplayName", &t), "and not in HKLM");
    STARTUPINFOA si = { .cb = sizeof si }; PROCESS_INFORMATION pi; snprintf(b, 300, "msiexec.exe /x " CODE("00000320") " /qn"); DWORD c = 99;
    if (CreateProcessA(NULL, b, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { WaitForSingleObject(pi.hProcess, INFINITE); GetExitCodeProcess(pi.hProcess, &c); } else c = 10000 + GetLastError();
    CK(!c && !is("a.txt") && MsiQueryProductStateA(CODE("00000320")) == INSTALLSTATE_UNKNOWN, "msiexec /x {code} /qn removes it (%lu)", c);
}
static DWORD run(char *cmd) { STARTUPINFOA si = { .cb = sizeof si }; PROCESS_INFORMATION pi; DWORD c = 99; if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 10000 + GetLastError(); WaitForSingleObject(pi.hProcess, INFINITE); GetExitCodeProcess(pi.hProcess, &c); return c; }
static void nsis(const char *exe, const char *comp)            /* an NSIS installer without its pages: /S /D= */
{
    char b[600], w[400]; DWORD t; char *v; strcpy(T, "C:\\Nsis dir"); snprintf(b, 600, "\"%s\\%s\" /S /D=%s", D, exe, T);
    DWORD c = run(b); CK(!c, "%s: silent installation (%lu)", comp, c);
    CK(same("readme.txt", "Read me, version 1\r\n") && size("big.dat") == 300000 && is("sub folder\\extra.txt") && !is("rare.txt"), "%s: files, folder names with spaces from /D=", comp);
    snprintf(w, 400, "ini=%s\r\nexec=3\r\nsystem=ok\r\nmuldiv=21\r\naccount=%s\r\nfull=ok\r\n", T, strstr(exe, "user") ? "User" : "Admin"); CK(same("log.txt", w), "%s: INI files, nsExec, System and UserInfo plug-ins: %s", comp, rd("log.txt", b, 400) ? b : "(none)");
    HKEY r = strstr(exe, "user") ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE; const char *k = strstr(exe, "user") ? "NsisUser" : "NsisTest"; snprintf(b, 600, UNI "%s", k);
    v = reg(r, b, "UninstallString", &t); snprintf(w, 400, "\"%s\\uninstall.exe\"", T); CK(v && !strcmp(v, w), "%s: registered for removal", comp);
    char l[300]; SHGetFolderPathA(NULL, CSIDL_PROGRAMS, NULL, 0, l); strcat(l, "\\Nsis Test\\Read me.lnk"); CK(GetFileAttributesA(l) != INVALID_FILE_ATTRIBUTES, "%s: a shortcut", comp);
    snprintf(b, 600, "\"%s\\uninstall.exe\" /S", T); c = run(b); for (int i = 0; i < 200 && (is("uninstall.exe") || GetFileAttributesA(T) != INVALID_FILE_ATTRIBUTES); i++) Sleep(100);       /* it copies itself to the temporary folder and goes on there */
    snprintf(b, 600, UNI "%s", k); CK(!c && GetFileAttributesA(T) == INVALID_FILE_ATTRIBUTES && !reg(r, b, "UninstallString", &t) && GetFileAttributesA(l) == INVALID_FILE_ATTRIBUTES, "%s: the uninstaller removes everything (%lu)", comp, c);
}
int main(int n, char **a)
{
    if (n < 3) return 2;
    strcpy(D, a[2]); SHGetFolderPathA(NULL, CSIDL_PROGRAM_FILES, NULL, 0, T); strcat(T, "\\MsiTest"); strcpy(prog, T); MsiSetInternalUI(INSTALLUILEVEL_NONE, NULL);
    if (n > 4) damaged(atoi(a[3]), (unsigned long long)atoll(a[4])); else if (!strcmp(a[1], "machine")) machine(); else user();
    if (n < 5) { char p[300]; const char *const x[][3] = { { "machine", "nsis-lzma.exe", "NSIS (LZMA)" }, { "machine", "nsis-zlib.exe", "NSIS (zlib)" }, { "machine", "nsis-bzip2.exe", "NSIS (bzip2)" }, { "user", "nsis-user.exe", "NSIS (per user)" } };
      for (int i = 0; i < 4; i++) { snprintf(p, 300, "%s\\%s", D, x[i][1]); if (!strcmp(a[1], x[i][0]) && GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) nsis(x[i][1], x[i][2]); } }
    if (n < 5 && !strcmp(a[1], "machine")) damaged(60, 99);
    printf("msitest %s: %d checks passed, %d failed\n", a[1], good, bad); fflush(stdout);
    return bad != 0;
}
