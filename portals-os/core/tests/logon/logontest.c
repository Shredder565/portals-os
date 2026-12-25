/*
 * logontest.c - sessions, profiles, the missing access checks, privileges, UIPI, message
 * port names and COM permissions (tests/logon/run.sh). One program, several roles:
 *
 *   setup     (the elevated shell) folders, files, registry keys and classes with descriptors
 *   hold      (elevated, background) keeps two named sections and a window at High integrity
 *   user      (standard user alice) everything that must be refused, and what must work
 *   other     (standard user bob) alice's profile and settings are not his
 *   user2 / other2   after the restart: the hives and profiles are still there
 *   admin     (elevated) privileges an administrator holds but has to enable
 *   comsrv a|b|c, comcli, squat      out-of-process COM: access and launch permission, port names
 *   shell     the program Winlogon\Shell names in the desktop test: reports who it runs as, then
 *             plays the spy: every 0.4 s it tries to read the screen and the clipboard, and while
 *             both are refused (a secure desktop is up) to type the password with SendInput
 *   clipspy   (another user's background program) asks for the clipboard of the interactive session
 *   quit, shutdown
 */
#define COBJMACROS
#include "../security/comdisp.h"
#include <sddl.h>
#include <aclapi.h>
#include <shlobj.h>
#include <userenv.h>

/* Every line goes out in one write: printf writes in parts, and what other programs and the kernel say at that moment came
 * between them ("sid=S-1-5-21-...-303[gui] clipboard: ..."), so that run.sh and logon-test.py did not find the line. */
static int say(const char *fmt, ...)
{
    char b[2000]; DWORD w; va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof b) n = sizeof b - 1;
    fflush(stdout);
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, (DWORD)n, &w, NULL);
    return n;
}
#define printf say

static int checks, failed;
static void check(const char *name, int ok, const char *fmt, ...)
{
    char d[300] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    checks++;
    if (!ok) failed++;
    printf("check %s %s %s\n", name, ok ? "ok" : "FAILED", d);
}
static int result(const char *mode)
{
    printf("RESULT logontest %s %s checks=%d failed=%d\n", mode, failed ? "FAILED" : "OK", checks, failed);
    fflush(stdout);
    return failed ? 1 : 0;
}
static SECURITY_ATTRIBUTES *sa_of(const char *sddl, SECURITY_ATTRIBUTES *sa)
{
    sa->nLength = sizeof *sa; sa->bInheritHandle = FALSE; sa->lpSecurityDescriptor = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sa->lpSecurityDescriptor, NULL)) printf("bad sddl %s (%lu)\n", sddl, GetLastError());
    return sa;
}
static void put_file(const char *path, const char *text, const char *sddl)
{
    SECURITY_ATTRIBUTES sa;
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, sddl ? sa_of(sddl, &sa) : NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    if (h == INVALID_HANDLE_VALUE) { printf("cannot create %s (%lu)\n", path, GetLastError()); return; }
    WriteFile(h, text, (DWORD)strlen(text), &n, NULL);
    CloseHandle(h);
}
static void dacl_of(const char *path, char *out, int max)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    char *s = NULL;
    out[0] = 0;
    if (GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL, &sd)) return;
    if (ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &s, NULL)) { strncpy(out, s, max - 1); out[max - 1] = 0; LocalFree(s); }
    LocalFree(sd);
}
static void who(char *name, DWORD *il, int *elevated, char *sid, int sidmax)
{
    HANDLE t;
    DWORD n = 64;
    BYTE buf[128];
    TOKEN_ELEVATION te = { 0 };
    GetUserNameA(name, &n);
    *il = 0; *elevated = 0;
    if (sid) sid[0] = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return;
    if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) { PSID s = ((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid; *il = *GetSidSubAuthority(s, 0); }
    if (GetTokenInformation(t, TokenElevation, &te, sizeof te, &n)) *elevated = te.TokenIsElevated;
    if (sid && GetTokenInformation(t, TokenUser, buf, sizeof buf, &n)) { char *s; if (ConvertSidToStringSidA(((TOKEN_USER *)buf)->User.Sid, &s)) { strncpy(sid, s, sidmax - 1); sid[sidmax - 1] = 0; LocalFree(s); } }
    CloseHandle(t);
}
static int set_priv(const char *name, DWORD attr)        /* returns GetLastError of AdjustTokenPrivileges (0 = done) */
{
    HANDLE t;
    TOKEN_PRIVILEGES tp = { 1, { { { 0, 0 }, attr } } };
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return -1;
    LookupPrivilegeValueA(NULL, name, &tp.Privileges[0].Luid);
    AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL);
    int e = (int)GetLastError();
    CloseHandle(t);
    return e;
}
#define KEY "Software\\LgTest"
static int reg_mark(HKEY root, const char *sub, char *out, int max)      /* 0 = read */
{
    HKEY k;
    DWORD n = (DWORD)max, type;
    LONG e = RegOpenKeyExA(root, sub, 0, KEY_READ, &k);
    out[0] = 0;
    if (e) return (int)e;
    e = RegQueryValueExA(k, "Mark", NULL, &type, (BYTE *)out, &n);
    RegCloseKey(k);
    return (int)e;
}
static int reg_set_mark(const char *v)
{
    HKEY k;
    LONG e = RegCreateKeyExA(HKEY_CURRENT_USER, KEY, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    if (e) return (int)e;
    e = RegSetValueExA(k, "Mark", 0, REG_SZ, (const BYTE *)v, (DWORD)strlen(v) + 1);
    RegFlushKey(k);
    RegCloseKey(k);
    return (int)e;
}

/* ---- message ports of our own (advapi32 PortalsLpc*) ---------------------------------------- */
typedef struct { DWORD pid, integrity, flags, pad; BYTE sid[68]; char name[64]; } lpc_peer;
typedef struct { DWORD type, len; unsigned long long id, conn; DWORD pid, tid; } lpc_msg;
static DWORD (WINAPI *LpcCreate)(const char *, HANDLE *);
static DWORD (WINAPI *LpcCreateEx)(const char *, const char *, HANDLE *);
static DWORD (WINAPI *LpcConnectEx)(const char *, const void *, HANDLE *);
static DWORD (WINAPI *LpcPeer)(HANDLE, unsigned long long, lpc_peer *);
static DWORD (WINAPI *LpcReceive)(HANDLE, lpc_msg *, void *, DWORD, DWORD);
static void lpc_init(void)
{
    HMODULE a = GetModuleHandleA("advapi32.dll");
    LpcCreate = (void *)GetProcAddress(a, "PortalsLpcCreate"); LpcCreateEx = (void *)GetProcAddress(a, "PortalsLpcCreateEx");
    LpcConnectEx = (void *)GetProcAddress(a, "PortalsLpcConnectEx"); LpcPeer = (void *)GetProcAddress(a, "PortalsLpcPeer");
    LpcReceive = (void *)GetProcAddress(a, "PortalsLpcReceive");
}

/* ---- COM: three classes served by "logontest comsrv a|b|c" -------------------------------------- */
static const CLSID CLSID_A = { 0x4C470001, 0x1111, 0x4A6B, { 0x8C, 0x7D, 0x9E, 0x0F, 0x1A, 0x2B, 0x3C, 0x4D } };
static const CLSID CLSID_B = { 0x4C470002, 0x1111, 0x4A6B, { 0x8C, 0x7D, 0x9E, 0x0F, 0x1A, 0x2B, 0x3C, 0x4D } };
static const CLSID CLSID_C = { 0x4C470003, 0x1111, 0x4A6B, { 0x8C, 0x7D, 0x9E, 0x0F, 0x1A, 0x2B, 0x3C, 0x4D } };
#define CLS_A "{4C470001-1111-4A6B-8C7D-9E0F1A2B3C4D}"
#define CLS_B "{4C470002-1111-4A6B-8C7D-9E0F1A2B3C4D}"
#define CLS_C "{4C470003-1111-4A6B-8C7D-9E0F1A2B3C4D}"
#define APP_B "{4C4700B0-1111-4A6B-8C7D-9E0F1A2B3C4D}"
#define APP_C "{4C4700C0-1111-4A6B-8C7D-9E0F1A2B3C4D}"
static const wchar_t *const who_names[] = { L"Who", NULL };
static char srv_tag;
/* Who() -> "<client by CoQueryClientBlanket>|<GetUserName while impersonating>|<after reverting>" */
static HRESULT who_invoke(DispObj *o, DISPID id, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei)
{
    (void)o; (void)dp; (void)ei;
    if (id != 1) return DISP_E_MEMBERNOTFOUND;
    wchar_t out[200], *client = NULL;
    char imp[64] = "?", back[64] = "?";
    DWORD n = 64, authn = 0;
    HRESULT hq = CoQueryClientBlanket(&authn, NULL, NULL, NULL, NULL, (RPC_AUTHZ_HANDLE *)&client, NULL);
    HRESULT hi = CoImpersonateClient();
    GetUserNameA(imp, &n);
    CoRevertToSelf();
    n = 64; GetUserNameA(back, &n);
    swprintf(out, 200, L"%ls|%hs|%hs", SUCCEEDED(hq) && client ? client : L"?", imp, back);
    printf("comsrv %c: Who() called by %ls (blanket 0x%08lx authn %lu, impersonate 0x%08lx: %s, reverted: %s)\n", srv_tag, client ? client : L"?", hq, authn, hi, imp, back);
    V_VT(res) = VT_BSTR; V_BSTR(res) = SysAllocString(out);
    return S_OK;
}
static HRESULT WINAPI f_qi(IClassFactory *t, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IClassFactory)) { *out = t; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG WINAPI f_ref(IClassFactory *t) { (void)t; return 2; }
static HRESULT WINAPI f_create(IClassFactory *t, IUnknown *outer, REFIID iid, void **out)
{
    (void)t; (void)outer;
    DispObj *o = disp_new(who_names, who_invoke);
    if (!o) return E_OUTOFMEMORY;
    HRESULT hr = d_qi((IDispatch *)o, iid, out);
    d_release((IDispatch *)o);
    return hr;
}
static HRESULT WINAPI f_lock(IClassFactory *t, BOOL l) { (void)t; (void)l; return S_OK; }
static IClassFactoryVtbl f_vt = { f_qi, f_ref, f_ref, f_create, f_lock };
static IClassFactory factory = { &f_vt };
static int comsrv(char which)
{
    DWORD cookie = 0;
    srv_tag = which;
    HANDLE stop = CreateEventA(NULL, TRUE, FALSE, "LgStopEvent");
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const CLSID *c = which == 'a' ? &CLSID_A : which == 'b' ? &CLSID_B : &CLSID_C;
    if (SUCCEEDED(hr)) hr = CoRegisterClassObject(c, (IUnknown *)&factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
    printf("comsrv %c: class registered 0x%08lx (process %lu)\n", which, hr, GetCurrentProcessId());
    fflush(stdout);
    WaitForSingleObject(stop, 120000);
    CoRevokeClassObject(cookie);
    CoUninitialize();
    printf("comsrv %c: leaving\n", which);
    return 0;
}
static HRESULT call_who(const CLSID *c, char *out, int max)
{
    IDispatch *d = NULL;
    out[0] = 0;
    HRESULT hr = CoCreateInstance(c, NULL, CLSCTX_LOCAL_SERVER, &IID_IDispatch, (void **)&d);
    if (FAILED(hr)) return hr;
    OLECHAR *nm = (OLECHAR *)L"Who";
    DISPID id = 0;
    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    VARIANT res;
    VariantInit(&res);
    hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &nm, 1, 0, &id);
    if (SUCCEEDED(hr)) hr = IDispatch_Invoke(d, id, &IID_NULL, 0, DISPATCH_METHOD, &dp, &res, NULL, NULL);
    if (SUCCEEDED(hr) && V_VT(&res) == VT_BSTR) WideCharToMultiByte(CP_UTF8, 0, V_BSTR(&res), -1, out, max, NULL, NULL);
    VariantClear(&res);
    IDispatch_Release(d);
    return hr;
}

/* ---- roles -------------------------------------------------------------------------------------- */
#define D "C:\\LGTEST"
#define ADMIN_ONLY "D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)"
static int setup(void)
{
    SECURITY_ATTRIBUTES sa;
    char dacl[400];
    HKEY k;
    CreateDirectoryA(D, NULL);
    check("CreateDirectory + lpSecurityAttributes", CreateDirectoryA(D "\\PROT", sa_of(ADMIN_ONLY, &sa)), "%lu", GetLastError());
    put_file(D "\\PROT\\inner.txt", "inner", NULL);
    put_file(D "\\secret.txt", "secret", "D:P(A;;FA;;;BA)(A;;FA;;;SY)");
    dacl_of(D "\\secret.txt", dacl, sizeof dacl);
    check("CreateFile + lpSecurityAttributes: the new file has that DACL", strstr(dacl, "BA") && !strstr(dacl, "WD") && !strstr(dacl, "BU"), "%s", dacl);
    put_file(D "\\plain.txt", "plain", NULL);
    dacl_of(D "\\plain.txt", dacl, sizeof dacl);
    check("without one the folder's inheritable entries apply", strstr(dacl, "WD") != NULL, "%s", dacl);
    /* a file that is deleted and made again does not get the old descriptor back */
    DeleteFileA(D "\\secret2.txt");
    put_file(D "\\secret2.txt", "x", "D:P(A;;FA;;;BA)(A;;FA;;;SY)");
    DeleteFileA(D "\\secret2.txt");
    put_file(D "\\secret2.txt", "x", NULL);
    dacl_of(D "\\secret2.txt", dacl, sizeof dacl);
    check("a deleted file's descriptor does not stick to its name", strstr(dacl, "WD") != NULL, "%s", dacl);
    CreateDirectoryA(D "\\DC", sa_of("D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;;0x1200E9;;;BU)", &sa));     /* users: read + FILE_DELETE_CHILD */
    put_file(D "\\DC\\victim.txt", "v", NULL);
    CreateDirectoryA(D "\\NODC", sa_of("D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;;0x1200A9;;;BU)", &sa));   /* users: read only */
    put_file(D "\\NODC\\keep.txt", "k", NULL);
    CopyFileA("C:\\PORTALS\\APPS\\hello.exe", D "\\okexec.exe", FALSE);
    CopyFileA("C:\\PORTALS\\APPS\\hello.exe", D "\\noexec.exe", FALSE);
    sa_of("D:P(A;;FA;;;BA)(A;;FA;;;SY)(A;;0x120089;;;BU)", &sa);                                        /* users: read, not execute */
    check("SetFileSecurity (no execute for users)", SetFileSecurityA(D "\\noexec.exe", DACL_SECURITY_INFORMATION, sa.lpSecurityDescriptor), "%lu", GetLastError());
    /* registry: a key with its own descriptor at creation; COM classes */
    LONG e = RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\LgTest\\AdminOnly", 0, NULL, 0, KEY_ALL_ACCESS, sa_of("D:P(A;CI;KA;;;BA)(A;CI;KA;;;SY)", &sa), &k, NULL);
    check("RegCreateKeyEx + lpSecurityAttributes", e == 0, "%ld", e);
    if (!e) { RegSetValueExA(k, "Mark", 0, REG_SZ, (const BYTE *)"admin", 6); RegCloseKey(k); }
    RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\LgTest", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegSetValueExA(k, "Mark", 0, REG_SZ, (const BYTE *)"machine", 8); RegCloseKey(k);
    static const struct { const char *key, *name, *val; } reg[] = {
        { "CLSID\\" CLS_B, "AppID", APP_B }, { "AppID\\" APP_B, "AccessPermission", "D:(A;;0x1;;;WD)(A;;0x1;;;SY)" },
        { "CLSID\\" CLS_C, "AppID", APP_C }, { "AppID\\" APP_C, "LaunchPermission", "D:(A;;0x1;;;BA)(A;;0x1;;;SY)" },
        { "CLSID\\" CLS_C "\\LocalServer32", NULL, "logontest.exe comsrv c" },
    };
    for (unsigned i = 0; i < sizeof reg / sizeof reg[0]; i++) {
        e = RegCreateKeyExA(HKEY_CLASSES_ROOT, reg[i].key, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        if (!e) { e = RegSetValueExA(k, reg[i].name, 0, REG_SZ, (const BYTE *)reg[i].val, (DWORD)strlen(reg[i].val) + 1); RegCloseKey(k); }
        if (e) check("COM registration", 0, "%s %ld", reg[i].key, e);
    }
    /* port names that belong to one account (src/lpc.c): alice's, and SYSTEM's */
    {
        BYTE sidb[80]; DWORD sl = sizeof sidb, dl = 64; char dom[64], *ss = NULL; SID_NAME_USE use;
        BOOL ok = LookupAccountNameA(NULL, "alice", sidb, &sl, dom, &dl, &use) && ConvertSidToStringSidA(sidb, &ss);
        e = RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Portals\\PortOwners", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        if (ok && !e) {
            RegSetValueExA(k, "\\RPC Control\\lg-alice-svc", 0, REG_SZ, (const BYTE *)ss, (DWORD)strlen(ss) + 1);
            RegSetValueExA(k, "\\RPC Control\\lg-system-svc", 0, REG_SZ, (const BYTE *)"S-1-5-18", 9);
            RegCloseKey(k);
        }
        check("port names reserved for an account (PortOwners)", ok && !e, "%ld %s", e, ss ? ss : "");
    }
    return result("setup");
}

static LRESULT CALLBACK hold_proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static int hold(void)
{
    SECURITY_ATTRIBUTES sa;
    HANDLE s1 = CreateFileMappingA(INVALID_HANDLE_VALUE, sa_of("D:(A;;GA;;;BA)(A;;GA;;;SY)", &sa), PAGE_READWRITE, 0, 4096, "LgProtSection");
    HANDLE s2 = CreateFileMappingA(INVALID_HANDLE_VALUE, sa_of("D:(A;;GA;;;BA)(A;;GA;;;SY)(A;;GR;;;WD)", &sa), PAGE_READWRITE, 0, 4096, "LgReadSection");
    HANDLE s3 = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "Global\\LgGlobalSection");
    char *v = s2 ? MapViewOfFile(s2, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    if (v) strcpy(v, "section-data");
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = hold_proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "LgHighWnd";
    RegisterClassA(&wc);
    HWND h = CreateWindowExA(0, "LgHighWnd", "high-secret-title", 0, 0, 0, 10, 10, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    BOOL (WINAPI *filt)(HWND, UINT, DWORD, void *) = (void *)GetProcAddress(GetModuleHandleA("user32.dll"), "ChangeWindowMessageFilterEx");
    BOOL f = filt ? filt(h, WM_USER + 2, 1 /* MSGFLT_ALLOW */, NULL) : FALSE;
    char line[80], name[64]; DWORD il; int el;
    who(name, &il, &el, NULL, 0);
    snprintf(line, sizeof line, "%llu %lu", (unsigned long long)(ULONG_PTR)h, GetCurrentThreadId());
    put_file(D "\\hwnd.txt", line, NULL);
    printf("holder: sections %d %d %d (global as an administrator), window %p at integrity 0x%lx, filter WM_USER+2 %d\n", s1 != NULL, s2 != NULL, s3 != NULL, (void *)h, il, f);
    fflush(stdout);
    MSG m;
    int quit = 0;
    while (!quit && GetMessageA(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_USER + 1) printf("holder: UNEXPECTED WM_USER+1 arrived\n");
        if (m.message == WM_USER + 2) { printf("holder: got WM_USER+2 wparam=%d\n", (int)m.wParam); if (m.wParam == 99) quit = 1; }
        if (m.message == WM_CLOSE || m.message == WM_SETTEXT) printf("holder: UNEXPECTED message 0x%x\n", m.message);
        DispatchMessageA(&m);
    }
    char t[64] = "";
    GetWindowTextA(h, t, sizeof t);
    printf("holder: leaving, title=%s\n", t);
    return 0;
}

static int user(const char *me, int second)
{
    char buf[300], name[64], sid[96];
    DWORD il;
    int el;
    who(name, &il, &el, sid, sizeof sid);
    check("who", !_stricmp(name, me) && il == 0x2000 && !el, "%s il=0x%lx elevated=%d %s", name, il, el, sid);
    /* profile, environment, known folders */
    char want[100], got[MAX_PATH];
    snprintf(want, sizeof want, "C:\\Users\\%s", me);
    check("USERPROFILE", GetEnvironmentVariableA("USERPROFILE", buf, sizeof buf) && !_stricmp(buf, want), "%s", buf);
    check("USERNAME", GetEnvironmentVariableA("USERNAME", buf, sizeof buf) && !_stricmp(buf, me), "%s", buf);
    snprintf(want, sizeof want, "C:\\Users\\%s\\AppData\\Roaming", me);
    check("APPDATA", GetEnvironmentVariableA("APPDATA", buf, sizeof buf) && !_stricmp(buf, want), "%s", buf);
    snprintf(want, sizeof want, "C:\\Users\\%s\\AppData\\Local", me);
    check("LOCALAPPDATA", GetEnvironmentVariableA("LOCALAPPDATA", buf, sizeof buf) && !_stricmp(buf, want), "%s", buf);
    snprintf(want, sizeof want, "\\Users\\%s", me);
    check("HOMEDRIVE + HOMEPATH", GetEnvironmentVariableA("HOMEPATH", buf, sizeof buf) && !_stricmp(buf, want) && GetEnvironmentVariableA("HOMEDRIVE", got, sizeof got) && !strcmp(got, "C:"), "%s", buf);
    snprintf(want, sizeof want, "C:\\Users\\%s\\AppData\\Local\\Temp", me);
    check("TEMP", GetEnvironmentVariableA("TEMP", buf, sizeof buf) && !_stricmp(buf, want), "%s", buf);
    GetTempPathA(sizeof got, got);
    check("GetTempPath is the user's", !_strnicmp(got, want, strlen(want)), "%s", got);
    static const struct { int csidl; const char *rel; } kf[] = { { CSIDL_DESKTOPDIRECTORY, "Desktop" }, { CSIDL_PERSONAL, "Documents" }, { CSIDL_APPDATA, "AppData\\Roaming" }, { CSIDL_LOCAL_APPDATA, "AppData\\Local" }, { CSIDL_PROFILE, "" } };
    for (unsigned i = 0; i < sizeof kf / sizeof kf[0]; i++) {
        snprintf(want, sizeof want, "C:\\Users\\%s%s%s", me, kf[i].rel[0] ? "\\" : "", kf[i].rel);
        HRESULT hr = SHGetFolderPathA(NULL, kf[i].csidl, NULL, 0, got);
        check("known folder", hr == S_OK && !_stricmp(got, want) && (GetFileAttributesA(got) & FILE_ATTRIBUTE_DIRECTORY) && GetFileAttributesA(got) != INVALID_FILE_ATTRIBUTES, "%s 0x%lx", got, hr);
    }
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        wchar_t wd[MAX_PATH]; DWORD wn = MAX_PATH;
        snprintf(want, sizeof want, "C:\\Users\\%s", me);
        BOOL ok = GetUserProfileDirectoryW(tok, wd, &wn);
        WideCharToMultiByte(CP_UTF8, 0, wd, -1, got, sizeof got, NULL, NULL);
        check("GetUserProfileDirectory", ok && !_stricmp(got, want), "%s", got);
        CloseHandle(tok);
    }
    snprintf(buf, sizeof buf, "C:\\Users\\%s\\Documents\\mine.txt", me);
    put_file(buf, "mine", NULL);
    check("the user writes in its own profile", GetFileAttributesA(buf) != INVALID_FILE_ATTRIBUTES, "%s %lu", buf, GetLastError());
    /* HKEY_CURRENT_USER is this user's hive */
    char mark[64], val[64];
    snprintf(mark, sizeof mark, "%s-1", me);
    int e = reg_mark(HKEY_CURRENT_USER, KEY, val, sizeof val);
    if (!second) {
        check("HKCU: nothing of another user there yet", e == ERROR_FILE_NOT_FOUND, "%d %s", e, val);
        check("HKCU: write", reg_set_mark(mark) == 0, "");
        e = reg_mark(HKEY_CURRENT_USER, KEY, val, sizeof val);
        check("HKCU: read back", e == 0 && !strcmp(val, mark), "%d %s", e, val);
    } else check("HKCU: the setting survived the restart (hive C:\\Users\\<name>\\NTUSER.DAT)", e == 0 && !strcmp(val, mark), "%d %s", e, val);
    snprintf(buf, sizeof buf, "%s\\%s", sid, KEY);
    e = reg_mark(HKEY_USERS, buf, val, sizeof val);
    check("HKEY_USERS\\<own SID> is the same key", e == 0 && !strcmp(val, mark), "%d %s", e, val);
    snprintf(buf, sizeof buf, "C:\\Users\\%s\\NTUSER.DAT", me);
    check("the hive file is in the profile", second ? GetFileAttributesA(buf) != INVALID_FILE_ATTRIBUTES : 1, "%lu", GetLastError());
    if (second) return 0;
    return 1;
}

static int role_user(void)
{
    char buf[300];
    DWORD n;
    WIN32_FIND_DATAA fd;
    HANDLE h;
    user("alice", 0);
    /* directory listing, attributes, files with a descriptor from their creation */
    h = FindFirstFileA(D "\\PROT\\*", &fd);
    check("listing a protected folder is refused (FILE_LIST_DIRECTORY)", h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)h, GetLastError());
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    h = FindFirstFileA(D "\\*", &fd);
    check("... the folder above it lists", h != INVALID_HANDLE_VALUE, "%lu", GetLastError());
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    h = CreateFileA(D "\\PROT", GENERIC_READ, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    check("... nor can it be opened for reading", h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    SetLastError(0);
    check("GetFileAttributes of a file inside is refused", GetFileAttributesA(D "\\PROT\\inner.txt") == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    check("GetFileAttributes of the folder itself works (its parent may be listed)", GetFileAttributesA(D "\\PROT") != INVALID_FILE_ATTRIBUTES, "%lu", GetLastError());
    check("GetFileAttributes of an ordinary file", GetFileAttributesA(D "\\plain.txt") != INVALID_FILE_ATTRIBUTES, "%lu", GetLastError());
    h = CreateFileA(D "\\secret.txt", GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
    check("a file created with lpSecurityAttributes is closed to others", h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    /* delete-child */
    check("FILE_DELETE_CHILD on the folder deletes a file the user has no rights on", DeleteFileA(D "\\DC\\victim.txt"), "%lu", GetLastError());
    SetLastError(0);
    check("without it the delete is refused", !DeleteFileA(D "\\NODC\\keep.txt") && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    check("... and so is renaming it away", !MoveFileA(D "\\NODC\\keep.txt", D "\\moved.txt") && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    /* execute access */
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[80] = D "\\noexec.exe";
    SetLastError(0);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check("a program file without FILE_EXECUTE does not start", !ok && GetLastError() == ERROR_ACCESS_DENIED, "%d %lu", ok, GetLastError());
    if (ok) { WaitForSingleObject(pi.hProcess, 5000); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    SetLastError(0);
    HMODULE m = LoadLibraryExA(D "\\noexec.exe", NULL, 0);
    check("... nor is it mapped as a DLL", !m && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)m, GetLastError());
    strcpy(cmd, D "\\okexec.exe");
    ok = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check("the same program with execute access starts", ok, "%lu", GetLastError());
    if (ok) { WaitForSingleObject(pi.hProcess, 10000); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    /* named sections */
    SetLastError(0);
    h = OpenFileMappingA(FILE_MAP_READ, FALSE, "LgProtSection");
    check("a protected named section does not open", !h && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)h, GetLastError());
    SetLastError(0);
    h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "LgProtSection");
    check("... not through CreateFileMapping either", !h && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)h, GetLastError());
    SetLastError(0);
    h = OpenFileMappingA(FILE_MAP_WRITE, FALSE, "LgReadSection");
    check("a section that grants read only: not for writing", !h && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)h, GetLastError());
    h = OpenFileMappingA(FILE_MAP_READ, FALSE, "LgReadSection");
    char *v = h ? MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0) : NULL;
    check("... for reading it opens and maps", v && !strcmp(v, "section-data"), "%p %lu", (void *)h, GetLastError());
    SetLastError(0);
    check("... and the read handle does not map for writing", h && !MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    SetLastError(0);
    HANDLE g = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "Global\\LgUserGlobal");
    check("Global\\ sections need SeCreateGlobalPrivilege", !g && GetLastError() == ERROR_ACCESS_DENIED, "%p %lu", (void *)g, GetLastError());
    g = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "Local\\LgUserLocal");
    check("Local\\ sections do not", g != NULL, "%lu", GetLastError());
    /* registry key made with a descriptor */
    char val[64];
    check("a key created with lpSecurityAttributes is closed", reg_mark(HKEY_LOCAL_MACHINE, "SOFTWARE\\LgTest\\AdminOnly", val, sizeof val) == ERROR_ACCESS_DENIED, "%s", val);
    check("its parent is readable", reg_mark(HKEY_LOCAL_MACHINE, "SOFTWARE\\LgTest", val, sizeof val) == 0 && !strcmp(val, "machine"), "%s", val);
    /* privileges */
    SetLastError(0);
    check("ExitWindowsEx without SeShutdownPrivilege enabled", !ExitWindowsEx(EWX_SHUTDOWN, 0) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    SetLastError(0);
    check("InitiateSystemShutdown without it", !InitiateSystemShutdownA(NULL, NULL, 0, TRUE, FALSE) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    check("the privilege can be removed from the token", set_priv("SeShutdownPrivilege", SE_PRIVILEGE_REMOVED) == 0, "");
    check("... then it cannot be enabled", set_priv("SeShutdownPrivilege", SE_PRIVILEGE_ENABLED) == ERROR_NOT_ALL_ASSIGNED, "");
    SetLastError(0);
    check("... and shutting down stays refused", !ExitWindowsEx(EWX_REBOOT, 0) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    SYSTEMTIME st;
    GetSystemTime(&st);
    SetLastError(0);
    check("SetSystemTime without SeSystemtimePrivilege", !SetSystemTime(&st) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    check("REALTIME_PRIORITY_CLASS without SeIncreaseBasePriorityPrivilege becomes HIGH", SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS) && GetPriorityClass(GetCurrentProcess()) == HIGH_PRIORITY_CLASS, "0x%lx", GetPriorityClass(GetCurrentProcess()));
    LONG (WINAPI *load)(void *) = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtLoadDriver");
    check("NtLoadDriver without SeLoadDriverPrivilege", load && (DWORD)load(NULL) == 0xC0000061u, "0x%lx", load ? (DWORD)load(NULL) : 0);
    SetLastError(0);
    check("CreateSymbolicLink without SeCreateSymbolicLinkPrivilege", !CreateSymbolicLinkA(D "\\link", D "\\plain.txt", 0) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    /* message port names */
    HANDLE p = NULL, c = NULL;
    lpc_peer pr;
    BYTE sys_sid[12] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 }, tu[128];
    lpc_init();
    check("a well-known port name cannot be taken (\\PORTALS\\...)", LpcCreate("\\PORTALS\\scm-impostor", &p) == ERROR_ACCESS_DENIED, "");
    check("... nor \\RPC Control\\...", LpcCreate("\\RPC Control\\epmapper", &p) == ERROR_ACCESS_DENIED, "");
    check("a name of the user's own is fine", LpcCreate("\\LGTEST\\alice-port", &p) == 0 && p, "");
    {   /* CreateProcess + lpProcessAttributes: a process only SYSTEM may open */
        SECURITY_ATTRIBUTES psa;
        STARTUPINFOA si = { sizeof si };
        PROCESS_INFORMATION pi = { 0 }, pi2 = { 0 };
        char cl[64] = "logontest wait", cl2[64] = "logontest wait";
        BOOL ok = CreateProcessA(NULL, cl, sa_of("D:(A;;GA;;;SY)", &psa), NULL, FALSE, 0, NULL, NULL, &si, &pi);
        BOOL ok2 = CreateProcessA(NULL, cl2, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi2);
        SetLastError(0);
        HANDLE ph = ok ? OpenProcess(PROCESS_TERMINATE, FALSE, pi.dwProcessId) : NULL;
        DWORD pe = GetLastError();
        HANDLE ph2 = ok2 ? OpenProcess(PROCESS_TERMINATE, FALSE, pi2.dwProcessId) : NULL;
        check("CreateProcess + lpProcessAttributes: the process has that DACL (its creator cannot open it again)", ok && !ph && pe == ERROR_ACCESS_DENIED, "%d %p %lu", ok, (void *)ph, pe);
        check("... without one the creator can", ok2 && ph2 != NULL, "%d %lu", ok2, GetLastError());
        if (ph2) TerminateProcess(ph2, 0);
        if (pi.hProcess) TerminateProcess(pi.hProcess, 0);              /* the handle CreateProcess gave has full access */
    }
    HANDLE rp = NULL;
    DWORD re = LpcCreate("\\RPC Control\\lg-alice-svc", &rp);
    check("the name reserved for alice is hers to create", re == 0 && rp, "%lu", re);
    re = LpcCreate("\\RPC Control\\lg-system-svc", &rp);
    check("the name reserved for SYSTEM is not", re == ERROR_ACCESS_DENIED, "%lu", re);
    HKEY pk;
    check("the reservations cannot be changed by a user", RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Portals\\PortOwners", 0, KEY_SET_VALUE, &pk) == ERROR_ACCESS_DENIED, "");
    HANDLE tk;
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tk);
    GetTokenInformation(tk, TokenUser, tu, sizeof tu, &n);
    CloseHandle(tk);
    check("connect: the server must be who the client names (not alice)", LpcConnectEx("\\PORTALS\\scm", ((TOKEN_USER *)tu)->User.Sid, &c) == ERROR_ACCESS_DENIED, "");
    DWORD ce = LpcConnectEx("\\PORTALS\\scm", sys_sid, &c);
    memset(&pr, 0, sizeof pr);
    DWORD pe = ce ? 1 : LpcPeer(c, 0, &pr);
    check("connect: the service control manager is LocalSystem", ce == 0 && pe == 0 && (pr.flags & 2) && pr.integrity == 0x4000 && !strcmp(pr.name, "SYSTEM"), "%lu %lu flags=%lu il=0x%lx %s", ce, pe, pr.flags, pr.integrity, pr.name);
    /* UIPI: the holder's window is at High, we are at Medium */
    FILE *f = fopen(D "\\hwnd.txt", "r");
    unsigned long long hv = 0; unsigned long htid = 0;
    if (f) { if (fscanf(f, "%llu %lu", &hv, &htid) != 2) hv = 0; fclose(f); }
    HWND w = (HWND)(ULONG_PTR)hv;
    HMODULE u32m = GetModuleHandleA("user32.dll");
    DWORD (WINAPI *wil)(HWND) = (void *)GetProcAddress(u32m, "PortalsGetWindowIntegrity");
    check("UIPI: a window of a High process", IsWindow(w) && wil && wil(w) == 0x3000, "%p 0x%lx", (void *)w, wil ? wil(w) : 0);
    SetLastError(0);
    check("UIPI: PostMessage(WM_USER+1) to it is refused", !PostMessageA(w, WM_USER + 1, 1, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    SetLastError(0);
    check("UIPI: PostMessage(WM_CLOSE)", !PostMessageA(w, WM_CLOSE, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    SetLastError(0);
    SendMessageA(w, WM_SETTEXT, 0, (LPARAM)"owned");
    check("UIPI: SendMessage(WM_SETTEXT)", GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    SetLastError(0);
    check("UIPI: PostThreadMessage to its thread", !PostThreadMessageA(htid, WM_USER + 1, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    strcpy(buf, "unchanged");
    check("UIPI: its text cannot be read", GetWindowTextA(w, buf, sizeof buf) == 0, "%s", buf);
    check("UIPI: ... nor changed", !SetWindowTextA(w, "owned"), "");
    check("UIPI: SetWindowLongPtr", SetWindowLongPtrA(w, GWLP_USERDATA, 1) == 0, "");
    SetLastError(0);
    HHOOK hk = SetWindowsHookExA(WH_GETMESSAGE, (HOOKPROC)hold_proc, NULL, htid);
    check("UIPI: SetWindowsHookEx into its thread", !hk && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
    check("UIPI: a harmless notification still passes (WM_NULL)", PostMessageA(w, WM_NULL, 0, 0), "%lu", GetLastError());
    BOOL passed = PostMessageA(w, WM_USER + 2, 7, 0);
    DWORD perr = GetLastError();
    Sleep(300);                                            /* both programs print unbuffered: the holder's line first, not mixed with ours */
    check("UIPI: the message the window opted in passes (ChangeWindowMessageFilterEx)", passed, "%lu", perr);
    BOOL (WINAPI *filt)(HWND, UINT, DWORD, void *) = (void *)GetProcAddress(u32m, "ChangeWindowMessageFilterEx");
    check("UIPI: only the window's owner changes its filter", filt && !filt(w, WM_USER + 1, 1, NULL), "");
    return result("user");
}

static int role_other(int second)
{
    char buf[200], val[64];
    WIN32_FIND_DATAA fd;
    user("bob", second);
    if (!second) {
        HANDLE rp = NULL;
        lpc_init();
        DWORD re = LpcCreate("\\RPC Control\\lg-alice-svc", &rp);
        check("a port name reserved for alice cannot be taken by bob", re == ERROR_ACCESS_DENIED, "%lu", re);
        HANDLE h = FindFirstFileA("C:\\Users\\alice\\*", &fd);
        check("another user's profile cannot be listed", h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
        if (h != INVALID_HANDLE_VALUE) FindClose(h);
        h = CreateFileA("C:\\Users\\alice\\Documents\\mine.txt", GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
        check("... nor a file in it read", h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = CreateFileA("C:\\Users\\alice\\NTUSER.DAT", GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
        check("... nor the hive file", h == INVALID_HANDLE_VALUE, "%lu", GetLastError());
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    /* alice's key under HKEY_USERS: found by enumerating, then refused */
    HKEY k;
    int denied = 0, seen = 0;
    for (DWORD i = 0; RegEnumKeyA(HKEY_USERS, i, buf, sizeof buf) == 0; i++) {
        char mine[96], name[64]; DWORD il; int el;
        who(name, &il, &el, mine, sizeof mine);
        if (strncmp(buf, "S-1-5-21-", 9) || !strcmp(buf, mine)) continue;
        seen++;
        LONG e = RegOpenKeyExA(HKEY_USERS, buf, 0, KEY_READ, &k);
        if (e == ERROR_ACCESS_DENIED) denied++; else if (!e) RegCloseKey(k);
    }
    check("the other users' hives under HKEY_USERS are closed", seen >= 1 && denied == seen, "%d of %d", denied, seen);
    (void)val;
    return result(second ? "other2" : "other");
}

static int role_admin(void)
{
    char name[64], sid[96], who_s[200];
    DWORD il;
    int el;
    who(name, &il, &el, sid, sizeof sid);
    check("the elevated administrator", il == 0x3000 && el, "%s 0x%lx", name, il);
    SetLastError(0);
    check("even an administrator must enable SeShutdownPrivilege first", !ExitWindowsEx(EWX_SHUTDOWN, 0) && GetLastError() == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
    SYSTEMTIME st, st2;
    GetSystemTime(&st);
    st.wYear++;
    check("SetSystemTime with SeSystemtimePrivilege", SetSystemTime(&st), "%lu", GetLastError());
    GetSystemTime(&st2);
    check("... the clock moved", st2.wYear == st.wYear, "%d", st2.wYear);
    st2.wYear--;
    SetSystemTime(&st2);
    check("REALTIME_PRIORITY_CLASS with SeIncreaseBasePriorityPrivilege", SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS) && GetPriorityClass(GetCurrentProcess()) == REALTIME_PRIORITY_CLASS, "0x%lx", GetPriorityClass(GetCurrentProcess()));
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    LONG (WINAPI *load)(void *) = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtLoadDriver");
    check("NtLoadDriver: the privilege is there but disabled", load && (DWORD)load(NULL) == 0xC0000061u, "");
    set_priv("SeLoadDriverPrivilege", SE_PRIVILEGE_ENABLED);
    check("... enabled: not implemented (drivers are built in)", load && (DWORD)load(NULL) == 0xC0000002u, "0x%lx", load ? (DWORD)load(NULL) : 0);
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "LgProtSection");
    check("the protected section opens for an administrator", h != NULL, "%lu", GetLastError());
    h = FindFirstFileA(D "\\PROT\\*", &(WIN32_FIND_DATAA){ 0 });
    check("the protected folder lists for an administrator", h != INVALID_HANDLE_VALUE, "%lu", GetLastError());
    /* reserved port names hold against an elevated administrator too; the service control manager reserves
     * "\\RPC Control\\<service>" for the account of each service */
    HANDLE rp = NULL;
    lpc_init();
    DWORD re = LpcCreate("\\RPC Control\\lg-alice-svc", &rp);
    check("a name reserved for alice: not even the elevated administrator creates it", re == ERROR_ACCESS_DENIED, "%lu", re);
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = scm ? CreateServiceA(scm, "lgsvc", "lgsvc", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, "C:\\PORTALS\\APPS\\hello.exe", NULL, NULL, NULL, NULL, NULL) : NULL;
    re = LpcCreate("\\RPC Control\\lgsvc", &rp);
    check("a registered service's port name belongs to its account (LocalSystem)", svc && re == ERROR_ACCESS_DENIED, "%p %lu", (void *)svc, re);
    if (svc) { DeleteService(svc); CloseServiceHandle(svc); }
    if (scm) CloseServiceHandle(scm);
    Sleep(300);
    re = LpcCreate("\\RPC Control\\lgsvc", &rp);
    check("... until the service is deleted", re == 0, "%lu", re);
    /* COM: we reach the real servers although alice sits on their port names */
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = call_who(&CLSID_A, who_s, sizeof who_s);
    check("COM: the administrator's client reaches the real server, not the squatter", hr == S_OK && !strncmp(who_s, "PORTALS\\User|User|", 18), "0x%08lx %s", hr, who_s);
    CoUninitialize();
    return result("admin");
}

static int role_comcli(void)
{
    char w[200];
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = call_who(&CLSID_A, w, sizeof w);
    check("COM: default access permission refuses another user (E_ACCESSDENIED)", hr == E_ACCESSDENIED, "0x%08lx %s", hr, w);
    hr = call_who(&CLSID_B, w, sizeof w);
    check("COM: AppID AccessPermission lets the user in; the server sees who calls", hr == S_OK && !strcmp(w, "PORTALS\\alice|alice|User"), "0x%08lx %s", hr, w);
    hr = call_who(&CLSID_C, w, sizeof w);
    check("COM: AppID LaunchPermission refuses the start of the server", hr == E_ACCESSDENIED, "0x%08lx %s", hr, w);
    CoUninitialize();
    return result("comcli");
}

/* alice takes the names the real COM servers will use; nobody but alice's own programs ever connects */
static int role_squat(void)
{
    HANDLE p[2] = { 0, 0 };
    lpc_init();
    DWORD e1 = LpcCreate("\\COM\\CLS-" CLS_A, &p[0]), e2 = LpcCreateEx("\\COM\\CLS-" CLS_B, "D:(A;;GA;;;WD)", &p[1]);
    printf("squat: ports made %lu %lu (they are alice's own, not the machine's)\n", e1, e2);
    fflush(stdout);
    HANDLE stop = CreateEventA(NULL, TRUE, FALSE, NULL);
    static char buf[4096];
    for (int i = 0; i < 600; i++) {
        for (int k = 0; k < 2; k++) {
            lpc_msg m;
            if (p[k] && LpcReceive(p[k], &m, buf, sizeof buf, 0) == 0 && m.type == 1) printf("squat: GOT A REQUEST from process %lu\n", m.pid);
        }
        if (GetFileAttributesA(D "\\stop.txt") != INVALID_FILE_ATTRIBUTES) break;
        WaitForSingleObject(stop, 100);
    }
    printf("squat: leaving\n");
    return 0;
}

/* ---- what a program can do to the screens of winlogon: nothing ---------------------------------- */
static int clip_get(char *out, int max)          /* 1 = the clipboard opened; out: its text or "(empty)" */
{
    strcpy(out, "(denied)");
    if (!OpenClipboard(NULL)) return 0;
    HANDLE h = GetClipboardData(CF_TEXT);
    const char *t = h ? GlobalLock(h) : NULL;
    snprintf(out, max, "%s", t && *t ? t : "(empty)");
    if (t) GlobalUnlock(h);
    CloseClipboard();
    return 1;
}
static int clip_set(const char *text)
{
    if (!OpenClipboard(NULL)) return 0;
    EmptyClipboard();
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, strlen(text) + 1);
    strcpy(GlobalLock(g), text);
    GlobalUnlock(g);
    int ok = SetClipboardData(CF_TEXT, g) != NULL;
    CloseClipboard();
    return ok;
}
static int inject(const char *keys)              /* SendInput: key down + up for each character; how many were taken */
{
    int taken = 0;
    for (; *keys; keys++) {
        INPUT in[2];
        memset(in, 0, sizeof in);
        in[0].type = in[1].type = INPUT_KEYBOARD;
        in[0].ki.wVk = in[1].ki.wVk = *keys == '\r' ? VK_RETURN : (WORD)toupper((unsigned char)*keys);
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        taken += (int)SendInput(2, in, sizeof(INPUT));
    }
    return taken;
}
static void spy(const char *name)
{
    int state = 0, attempts = 0, taken = 0;
    char clip[80];
    for (;;) {
        Sleep(400);
        HDC dc = GetDC(NULL);
        COLORREF px = dc ? GetPixel(dc, 40, 40) : CLR_INVALID;
        if (dc) ReleaseDC(NULL, dc);
        int open = clip_get(clip, sizeof clip);
        int secure = px == CLR_INVALID && !open;
        if (secure) {                            /* the lock / sign-in screen is up: type the password and Enter into it */
            attempts += 16;
            taken += inject("pw12345\r");
            HWND fg = GetForegroundWindow();
            char t[64] = "";
            if (fg) GetWindowTextA(fg, t, sizeof t);
            if (!state) printf("LGSPY %s secure=1 pixel=blocked clipboard=blocked injected=%d/%d\n", name, taken, attempts);
        } else if (state) printf("LGSPY %s secure=0 pixel=%s clipboard=%s injected=%d/%d\n", name, px == CLR_INVALID ? "blocked" : "ok", clip, taken, attempts);
        state = secure;
    }
}
/* another user's program (started by the text shell with runas) wants the desktop user's clipboard */
static int role_clipspy(void)
{
    char name[64], clip[80], last[100] = "";
    DWORD il; int el;
    who(name, &il, &el, NULL, 0);
    for (int i = 0; i < 3000; i++) {
        char now[100];
        int open = clip_get(clip, sizeof clip);
        snprintf(now, sizeof now, "open=%d text=%s", open, clip);
        if (strcmp(now, last)) { printf("LGCLIPSPY %s %s\n", name, now); strcpy(last, now); }
        Sleep(500);
    }
    return 0;
}

/* the desktop test's shell program: who am I, where is my profile, what is in my HKCU */
static int role_shell(void)
{
    char name[64], sid[96], prof[200] = "", val[64] = "", desk[MAX_PATH] = "", temp[200] = "", buf[200];
    DWORD il;
    int el, n = 1, others = 0, denied = 0;
    WIN32_FIND_DATAA fd;
    who(name, &il, &el, sid, sizeof sid);
    GetEnvironmentVariableA("USERPROFILE", prof, sizeof prof);
    GetEnvironmentVariableA("TEMP", temp, sizeof temp);
    SHGetFolderPathA(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desk);
    int e = reg_mark(HKEY_CURRENT_USER, KEY, val, sizeof val);
    if (!e) { const char *d = strrchr(val, '-'); n = d ? atoi(d + 1) + 1 : 1; }
    char first[64];
    strcpy(first, e ? "(none)" : val);
    snprintf(val, sizeof val, "%s-%d", name, n);
    reg_set_mark(val);
    HANDLE h = FindFirstFileA("C:\\Users\\*", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' || !_stricmp(fd.cFileName, name) || !_stricmp(fd.cFileName, "Public") || !_stricmp(fd.cFileName, "Default")) continue;
            others++;
            snprintf(buf, sizeof buf, "C:\\Users\\%s\\*", fd.cFileName);
            HANDLE h2 = FindFirstFileA(buf, &(WIN32_FIND_DATAA){ 0 });
            if (h2 == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) denied++; else if (h2 != INVALID_HANDLE_VALUE) FindClose(h2);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    snprintf(buf, sizeof buf, "%s\\Desktop\\hello-%s.txt", prof, name);
    put_file(buf, "hello", NULL);
    char clip[80], mine[80];
    clip_get(clip, sizeof clip);                 /* what the user before left on the clipboard: nothing */
    snprintf(mine, sizeof mine, "%s-clip", name);
    int set = clip_set(mine);
    printf("LGSHELL user=%s il=0x%lx elevated=%d sid=%s profile=%s desktop=%s temp=%s hkcu_before=%s hkcu_now=%s others=%d denied=%d file=%d clip=%s set=%d\n", name, il, el, sid, prof, desk, temp,
           first, val, others, denied, GetFileAttributesA(buf) != INVALID_FILE_ATTRIBUTES, clip, set);
    fflush(stdout);
    spy(name);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    if (!strcmp(mode, "setup")) return setup();
    if (!strcmp(mode, "hold")) return hold();
    if (!strcmp(mode, "user")) return role_user();
    if (!strcmp(mode, "user2")) { user("alice", 1); return result("user2"); }
    if (!strcmp(mode, "other")) return role_other(0);
    if (!strcmp(mode, "other2")) return role_other(1);
    if (!strcmp(mode, "admin")) return role_admin();
    if (!strcmp(mode, "comsrv")) return comsrv(argc > 2 ? argv[2][0] : 'a');
    if (!strcmp(mode, "comcli")) return role_comcli();
    if (!strcmp(mode, "squat")) return role_squat();
    if (!strcmp(mode, "shell")) return role_shell();
    if (!strcmp(mode, "clipspy")) return role_clipspy();
    if (!strcmp(mode, "wait")) { Sleep(3000); return 0; }      /* the background helpers are up */
    if (!strcmp(mode, "quit")) {                     /* the background helpers end */
        FILE *f = fopen(D "\\hwnd.txt", "r");
        unsigned long long hv = 0; unsigned long t = 0;
        if (f) { if (fscanf(f, "%llu %lu", &hv, &t) != 2) hv = 0; fclose(f); }
        PostMessageA((HWND)(ULONG_PTR)hv, WM_USER + 2, 99, 0);
        HANDLE ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, "LgStopEvent");
        if (ev) SetEvent(ev);
        put_file(D "\\stop.txt", "stop", NULL);
        Sleep(1500);
        printf("RESULT logontest quit OK\n");
        return 0;
    }
    if (!strcmp(mode, "shutdown")) {                 /* the privilege enabled: the machine powers off */
        int e = set_priv("SeShutdownPrivilege", SE_PRIVILEGE_ENABLED);
        BOOL ok = ExitWindowsEx(EWX_SHUTDOWN | EWX_FORCE, 0);
        printf("RESULT logontest shutdown %s enable=%d error=%lu\n", ok ? "OK" : "FAILED", e, GetLastError());
        Sleep(10000);
        return ok ? 0 : 1;
    }
    printf("logontest: setup | hold | user | other | user2 | other2 | admin | comsrv a|b|c | comcli | squat | shell | quit | shutdown\n");
    return 2;
}
