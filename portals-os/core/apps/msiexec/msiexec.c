/*
 * msiexec.exe - runs .msi packages (win32/msi does the work): /i /x /f /a-less, /q levels, /l log, PROPERTY=value.
 * Exit code: Windows Installer's (0, 1602 cancelled, 1603 failed, 1605 not installed, 1639 bad command line, 3010 restart needed).
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <msi.h>
#include <stdio.h>
#include <wchar.h>

static int usage(int quiet)
{
    if (!quiet) MessageBoxW(NULL, L"msiexec /i package.msi [PROPERTY=value]   install\nmsiexec /x package.msi or {ProductCode}   remove\nmsiexec /f package.msi or {ProductCode}   repair\n\n/qn  no windows      /qb  only progress      /l*v file  write a log\n\nAdvertising (/j), administrative installs (/a) and patches (/p) are not supported.", L"Windows Installer", MB_ICONINFORMATION);
    return ERROR_INVALID_COMMAND_LINE;
}
int WINAPI wWinMain(HINSTANCE me, HINSTANCE prev, WCHAR *cl, int show)
{
    int n, op = 0, ui = 5, bad = 0; WCHAR **a = CommandLineToArgvW(GetCommandLineW(), &n), full[MAX_PATH]; const WCHAR *what = NULL, *log = NULL; (void)me; (void)prev; (void)show; (void)cl;
    size_t cap = wcslen(GetCommandLineW()) * 2 + 200; WCHAR *props = calloc(cap, sizeof *props);
    if (!a || !props) return ERROR_OUTOFMEMORY;
    for (int i = 1; i < n; i++) {
        const WCHAR *s = a[i];
        if (s[0] == '/' || s[0] == '-') {
            const WCHAR c = towlower(s[1]);
            if (!_wcsicmp(s + 1, L"quiet")) ui = 2; else if (!_wcsicmp(s + 1, L"passive")) ui = 3;
            else if (!_wcsicmp(s + 1, L"norestart") || !_wcsicmp(s + 1, L"promptrestart")) wcscat(props, L" REBOOT=ReallySuppress"); else if (!_wcsicmp(s + 1, L"forcerestart")) bad = 1;
            else if (!_wcsicmp(s + 1, L"log")) { if (i + 1 < n) log = a[++i]; else bad = 1; }
            else if (!_wcsicmp(s + 1, L"uninstall") || !_wcsicmp(s + 1, L"package")) { op = c == 'u' ? 'x' : 'i'; if (i + 1 < n) what = a[++i]; else bad = 1; }
            else if (c == 'i' || c == 'x' || c == 'f') {
                const WCHAR *r = s + 2; op = c; if (c == 'f') while (*r && wcschr(L"pocdeamusvPOCDEAMUSV", *r)) r++;
                if (*r) what = r; else if (i + 1 < n) what = a[++i]; else bad = 1;
            } else if (c == 'q') { const WCHAR k = towlower(s[2]); ui = !k || k == 'n' ? 2 : k == 'b' ? 3 : k == 'r' ? 4 : k == 'f' ? 5 : 0; if (!ui) bad = 1; }
            else if (c == 'l') { if (i + 1 < n) log = a[++i]; else bad = 1; }
            else bad = 1;
        } else if (wcschr(s, '=')) {                       /* NAME=value; the quotes were taken off: put them back */
            const WCHAR *e = wcschr(s, '='); wcscat(props, L" "); wcsncat(props, s, (size_t)(e - s) + 1); wcscat(props, L"\"");
            size_t k = wcslen(props); for (e++; *e && k + 8 < cap; e++) { if (*e == '"') props[k++] = '"'; props[k++] = *e; } props[k++] = '"'; props[k] = 0;
        } else if (op && !what) what = s;
        else bad = 1;
    }
    if (bad || !op || !what) return usage(ui == 2);
    if (log) MsiEnableLogW(INSTALLLOGMODE_VERBOSE, log, 0);
    MsiSetInternalUI((INSTALLUILEVEL)ui, NULL);
    if (op == 'x') wcscat(props, L" REMOVE=ALL"); else if (op == 'f') wcscat(props, L" REINSTALL=ALL REINSTALLMODE=omus");
    UINT e;
    if (what[0] == '{') e = MsiConfigureProductExW(what, 0, INSTALLSTATE_DEFAULT, props);
    else e = GetFullPathNameW(what, MAX_PATH, full, NULL) ? MsiInstallProductW(full, props) : ERROR_INSTALL_PACKAGE_OPEN_FAILED;
    if (e == ERROR_UNKNOWN_PRODUCT && ui > 2) MessageBoxW(NULL, L"This product is not installed.", L"Windows Installer", MB_ICONINFORMATION);
    MsiEnableLogW(0, NULL, 0);
    return (int)e;
}
