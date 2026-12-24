/*
 * shtest.c - the shell32 test (tests/com/run.sh): known folders from the
 * registry (SHGetKnownFolderPath(FOLDERID_Documents), SHGetFolderPath,
 * SHGetSpecialFolderLocation + SHGetPathFromIDList), CommandLineToArgvW,
 * SHCreateDirectoryExW, SHFileOperationW (copy, rename, move, delete,
 * wildcards), the .txt file type registered for tnote.exe in
 * HKEY_CLASSES_ROOT and opened with ShellExecuteExW (the test waits for
 * tnote to end), ShellExecuteW of a program, FindExecutableW, errors.
 * Prints "check NAME ok|FAILED" lines and "RESULT shtest OK checks=N".
 */
#define COBJMACROS
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int fails, checks;
static void check(const char *name, int ok, const char *detail)
{
    checks++;
    if (!ok) fails++;
    printf("check %s %s%s%s\n", name, ok ? "ok" : "FAILED", detail ? " " : "", detail ? detail : "");
}
static char *u8(const wchar_t *w) { static char b[8][600]; static int k; k = (k + 1) & 7; WideCharToMultiByte(CP_UTF8, 0, w ? w : L"(null)", -1, b[k], 600, NULL, NULL); return b[k]; }
static int exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
static void write_file(const wchar_t *p, const char *s)
{
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    WriteFile(h, s, (DWORD)strlen(s), &n, NULL);
    CloseHandle(h);
}
static LONG reg_set(const wchar_t *key, const wchar_t *val)
{
    HKEY k;
    LONG e = RegCreateKeyExW(HKEY_CLASSES_ROOT, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
    if (e) return e;
    e = RegSetValueExW(k, NULL, 0, REG_SZ, (const BYTE *)val, (DWORD)(wcslen(val) + 1) * 2);
    RegCloseKey(k);
    return e;
}

int main(void)
{
    wchar_t p[MAX_PATH];
    char d[700];
    CoInitialize(NULL);

    /* ---- known folders ---- */
    PWSTR docs = NULL;
    HRESULT r = SHGetKnownFolderPath(&FOLDERID_Documents, 0, NULL, &docs);
    check("SHGetKnownFolderPath(FOLDERID_Documents)", r == S_OK && docs && !_wcsicmp(docs, L"C:\\Users\\User\\Documents") && exists(docs), u8(docs));
    printf("documents=%s\n", u8(docs));
    PWSTR dl = NULL;
    r = SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &dl);
    check("SHGetKnownFolderPath(FOLDERID_Downloads)", r == S_OK && dl && !_wcsicmp(dl, L"C:\\Users\\User\\Downloads"), u8(dl));
    CoTaskMemFree(dl);
    PWSTR pf = NULL;
    SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &pf);
    check("SHGetKnownFolderPath(FOLDERID_ProgramFiles)", pf && !_wcsicmp(pf, L"C:\\Program Files"), u8(pf));
    CoTaskMemFree(pf);
    r = SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, p);
    check("SHGetFolderPathW(CSIDL_APPDATA)", r == S_OK && !_wcsicmp(p, L"C:\\Users\\User\\AppData\\Roaming"), u8(p));
    r = SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, 0, p);
    check("SHGetFolderPathW(CSIDL_COMMON_APPDATA)", r == S_OK && !_wcsicmp(p, L"C:\\ProgramData"), u8(p));
    char pa[MAX_PATH];
    check("SHGetFolderPathA(CSIDL_PERSONAL)", SHGetFolderPathA(NULL, CSIDL_PERSONAL, NULL, 0, pa) == S_OK && !_stricmp(pa, "C:\\Users\\User\\Documents"), pa);
    PIDLIST_ABSOLUTE pidl = NULL;
    r = SHGetSpecialFolderLocation(NULL, CSIDL_DESKTOPDIRECTORY, &pidl);
    p[0] = 0;
    BOOL got = r == S_OK && SHGetPathFromIDListW(pidl, p);
    check("SHGetSpecialFolderLocation + SHGetPathFromIDListW", got && !_wcsicmp(p, L"C:\\Users\\User\\Desktop"), u8(p));
    ILFree(pidl);
    got = SHGetSpecialFolderPathW(NULL, p, CSIDL_WINDOWS, FALSE);
    check("SHGetSpecialFolderPathW(CSIDL_WINDOWS)", got && !_wcsicmp(p, L"C:\\PORTALS"), u8(p));

    /* ---- CommandLineToArgvW ---- */
    int argc = 0;
    LPWSTR *av = CommandLineToArgvW(L"C:\\x\\prog.exe one \"two words\" a\\\\\\\"b \"c\\\\\" \"\"", &argc);
    snprintf(d, sizeof d, "argc=%d [%s] [%s] [%s] [%s] [%s] [%s]", argc, argc > 0 ? u8(av[0]) : "", argc > 1 ? u8(av[1]) : "", argc > 2 ? u8(av[2]) : "",
             argc > 3 ? u8(av[3]) : "", argc > 4 ? u8(av[4]) : "", argc > 5 ? u8(av[5]) : "");
    check("CommandLineToArgvW (quotes and backslashes)", av && argc == 6 && !wcscmp(av[0], L"C:\\x\\prog.exe") && !wcscmp(av[1], L"one") &&
          !wcscmp(av[2], L"two words") && !wcscmp(av[3], L"a\\\"b") && !wcscmp(av[4], L"c\\") && !wcscmp(av[5], L""), d);
    LocalFree(av);

    /* ---- directories and file operations ---- */
    wchar_t base[MAX_PATH], deep[MAX_PATH];
    swprintf(base, MAX_PATH, L"%ls\\shtest", docs);
    SHFILEOPSTRUCTW op = { 0 };
    wchar_t from[MAX_PATH + 2], to[MAX_PATH + 2];
    if (exists(base)) { memset(from, 0, sizeof from); wcscpy(from, base); op.wFunc = FO_DELETE; op.pFrom = from; op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT; SHFileOperationW(&op); }
    swprintf(deep, MAX_PATH, L"%ls\\a\\b\\c", base);
    check("SHCreateDirectoryExW (nested)", SHCreateDirectoryExW(NULL, deep, NULL) == ERROR_SUCCESS && exists(deep), NULL);
    check("SHCreateDirectoryExW again = ERROR_ALREADY_EXISTS", SHCreateDirectoryExW(NULL, deep, NULL) == ERROR_ALREADY_EXISTS, NULL);
    wchar_t f1[MAX_PATH], f2[MAX_PATH];
    swprintf(f1, MAX_PATH, L"%ls\\one.txt", base);
    swprintf(f2, MAX_PATH, L"%ls\\two.log", base);
    write_file(f1, "first file\r\n");
    write_file(f2, "second file\r\n");
    memset(from, 0, sizeof from); memset(to, 0, sizeof to);
    swprintf(from, MAX_PATH, L"%ls\\*.*", base);
    swprintf(to, MAX_PATH, L"%ls\\a\\b", base);
    memset(&op, 0, sizeof op);
    op.wFunc = FO_COPY; op.pFrom = from; op.pTo = to; op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_FILESONLY;
    int e = SHFileOperationW(&op);
    swprintf(p, MAX_PATH, L"%ls\\a\\b\\two.log", base);
    check("SHFileOperationW FO_COPY with a wildcard", e == 0 && exists(p), NULL);
    memset(from, 0, sizeof from); memset(to, 0, sizeof to);
    wcscpy(from, f1);
    swprintf(to, MAX_PATH, L"%ls\\renamed.txt", base);
    op.wFunc = FO_RENAME; op.pFrom = from; op.pTo = to;
    e = SHFileOperationW(&op);
    check("SHFileOperationW FO_RENAME", e == 0 && exists(to) && !exists(f1), NULL);
    memset(from, 0, sizeof from); memset(to, 0, sizeof to);
    swprintf(from, MAX_PATH, L"%ls\\a\\b", base);
    swprintf(to, MAX_PATH, L"%ls\\moved", base);
    op.wFunc = FO_MOVE; op.pFrom = from; op.pTo = to; op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT;
    e = SHFileOperationW(&op);
    swprintf(p, MAX_PATH, L"%ls\\moved\\c", base);
    check("SHFileOperationW FO_MOVE of a folder", e == 0 && exists(p) && !exists(from), NULL);
    memset(from, 0, sizeof from);
    wcscpy(from, base);
    op.wFunc = FO_DELETE; op.pFrom = from; op.pTo = NULL;
    e = SHFileOperationW(&op);
    check("SHFileOperationW FO_DELETE of a tree", e == 0 && !exists(base), NULL);

    /* ---- ShellExecute: a document by its file type ---- */
    check("register .txt -> txtfile -> shell\\open\\command = tnote.exe \"%1\"",
          reg_set(L".txt", L"txtfile") == 0 && reg_set(L"txtfile\\shell\\open\\command", L"\"C:\\PORTALS\\APPS\\tnote.exe\" \"%1\"") == 0, NULL);
    wchar_t note[MAX_PATH];
    swprintf(note, MAX_PATH, L"%ls\\Hello from shtest.txt", docs);
    write_file(note, "Opened by ShellExecute");
    wchar_t exe[MAX_PATH] = L"";
    HINSTANCE fe = FindExecutableW(note, NULL, exe);
    check("FindExecutableW", (INT_PTR)fe > 32 && !_wcsicmp(exe, L"C:\\PORTALS\\APPS\\tnote.exe"), u8(exe));
    SHELLEXECUTEINFOW sei = { sizeof sei };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open"; sei.lpFile = note; sei.nShow = SW_SHOWNORMAL;
    BOOL ok = ShellExecuteExW(&sei);
    DWORD code = 99;
    if (ok && sei.hProcess) { WaitForSingleObject(sei.hProcess, 60000); GetExitCodeProcess(sei.hProcess, &code); CloseHandle(sei.hProcess); }
    snprintf(d, sizeof d, "hInstApp=%d exit=%lu", (int)(INT_PTR)sei.hInstApp, code);
    check("ShellExecuteExW opens the .txt in tnote.exe (waits for it)", ok && (INT_PTR)sei.hInstApp > 32 && code == 0, d);
    HINSTANCE hi = ShellExecuteW(NULL, NULL, L"hello.exe", NULL, NULL, SW_SHOW);
    check("ShellExecuteW of a program by name", (INT_PTR)hi > 32, NULL);
    Sleep(500);
    hi = ShellExecuteW(NULL, L"open", L"C:\\no\\such\\file.txt", NULL, NULL, SW_SHOW);
    check("ShellExecuteW of a missing file = SE_ERR_FNF", (INT_PTR)hi == SE_ERR_FNF, NULL);
    swprintf(p, MAX_PATH, L"%ls\\data.unknownext", docs);
    write_file(p, "x");
    hi = ShellExecuteW(NULL, NULL, p, NULL, NULL, SW_SHOW);
    check("ShellExecuteW without a file type = SE_ERR_NOASSOC", (INT_PTR)hi == SE_ERR_NOASSOC, NULL);
    DeleteFileW(p);
    DeleteFileW(note);

    /* ---- small things ---- */
    SHFILEINFOW fi;
    DWORD_PTR gi = SHGetFileInfoW(docs, 0, &fi, sizeof fi, SHGFI_TYPENAME | SHGFI_DISPLAYNAME);
    check("SHGetFileInfoW type name of a folder", gi && !wcscmp(fi.szTypeName, L"File folder") && !wcscmp(fi.szDisplayName, L"Documents"), u8(fi.szTypeName));
    NOTIFYICONDATAW nid = { sizeof nid };
    /* the notification area is real now (win32/gui/kernel/shell.c): an icon needs a window to notify, as on Windows */
    check("Shell_NotifyIconW without a window is refused", !Shell_NotifyIconW(NIM_ADD, &nid), NULL);
    check("IsUserAnAdmin", IsUserAnAdmin(), NULL);
    CoTaskMemFree(docs);
    CoUninitialize();
    if (fails) printf("RESULT shtest FAILED %d of %d checks\n", fails, checks);
    else printf("RESULT shtest OK checks=%d\n", checks);
    return fails ? 1 : 0;
}
