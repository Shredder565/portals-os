/* regtest.c - the registry (advapi32 Reg*, ntdll Nt*Key) and the advapi32
 * basics. Run it twice on the same disk with a reboot in between:
 *   phase 1 (HKCU\Software\PortalsPersist does not exist): every value
 *     type, enumeration, RegQueryInfoKey, RegGetValue, delete/delete tree,
 *     volatile keys, change notification, HKLM\...\CurrentVersion, shell
 *     folders, HKEY_CLASSES_ROOT (COM class registration and the merged
 *     view), user/token/SID functions, random numbers, IsTextUnicode, the NT
 *     API; then it writes PortalsPersist with every value type;
 *   phase 2 (after the reboot): PortalsPersist must read back exactly; it is
 *     deleted again. */
#include <windows.h>
#include <sddl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("regtest: FAILED %s (line %d)\n", what, __LINE__); fails++; } } while (0)

static const BYTE bin[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF, 0x42 };
static const wchar_t multi[] = L"one\0two words\0three\0";      /* + the final NUL of the literal */

static void write_all(HKEY k)
{
    DWORD dw = 0xC0FFEE42;
    ULONGLONG qw = 0x0123456789ABCDEFull;
    RegSetValueExW(k, L"Sz", 0, REG_SZ, (const BYTE *)L"Hello, registry", (DWORD)(wcslen(L"Hello, registry") + 1) * 2);
    RegSetValueExW(k, L"ExpandSz", 0, REG_EXPAND_SZ, (const BYTE *)L"%SystemRoot%\\SYSTEM", (DWORD)(wcslen(L"%SystemRoot%\\SYSTEM") + 1) * 2);
    RegSetValueExW(k, L"MultiSz", 0, REG_MULTI_SZ, (const BYTE *)multi, sizeof multi);
    RegSetValueExW(k, L"Dword", 0, REG_DWORD, (const BYTE *)&dw, 4);
    RegSetValueExW(k, L"Qword", 0, REG_QWORD, (const BYTE *)&qw, 8);
    RegSetValueExW(k, L"Binary", 0, REG_BINARY, bin, sizeof bin);
    RegSetValueExW(k, NULL, 0, REG_SZ, (const BYTE *)L"default", 16);
}

/* reads back what write_all wrote: number of values that are right */
static int check_all(HKEY k)
{
    int ok = 0;
    wchar_t s[64]; BYTE b[64]; DWORD t, n;
    n = sizeof s; if (!RegQueryValueExW(k, L"Sz", NULL, &t, (BYTE *)s, &n) && t == REG_SZ && n == 32 && !wcscmp(s, L"Hello, registry")) ok++;
    n = sizeof s; if (!RegQueryValueExW(k, L"ExpandSz", NULL, &t, (BYTE *)s, &n) && t == REG_EXPAND_SZ && !wcscmp(s, L"%SystemRoot%\\SYSTEM")) ok++;
    n = sizeof b; if (!RegQueryValueExW(k, L"MultiSz", NULL, &t, b, &n) && t == REG_MULTI_SZ && n == sizeof multi && !memcmp(b, multi, n)) ok++;
    DWORD dw; n = 4; if (!RegQueryValueExW(k, L"Dword", NULL, &t, (BYTE *)&dw, &n) && t == REG_DWORD && dw == 0xC0FFEE42) ok++;
    ULONGLONG qw; n = 8; if (!RegQueryValueExW(k, L"Qword", NULL, &t, (BYTE *)&qw, &n) && t == REG_QWORD && qw == 0x0123456789ABCDEFull) ok++;
    n = sizeof b; if (!RegQueryValueExW(k, L"Binary", NULL, &t, b, &n) && t == REG_BINARY && n == sizeof bin && !memcmp(b, bin, n)) ok++;
    n = sizeof s; if (!RegQueryValueExW(k, NULL, NULL, &t, (BYTE *)s, &n) && t == REG_SZ && !wcscmp(s, L"default")) ok++;
    return ok;
}

static HKEY notify_key;
static DWORD WINAPI setter(void *p)
{
    (void)p;
    Sleep(100);
    DWORD v = 7;
    RegSetValueExW(notify_key, L"Changed", 0, REG_DWORD, (const BYTE *)&v, 4);
    return 0;
}

static int phase1(void)
{
    HKEY k, sub;
    DWORD disp, t, n;
    wchar_t s[260];
    char a[260];
    LONG e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsTest\\Deep\\Er", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, &disp);
    CHECK(!e && disp == REG_CREATED_NEW_KEY, "RegCreateKeyExW creates a path of keys");
    RegCloseKey(k);
    e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsTest", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, &disp);
    CHECK(!e && disp == REG_OPENED_EXISTING_KEY, "RegCreateKeyExW opens an existing key");
    write_all(k);
    CHECK(check_all(k) == 7, "all value types read back");

    /* sizes: ERROR_MORE_DATA and the size query */
    n = 4; e = RegQueryValueExW(k, L"Sz", NULL, &t, (BYTE *)s, &n);
    CHECK(e == ERROR_MORE_DATA && n == 32, "RegQueryValueExW: small buffer -> ERROR_MORE_DATA and the size");
    n = 0; e = RegQueryValueExW(k, L"Binary", NULL, &t, NULL, &n);
    CHECK(!e && n == sizeof bin && t == REG_BINARY, "RegQueryValueExW: size only");
    e = RegQueryValueExW(k, L"NoSuchValue", NULL, NULL, NULL, NULL);
    CHECK(e == ERROR_FILE_NOT_FOUND, "missing value -> ERROR_FILE_NOT_FOUND");

    /* RegGetValue: type filter, expansion, DWORD */
    n = sizeof s; e = RegGetValueW(k, NULL, L"ExpandSz", RRF_RT_REG_SZ, &t, s, &n);
    CHECK(!e && t == REG_SZ && !wcscmp(s, L"C:\\PORTALS\\SYSTEM"), "RegGetValueW expands REG_EXPAND_SZ");
    n = sizeof s; e = RegGetValueW(k, NULL, L"ExpandSz", RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &t, s, &n);
    CHECK(!e && t == REG_EXPAND_SZ && !wcscmp(s, L"%SystemRoot%\\SYSTEM"), "RegGetValueW RRF_NOEXPAND");
    DWORD dw = 0; n = 4; e = RegGetValueW(HKEY_CURRENT_USER, L"Software\\PortalsTest", L"Dword", RRF_RT_DWORD, &t, &dw, &n);
    CHECK(!e && dw == 0xC0FFEE42, "RegGetValueW with a subkey, RRF_RT_DWORD");
    n = 4; e = RegGetValueW(k, NULL, L"Sz", RRF_RT_DWORD, &t, &dw, &n);
    CHECK(e == ERROR_UNSUPPORTED_TYPE, "RegGetValueW type mismatch -> ERROR_UNSUPPORTED_TYPE");
    n = sizeof a; e = RegGetValueA(k, NULL, "Sz", RRF_RT_REG_SZ, NULL, a, &n);
    CHECK(!e && !strcmp(a, "Hello, registry") && n == 16, "RegGetValueA");

    /* A functions with UTF-8 (the ANSI code page) */
    const char *utf8 = "Gr\xC3\xBC\xC3\x9F" "e";
    RegSetValueExA(k, "Utf8", 0, REG_SZ, (const BYTE *)utf8, (DWORD)strlen(utf8) + 1);
    n = sizeof s; e = RegQueryValueExW(k, L"Utf8", NULL, &t, (BYTE *)s, &n);
    CHECK(!e && n == 12 && s[2] == 0xFC && s[3] == 0xDF, "RegSetValueExA converts UTF-8 to UTF-16");
    n = sizeof a; e = RegQueryValueExA(k, "Utf8", NULL, &t, (BYTE *)a, &n);
    CHECK(!e && !strcmp(a, utf8) && n == strlen(utf8) + 1, "RegQueryValueExA converts back");

    /* enumeration: values in creation order, subkeys sorted */
    const wchar_t *names[] = { L"Sz", L"ExpandSz", L"MultiSz", L"Dword", L"Qword", L"Binary", L"", L"Utf8" };
    int order = 1;
    for (DWORD i = 0; i < 8; i++) {
        DWORD nl = 64; n = 0;
        e = RegEnumValueW(k, i, s, &nl, NULL, &t, NULL, &n);
        if (e || wcscmp(s, names[i]) || nl != wcslen(names[i])) order = 0;
    }
    DWORD nl = 64;
    CHECK(order && RegEnumValueW(k, 8, s, &nl, NULL, NULL, NULL, NULL) == ERROR_NO_MORE_ITEMS, "RegEnumValueW (order, end)");
    RegCreateKeyW(k, L"Gamma", &sub); RegCloseKey(sub);
    RegCreateKeyW(k, L"alpha", &sub); RegCloseKey(sub);
    RegCreateKeyW(k, L"Beta", &sub); RegCloseKey(sub);
    wchar_t got[4][32];
    for (DWORD i = 0; i < 4; i++) { nl = 32; got[i][0] = 0; RegEnumKeyExW(k, i, got[i], &nl, NULL, NULL, NULL, NULL); }
    CHECK(!wcscmp(got[0], L"alpha") && !wcscmp(got[1], L"Beta") && !wcscmp(got[2], L"Deep") && !wcscmp(got[3], L"Gamma"),
          "RegEnumKeyExW sorted, case-insensitive");
    nl = 3; e = RegEnumKeyExW(k, 0, s, &nl, NULL, NULL, NULL, NULL);
    CHECK(e == ERROR_MORE_DATA, "RegEnumKeyExW small buffer");
    DWORD nsub, maxsub, nval, maxvn, maxvl;
    e = RegQueryInfoKeyW(k, NULL, NULL, NULL, &nsub, &maxsub, NULL, &nval, &maxvn, &maxvl, NULL, NULL);
    CHECK(!e && nsub == 4 && maxsub == 5 && nval == 8 && maxvn == 8 && maxvl == 42, "RegQueryInfoKeyW");

    /* volatile keys, delete rules */
    e = RegCreateKeyExW(k, L"Vol", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &sub, &disp);
    CHECK(!e && disp == REG_CREATED_NEW_KEY, "volatile key");
    HKEY sub2;
    e = RegCreateKeyExW(sub, L"NotVolatile", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub2, &disp);
    CHECK(e == ERROR_CHILD_MUST_BE_VOLATILE, "non-volatile child of a volatile key refused");
    RegCloseKey(sub);
    e = RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\PortalsTest\\Deep");
    CHECK(e == ERROR_ACCESS_DENIED, "RegDeleteKey on a key with subkeys refused");
    e = RegDeleteValueW(k, L"Qword");
    CHECK(!e && RegQueryValueExW(k, L"Qword", NULL, NULL, NULL, NULL) == ERROR_FILE_NOT_FOUND, "RegDeleteValueW");

    /* change notification: an event, set by another thread changing a value */
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    notify_key = k;
    e = RegNotifyChangeKeyValue(k, FALSE, REG_NOTIFY_CHANGE_LAST_SET, ev, TRUE);
    CHECK(!e, "RegNotifyChangeKeyValue");
    CHECK(WaitForSingleObject(ev, 0) == WAIT_TIMEOUT, "notification not signalled before a change");
    HANDLE th = CreateThread(NULL, 0, setter, NULL, 0, NULL);
    CHECK(WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0, "notification signalled by a value change");
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    e = RegNotifyChangeKeyValue(HKEY_CURRENT_USER, TRUE, REG_NOTIFY_CHANGE_NAME, ev, TRUE);
    RegCreateKeyW(k, L"NewForNotify", &sub); RegCloseKey(sub);
    CHECK(!e && WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0, "subtree notification on a new key");
    CloseHandle(ev);

    /* delete the whole tree; a handle to a deleted key says so */
    e = RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\PortalsTest");
    CHECK(!e, "RegDeleteTreeW");
    e = RegSetValueExW(k, L"After", 0, REG_DWORD, (const BYTE *)&dw, 4);
    CHECK(e == ERROR_KEY_DELETED, "a deleted key's handle -> ERROR_KEY_DELETED");
    RegCloseKey(k);
    CHECK(RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsTest", 0, KEY_READ, &k) == ERROR_FILE_NOT_FOUND, "deleted tree is gone");

    /* HKLM\...\Windows NT\CurrentVersion */
    char prod[64], build[16], disp_ver[16];
    n = sizeof prod; e = RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "ProductName", RRF_RT_REG_SZ, NULL, prod, &n);
    n = sizeof build; e |= RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild", RRF_RT_REG_SZ, NULL, build, &n);
    n = sizeof disp_ver; e |= RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", RRF_RT_REG_SZ, NULL, disp_ver, &n);
    DWORD major = 0; n = 4;
    e |= RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentMajorVersionNumber", RRF_RT_REG_DWORD, NULL, &major, &n);
    printf("regtest: %s, build %s, %s, major %lu\n", prod, build, disp_ver, major);
    CHECK(!e && !strcmp(prod, "Portals") && !strcmp(build, "22631") && !strcmp(disp_ver, "23H2") && major == 10, "CurrentVersion values");

    /* shell folders point to folders that exist */
    n = sizeof s;
    e = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", L"Personal", RRF_RT_REG_SZ, NULL, s, &n);
    DWORD attr = GetFileAttributesW(s);
    CHECK(!e && !wcscmp(s, L"C:\\Users\\User\\Documents") && attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY),
          "Shell Folders\\Personal = C:\\Users\\User\\Documents (exists)");
    n = sizeof s;
    e = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders", L"AppData", RRF_RT_REG_SZ, NULL, s, &n);
    CHECK(!e && !wcscmp(s, L"C:\\Users\\User\\AppData\\Roaming"), "User Shell Folders\\AppData (%USERPROFILE% expanded)");

    /* HKEY_CLASSES_ROOT: COM class registration and the merged view */
    const wchar_t *clsid = L"CLSID\\{0D3E0C5A-1B2C-4D5E-8F90-PORTALS00001}";
    e = RegCreateKeyExW(HKEY_CLASSES_ROOT, L"CLSID\\{0D3E0C5A-1B2C-4D5E-8F90-PORTALS00001}\\InprocServer32", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegSetValueExW(k, NULL, 0, REG_SZ, (const BYTE *)L"C:\\PORTALS\\SYSTEM\\ptest.dll", 56);
    RegSetValueExW(k, L"ThreadingModel", 0, REG_SZ, (const BYTE *)L"Both", 10);
    RegCloseKey(k);
    n = sizeof s;
    LONG e2 = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\CLSID\\{0D3E0C5A-1B2C-4D5E-8F90-PORTALS00001}\\InprocServer32",
                           NULL, RRF_RT_REG_SZ, NULL, s, &n);
    CHECK(!e && !e2 && !wcscmp(s, L"C:\\PORTALS\\SYSTEM\\ptest.dll"), "HKCR\\CLSID\\{..}\\InprocServer32 lands in HKLM\\SOFTWARE\\Classes");
    LONG cb = sizeof s;
    e = RegQueryValueW(HKEY_CLASSES_ROOT, L"CLSID\\{0D3E0C5A-1B2C-4D5E-8F90-PORTALS00001}\\InprocServer32", s, &cb);
    CHECK(!e && !wcscmp(s, L"C:\\PORTALS\\SYSTEM\\ptest.dll"), "RegQueryValueW through HKCR");
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\.portalstest", NULL, REG_SZ, L"machine", 16);
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Classes\\.portalstest", NULL, REG_SZ, L"user", 10);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\.portalstest", L"OnlyMachine", REG_SZ, L"m", 4);
    n = sizeof s; e = RegGetValueW(HKEY_CLASSES_ROOT, L".portalstest", NULL, RRF_RT_REG_SZ, NULL, s, &n);
    wchar_t s2[16]; n = sizeof s2;
    e2 = RegGetValueW(HKEY_CLASSES_ROOT, L".portalstest", L"OnlyMachine", RRF_RT_REG_SZ, NULL, s2, &n);
    CHECK(!e && !wcscmp(s, L"user") && !e2 && !wcscmp(s2, L"m"), "HKCR merges HKCU\\Software\\Classes over HKLM");
    int seen = 0;
    for (DWORD i = 0; ; i++) {
        nl = 260;
        if (RegEnumKeyExW(HKEY_CLASSES_ROOT, i, s, &nl, NULL, NULL, NULL, NULL)) break;
        if (!wcscmp(s, L".portalstest")) seen++;
    }
    CHECK(seen == 1, "HKCR enumeration lists a key in both hives once");
    RegDeleteTreeW(HKEY_CLASSES_ROOT, clsid);
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\.portalstest");
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\.portalstest");
    CHECK(RegOpenKeyExW(HKEY_CLASSES_ROOT, L".portalstest", 0, KEY_READ, &k) == ERROR_FILE_NOT_FOUND, "HKCR test keys removed");

    /* the NT API underneath */
    typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } USTR;
    typedef struct { ULONG Length; HANDLE Root; USTR *Name; ULONG Attributes; PVOID Sd, Qos; } OA;
    typedef LONG (WINAPI *open_fn)(HANDLE *, ACCESS_MASK, OA *);
    typedef LONG (WINAPI *qv_fn)(HANDLE, USTR *, int, void *, ULONG, ULONG *);
    typedef LONG (WINAPI *qk_fn)(HANDLE, int, void *, ULONG, ULONG *);
    typedef LONG (WINAPI *close_fn)(HANDLE);
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    open_fn NtOpenKey = (open_fn)GetProcAddress(nt, "NtOpenKey");
    qv_fn NtQueryValueKey = (qv_fn)GetProcAddress(nt, "NtQueryValueKey");
    qk_fn NtQueryKey = (qk_fn)GetProcAddress(nt, "NtQueryKey");
    close_fn NtClose = (close_fn)GetProcAddress(nt, "NtClose");
    int nt_ok = 0;
    if (NtOpenKey && NtQueryValueKey && NtQueryKey && NtClose) {
        wchar_t path[] = L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", vn[] = L"CurrentBuild";
        USTR u = { sizeof path - 2, sizeof path, path }, v = { sizeof vn - 2, sizeof vn, vn };
        OA oa = { sizeof oa, NULL, &u, 0x40, NULL, NULL };
        HANDLE h;
        BYTE buf[512]; ULONG ret;
        if (!NtOpenKey(&h, KEY_READ, &oa)) {
            if (!NtQueryValueKey(h, &v, 2, buf, sizeof buf, &ret) && ((ULONG *)buf)[1] == REG_SZ && !wcscmp((wchar_t *)(buf + 12), L"22631")) nt_ok++;
            if (NtQueryValueKey(h, &v, 2, buf, 13, &ret) == (LONG)0x80000005 && ret == 12 + 12) nt_ok++;   /* STATUS_BUFFER_OVERFLOW */
            if (!NtQueryKey(h, 3, buf, sizeof buf, &ret) && !wcsncmp((wchar_t *)(buf + 4), L"\\REGISTRY\\MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", ((ULONG *)buf)[0] / 2)) nt_ok++;
            NtClose(h);
        }
    }
    CHECK(nt_ok == 3, "NtOpenKey / NtQueryValueKey / NtQueryKey(KeyNameInformation)");

    /* the user, the token, SIDs */
    wchar_t user[64]; DWORD ul = 64;
    CHECK(GetUserNameW(user, &ul) && !wcscmp(user, L"User") && ul == 5, "GetUserNameW");
    HANDLE tok;
    BYTE tb[256]; DWORD tl;
    char *sidstr = NULL;
    CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok), "OpenProcessToken");
    CHECK(GetTokenInformation(tok, TokenUser, tb, sizeof tb, &tl) && ConvertSidToStringSidA(((TOKEN_USER *)tb)->User.Sid, &sidstr) &&
          !strncmp(sidstr, "S-1-5-21-", 9), "GetTokenInformation(TokenUser) + ConvertSidToStringSidA");
    char nm[64], dom[64]; DWORD nml = 64, doml = 64; SID_NAME_USE use;
    CHECK(LookupAccountSidA(NULL, ((TOKEN_USER *)tb)->User.Sid, nm, &nml, dom, &doml, &use) && !strcmp(nm, "User") && use == SidTypeUser,
          "LookupAccountSidA");
    TOKEN_ELEVATION el; DWORD ell;
    CHECK(GetTokenInformation(tok, TokenElevation, &el, sizeof el, &ell) && el.TokenIsElevated, "TokenElevation");
    CHECK(!GetTokenInformation(tok, TokenUser, tb, 8, &tl) && GetLastError() == ERROR_INSUFFICIENT_BUFFER && tl > 8, "GetTokenInformation size");
    CloseHandle(tok);
    printf("regtest: user %s\\%s, SID %s\n", dom, nm, sidstr ? sidstr : "?");
    LocalFree(sidstr);
    SID_IDENTIFIER_AUTHORITY nta = SECURITY_NT_AUTHORITY;
    PSID admins;
    BOOL member = FALSE;
    CHECK(AllocateAndInitializeSid(&nta, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins) &&
          CheckTokenMembership(NULL, admins, &member) && member, "an administrator (CheckTokenMembership)");
    FreeSid(admins);

    /* random numbers */
    HCRYPTPROV prov;
    BYTE r1[32] = { 0 }, r2[32] = { 0 }, zero[32] = { 0 };
    CHECK(CryptAcquireContextW(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT) && CryptGenRandom(prov, 32, r1) &&
          CryptGenRandom(prov, 32, r2) && memcmp(r1, r2, 32) && memcmp(r1, zero, 32), "CryptGenRandom");
    CryptReleaseContext(prov, 0);
    typedef BOOLEAN (WINAPI *rgr_fn)(PVOID, ULONG);
    rgr_fn rgr = (rgr_fn)GetProcAddress(GetModuleHandleA("advapi32.dll"), "SystemFunction036");
    CHECK(rgr && rgr(r1, 32) && memcmp(r1, r2, 32), "RtlGenRandom (SystemFunction036)");

    /* IsTextUnicode */
    int f = IS_TEXT_UNICODE_UNICODE_MASK;
    CHECK(IsTextUnicode(L"Hello, text in UTF-16", 42, &f), "IsTextUnicode on UTF-16");
    f = IS_TEXT_UNICODE_UNICODE_MASK;
    CHECK(!IsTextUnicode("Hello, ANSI text here!!", 22, &f), "IsTextUnicode on ANSI");

    /* what survives the reboot */
    e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsPersist\\Child", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegCloseKey(k);
    e |= RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsPersist", 0, KEY_ALL_ACCESS, &k);
    write_all(k);
    CHECK(!e && check_all(k) == 7 && !RegFlushKey(k), "PortalsPersist written and flushed");
    RegCloseKey(k);
    return fails == 0;
}

static int phase2(HKEY k)
{
    int n = check_all(k);
    HKEY c;
    int child = !RegOpenKeyExW(k, L"Child", 0, KEY_READ, &c);
    if (child) RegCloseKey(c);
    RegCloseKey(k);
    printf("regtest: after the reboot %d of 7 values are right, child key %s\n", n, child ? "there" : "missing");
    CHECK(n == 7 && child, "values and keys survive a reboot");
    CHECK(!RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\PortalsPersist"), "PortalsPersist deleted");
    return n;
}

int main(void)
{
    HKEY k;
    if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\PortalsPersist", 0, KEY_ALL_ACCESS, &k)) {
        int n = phase2(k);
        if (fails) { printf("RESULT regtest FAILED phase=2 (%d)\n", fails); return 1; }
        printf("RESULT regtest OK phase=2 persisted=%d\n", n);
        return 0;
    }
    phase1();
    if (fails) { printf("RESULT regtest FAILED phase=1 (%d)\n", fails); return 1; }
    printf("RESULT regtest OK phase=1\n");
    return 0;
}
