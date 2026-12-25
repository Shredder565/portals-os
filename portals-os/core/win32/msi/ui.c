/*
 * ui.c - what the person sees of an installation: our own window (product, publisher, licence, folder, progress, result).
 *
 * The dialogs a package brings along (Dialog/Control tables) are not drawn; the licence and the folder that they would ask
 * for are taken from the tables and asked here. INSTALLUILEVEL: 2 nothing, 3 progress and errors, 4/5 also the first page and the result.
 */
#include "msi.h"
#include "engine.h"
#include <commctrl.h>
#include <shlobj.h>
#include "../riched/rtf.h"

enum { ID_BAR = 100, ID_WHAT, ID_FILE, ID_EDIT, ID_BROWSE, ID_AGREE, ID_LIC, ID_GO, ID_STOP, ID_HEAD, ID_SUB, ID_LBL };
static struct { HWND w; HFONT f, big; int cancel, busy, answer, dpi; } U;
static void tell(const char *what) { char b[100]; snprintf(b, sizeof b, "[setup] page %s\n", what); OutputDebugStringA(b); }      /* (for the tests, like the desktop's programs) */
static int px(int v) { return MulDiv(v, U.dpi, 96); }
static void pump(void) { MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); U.cancel = 1; return; } if (!U.w || !IsDialogMessageW(U.w, &m)) { TranslateMessage(&m); DispatchMessageW(&m); } } }
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    switch (m) {
    case WM_COMMAND:
        switch (LOWORD(a)) {
        case ID_GO: if (IsWindowEnabled(GetDlgItem(w, ID_GO))) U.answer = 1; return 0;
        case ID_STOP: case IDCANCEL: if (U.busy) { U.cancel = 1; EnableWindow(GetDlgItem(w, ID_STOP), FALSE); SetDlgItemTextW(w, ID_WHAT, L"Cancelling..."); } else U.answer = 2; return 0;
        case ID_AGREE: EnableWindow(GetDlgItem(w, ID_GO), IsDlgButtonChecked(w, ID_AGREE) == BST_CHECKED); return 0;
        case ID_BROWSE: {
            BROWSEINFOW bi = { .hwndOwner = w, .lpszTitle = L"Install to this folder:", .ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE }; WCHAR p[MAX_PATH]; LPITEMIDLIST l = SHBrowseForFolderW(&bi);
            if (l) { if (SHGetPathFromIDListW(l, p)) SetDlgItemTextW(w, ID_EDIT, p); CoTaskMemFree(l); }
            return 0; }
        }
        break;
    case DM_GETDEFID: return MAKELRESULT(ID_GO, DC_HASDEFID);
    case WM_CLOSE: SendMessageW(w, WM_COMMAND, ID_STOP, 0); return 0;
    case WM_CTLCOLORSTATIC: { const int id = GetDlgCtrlID((HWND)b); if (id == ID_HEAD || id == ID_SUB || id == ID_LIC) { SetBkColor((HDC)a, GetSysColor(COLOR_WINDOW)); return (LRESULT)GetSysColorBrush(COLOR_WINDOW); } break; }
    case WM_ERASEBKGND: { RECT r; GetClientRect(w, &r); r.bottom = px(76); FillRect((HDC)a, &r, GetSysColorBrush(COLOR_WINDOW)); r.top = r.bottom; r.bottom = px(2000); FillRect((HDC)a, &r, GetSysColorBrush(COLOR_BTNFACE)); return 1; }
    }
    return DefWindowProcW(w, m, a, b);
}
static HWND ctl(const WCHAR *cls, const WCHAR *t, DWORD st, DWORD ex, int id, int x, int y, int cx, int cy)
{
    HWND c = CreateWindowExW(ex, cls, t, WS_CHILD | WS_VISIBLE | st, px(x), px(y), px(cx), px(cy), U.w, (HMENU)(INT_PTR)id, GetModuleHandleW(L"msi.dll"), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)(id == ID_HEAD ? U.big : U.f), TRUE);
    return c;
}
static void clear(void) { for (int i = ID_BAR; i <= ID_LBL; i++) if (i != ID_HEAD && i != ID_SUB) { HWND c = GetDlgItem(U.w, i); if (c) DestroyWindow(c); } }
static void wait_answer(void) { U.answer = 0; MSG m; while (!U.answer && !U.cancel) { const BOOL g = GetMessageW(&m, NULL, 0, 0); if (g <= 0) { if (!g) PostQuitMessage((int)m.wParam); U.answer = 2; break; } if (!IsDialogMessageW(U.w, &m)) { TranslateMessage(&m); DispatchMessageW(&m); } } }

void ui_open(session *s)
{
    memset(&U, 0, sizeof U);
    if (s->ui < 3) return;
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_PROGRESS_CLASS }; InitCommonControlsEx(&ic);
    HDC d = GetDC(NULL); U.dpi = GetDeviceCaps(d, LOGPIXELSX); ReleaseDC(NULL, d);
    U.f = CreateFontW(-px(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); U.big = CreateFontW(-px(18), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW c = { .lpfnWndProc = proc, .hInstance = GetModuleHandleW(L"msi.dll"), .lpszClassName = L"PortalsInstaller", .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), .hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1) }; RegisterClassW(&c);
    RECT r = { 0, 0, px(500), px(370) }; const DWORD st = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN; AdjustWindowRect(&r, st, FALSE);
    const int w = r.right - r.left, h = r.bottom - r.top; const WCHAR *n = p_get(s, L"ProductName"), *man = p_get(s, L"Manufacturer"); WCHAR *t = wfmt(L"%s Setup", n), *sub = wfmt(L"Version %s%s%s", p_get(s, L"ProductVersion"), man[0] ? L"  -  " : L"", man);
    U.w = CreateWindowExW(0, L"PortalsInstaller", t, st, (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, g_owner, NULL, c.hInstance, NULL);
    if (!U.w) { free(t); free(sub); return; }
    ctl(L"STATIC", n, SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, ID_HEAD, 22, 14, 456, 28); ctl(L"STATIC", sub, SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, ID_SUB, 22, 45, 456, 20);
    free(t); free(sub);
}
void ui_close(void) { if (U.w) DestroyWindow(U.w); if (U.f) DeleteObject(U.f); if (U.big) DeleteObject(U.big); memset(&U, 0, sizeof U); }

/* the licence of the package's own dialogs, RTF as it always is: only its text */
static void rtf_put(void *x, unsigned short c) { sb_add(x, (WCHAR *)&c, 1); }
static unsigned short rtf_high(unsigned char c) { WCHAR w = c; const char a = (char)c; MultiByteToWideChar(1252, 0, &a, 1, &w, 1); return w; }
static WCHAR *rtf_text(const WCHAR *r)
{
    sbuf o = { 0 }; if (wcsncmp(r, L"{\\rtf", 5)) return wd(r);
    char *b = w2ad(r, 1252); rtf_plain((unsigned char *)b, strlen(b), rtf_put, &o, rtf_high); free(b);
    return o.s ? o.s : wd(L"");
}
int ui_welcome(session *s)
{
    if (!U.w || s->ui < 5) return 1;
    const int gone = !wcscmp(p_get(s, L"REMOVE"), L"ALL"), again = s->installed && !gone; WCHAR *lic = NULL, *key = NULL;
    if (again && !p_get(s, L"REINSTALL")[0] && !p_get(s, L"ADDLOCAL")[0] && !p_get(s, L"REMOVE")[0]) {       /* maintenance: repair or remove */
        ctl(L"STATIC", L"This product is already installed. Repair writes its files and settings again; Remove takes it off this computer.", SS_LEFT, 0, ID_LBL, 22, 96, 456, 50);
        ctl(L"BUTTON", L"&Repair", WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP, 0, ID_AGREE + 20, 34, 156, 300, 22); ctl(L"BUTTON", L"Re&move", BS_AUTORADIOBUTTON, 0, ID_AGREE + 21, 34, 182, 300, 22);
        HWND a = GetDlgItem(U.w, ID_AGREE + 20), b = GetDlgItem(U.w, ID_AGREE + 21); SendMessageW(a, BM_SETCHECK, 1, 0);
        ctl(L"BUTTON", L"&Next", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, ID_GO, 296, 328, 86, 26); ctl(L"BUTTON", L"Cancel", WS_TABSTOP, 0, ID_STOP, 392, 328, 86, 26);
        ShowWindow(U.w, SW_SHOW); SetFocus(a); tell("maintenance"); wait_answer();
        const int rm = SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED; DestroyWindow(a); DestroyWindow(b); clear();
        if (U.answer != 1) return 0;
        if (rm) { p_set(s, L"REMOVE", L"ALL"); s->uninstalling = 1; } else { p_set(s, L"REINSTALL", L"ALL"); p_set(s, L"REINSTALLMODE", L"omus"); }
        return 1;
    }
    if (!gone && !again) {
        db_table *t = db_get(&s->db->d, "Control"); ROWS(t, r) if (!lic && !_wcsicmp(w_cell(s->db, t, r, "Type"), L"ScrollableText") && w_cell(s->db, t, r, "Text")[0]) lic = rtf_text(w_cell(s->db, t, r, "Text"));
        key = wd(p_get(s, L"WIXUI_INSTALLDIR"));
        if (key[0]) { if (s_action(s, L"CostInitialize") || s_action(s, L"FileCost") || s_action(s, L"CostFinalize") || !s_dir(s, key)) key[0] = 0; }
    }
    WCHAR *t = gone ? wfmt(L"%s will be removed from this computer.", p_get(s, L"ProductName")) : again ? wd(L"The installation will be changed.") : wfmt(L"This installs %s for %s.", p_get(s, L"ProductName"), s->machine ? L"everyone who uses this computer" : L"you only");
    int y = 96; ctl(L"STATIC", t, SS_LEFT | SS_NOPREFIX, 0, ID_LBL, 22, y, 456, 36); free(t); y += 38;
    if (lic && lic[0]) { ctl(L"EDIT", lic, WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE, ID_LIC, 22, y, 456, 100); y += 106; ctl(L"BUTTON", L"I &accept the licence terms", WS_TABSTOP | BS_AUTOCHECKBOX, 0, ID_AGREE, 22, y, 400, 22); y += 28; }
    if (key && key[0]) { ctl(L"STATIC", L"Folder:", SS_LEFT, 0, ID_FILE, 22, y, 200, 18); ctl(L"EDIT", s_dir(s, key)->path, WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, ID_EDIT, 22, y + 20, 356, 24); ctl(L"BUTTON", L"&Browse...", WS_TABSTOP, 0, ID_BROWSE, 388, y + 19, 90, 26); }
    HWND go = ctl(L"BUTTON", gone ? L"&Remove" : again ? L"&Next" : L"&Install", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, ID_GO, 296, 328, 86, 26); ctl(L"BUTTON", L"Cancel", WS_TABSTOP, 0, ID_STOP, 392, 328, 86, 26);
    if (lic && lic[0]) EnableWindow(go, FALSE);
    ShowWindow(U.w, SW_SHOW); SetFocus(lic && lic[0] ? GetDlgItem(U.w, ID_AGREE) : go);
    int ok = 0; tell(gone ? "remove" : "welcome");
    for (;;) {
        wait_answer(); if (U.answer != 1) break;
        if (key && key[0]) {
            WCHAR p[MAX_PATH + 2]; GetDlgItemTextW(U.w, ID_EDIT, p, MAX_PATH);
            if (!iswalpha(p[0]) || p[1] != ':' || p[2] != '\\' || wcspbrk(p + 2, L":*?\"<>|/") || wcsstr(p, L"\\..")) { MessageBoxW(U.w, L"Type a full path, for example C:\\Programs\\Name.", L"Setup", MB_ICONWARNING); continue; }
            p_set(s, key, p);
        }
        ok = 1; break;
    }
    clear(); free(lic); free(key);
    return ok;
}
static void progress_page(void)
{
    if (!U.w || U.busy) return;
    U.busy = 1; clear();
    ctl(L"STATIC", L"Preparing...", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, ID_WHAT, 22, 110, 456, 20); ctl(PROGRESS_CLASSW, L"", 0, 0, ID_BAR, 22, 138, 456, 18); ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, 0, ID_FILE, 22, 166, 456, 20);
    ctl(L"BUTTON", L"Cancel", WS_TABSTOP, 0, ID_STOP, 392, 328, 86, 26);
    ShowWindow(U.w, SW_SHOW); InvalidateRect(U.w, NULL, TRUE); pump();
}
void ui_action(session *s, const WCHAR *n)
{
    if (!U.w || U.cancel) return;
    db_table *t = db_get(&s->db->d, "ActionText"); uint32_t *r = w_find(s->db, t, n); const WCHAR *d = r ? w_cell(s->db, t, r, "Description") : L"";
    static const WCHAR *const std[][2] = { { L"InstallFiles", L"Copying new files" }, { L"RemoveFiles", L"Removing files" }, { L"WriteRegistryValues", L"Writing system registry values" }, { L"CreateShortcuts", L"Creating shortcuts" }, { L"RemoveExistingProducts", L"Removing older versions" }, { L"InstallFinalize", L"Finishing" }, { L"CostFinalize", L"Computing space requirements" } };
    if (!d[0]) for (unsigned i = 0; i < sizeof std / sizeof *std; i++) if (!wcscmp(std[i][0], n)) d = std[i][1];
    if (U.busy || s->costed) progress_page();
    if (d[0]) SetDlgItemTextW(U.w, ID_WHAT, d);
    pump();
}
void ui_text(const WCHAR *t) { static DWORD last; if (!U.w || !U.busy) return; const DWORD n = GetTickCount(); if (n - last < 60) return; last = n; SetDlgItemTextW(U.w, ID_FILE, t); pump(); }
void ui_progress(int done, int total)
{
    static int was = -1; const int p = total > 0 ? (int)((long long)done * 1000 / total) : 0;
    if (!U.w || !U.busy || p == was) return;
    was = p; SendDlgItemMessageW(U.w, ID_BAR, PBM_SETRANGE32, 0, 1000); SendDlgItemMessageW(U.w, ID_BAR, PBM_SETPOS, (WPARAM)p, 0); pump();
}
int ui_cancelled(session *s) { (void)s; if (!U.w) return 0; pump(); return U.cancel; }
int ui_error(session *s, const WCHAR *t, UINT type) { if (s->ui < 3) return 0; UINT k = type & 0xFF; if (!(k & 0xF0)) k |= MB_ICONERROR; return MessageBoxW(U.w ? U.w : g_owner, t, p_get(s, L"ProductName"), k); }
void ui_finish(session *s, UINT e)
{
    if (!U.w) return;
    U.busy = 0; U.cancel = 0;
    const int ok = !e || e == ERROR_SUCCESS_REBOOT_REQUIRED; const WCHAR *n = p_get(s, L"ProductName");
    if (s->ui < 5) { if (!ok && e != ERROR_INSTALL_USEREXIT) { WCHAR *t = wfmt(L"%s\n\nNothing was changed (error %d).", s->errtext ? s->errtext : L"The installation did not succeed.", (int)e); MessageBoxW(U.w, t, n, MB_ICONERROR); free(t); } return; }
    if (e == ERROR_INSTALL_USEREXIT && !s->costed) return;
    clear();
    WCHAR *t = ok ? wfmt(L"%s was %s.%s", n, s->uninstalling ? L"removed" : L"installed", e ? L"\r\n\r\nRestart the computer to finish." : L"") : e == ERROR_INSTALL_USEREXIT ? wd(L"The installation was cancelled. Nothing was changed.") : wfmt(L"The installation did not succeed, and its changes were undone.\r\n\r\n%s (error %d)", s->errtext ? s->errtext : L"", (int)e);
    ctl(L"STATIC", t, SS_LEFT | SS_NOPREFIX, 0, ID_LBL, 22, 100, 456, 180); free(t);
    SetFocus(ctl(L"BUTTON", L"&Finish", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, ID_GO, 392, 328, 86, 26));
    ShowWindow(U.w, SW_SHOW); InvalidateRect(U.w, NULL, TRUE); tell(ok ? "finished" : "failed"); wait_answer();
}
