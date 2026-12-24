/*
 * run.exe - the Run dialog of the Portals desktop on Portals Core (Win+R).
 *
 * "Open:" takes the name of a program (looked up in C:\PORTALS\APPS and
 * C:\PORTALS\SYSTEM; a console program opens in a terminal window), a folder
 * (opens in Explorer) or a document (ShellExecute: the program registered for
 * its file type). The last commands are kept in
 * HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\RunMRU like on
 * Windows; Up/Down walk through them. Browse... is the common Open dialog.
 */
#include "ui.h"
#include <shellapi.h>
#include <commdlg.h>

#define MRU_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\RunMRU"
static HWND hMain, hEdit;
static Canvas cv;
static RECT rc_ok, rc_cancel, rc_browse;
static int hot, mru_pos = -1;
static WCHAR mru[8][400];
static int nmru;

static void mru_load(void)
{
    WCHAR order[16] = L"", name[2] = L"a";
    reg_get_sz(HKEY_CURRENT_USER, MRU_KEY, L"MRUList", order, 16);
    nmru = 0;
    for (int i = 0; order[i] && nmru < 8; i++) {
        name[0] = order[i];
        if (reg_get_sz(HKEY_CURRENT_USER, MRU_KEY, name, mru[nmru], 400) && mru[nmru][0]) nmru++;
    }
}
static void mru_add(const WCHAR *cmd)
{
    WCHAR list[8][400], order[16], name[2] = L"a";
    int n = 0;
    lstrcpynW(list[n++], cmd, 400);
    for (int i = 0; i < nmru && n < 8; i++) if (lstrcmpiW(mru[i], cmd)) lstrcpyW(list[n++], mru[i]);
    for (int i = 0; i < n; i++) { name[0] = (WCHAR)(L'a' + i); order[i] = name[0]; reg_set_sz(HKEY_CURRENT_USER, MRU_KEY, name, list[i]); }
    order[n] = 0;
    reg_set_sz(HKEY_CURRENT_USER, MRU_KEY, L"MRUList", order);
}

static void button(RECT *r, const WCHAR *label, int primary, int is_hot)
{
    int w = r->right - r->left, h = r->bottom - r->top;
    if (primary) cv_round(&cv, (float)r->left, (float)r->top, (float)w, (float)h, 5, is_hot ? T.accent_hi : T.accent, 255);
    else { cv_round(&cv, (float)r->left, (float)r->top, (float)w, (float)h, 5, is_hot ? T.press : T.hover, 255); cv_round_line(&cv, (float)r->left, (float)r->top, (float)w, (float)h, 5, 1, T.border, 255); }
    cv_text_in(&cv, ui_font(13, primary), r->left, r->top, w, h, label, primary ? T.accent_text : T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static void draw(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    cv_size(&cv, rc.right, rc.bottom);
    cv_fill(&cv, 0, 0, rc.right, rc.bottom, T.bg);
    ui_icon(&cv, IC_RUN, 24, 22, 30, T.accent, NULL);
    cv_text_in(&cv, ui_font(13, 0), 72, 18, rc.right - 96, 40, L"Type the name of a program, folder or document, and Portals will open it for you.", T.text, DT_WORDBREAK);
    cv_text(&cv, ui_font(13, 0), 24, 82, L"Open:", T.text);
    cv_round(&cv, 72, 74, (float)(rc.right - 72 - 24), 32, 5, T.panel, 255);
    cv_round_line(&cv, 72, 74, (float)(rc.right - 72 - 24), 32, 5, 1, T.border, 255);
    cv_fill(&cv, 74, 104, rc.right - 72 - 28, 2, T.accent);
    cv_fill(&cv, 0, rc.bottom - 60, rc.right, 60, T.panel);
    cv_fill(&cv, 0, rc.bottom - 60, rc.right, 1, T.border);
    SetRect(&rc_browse, rc.right - 24 - 96, rc.bottom - 46, rc.right - 24, rc.bottom - 14);
    SetRect(&rc_cancel, rc_browse.left - 10 - 96, rc.bottom - 46, rc_browse.left - 10, rc.bottom - 14);
    SetRect(&rc_ok, rc_cancel.left - 10 - 96, rc.bottom - 46, rc_cancel.left - 10, rc.bottom - 14);
    button(&rc_ok, L"OK", 1, hot == 1);
    button(&rc_cancel, L"Cancel", 0, hot == 2);
    button(&rc_browse, L"Browse...", 0, hot == 3);
}

static void go(void)
{
    WCHAR t[400], file[400], path[MAX_PATH], *params = NULL;
    GetWindowTextW(hEdit, t, 400);
    WCHAR *s = t;
    while (*s == L' ') s++;
    if (!*s) return;
    int n = 0;
    if (*s == L'"') { s++; while (*s && *s != L'"') file[n++] = *s++; if (*s) s++; }
    else while (*s && *s != L' ') file[n++] = *s++;
    file[n] = 0;
    while (*s == L' ') s++;
    if (*s) params = s;
    char a[300];
    WideCharToMultiByte(CP_UTF8, 0, file, -1, a, sizeof a, NULL, NULL);
    a[299] = 0;
    ui_log("[run] open: %s\n", a);
    mru_add(t);
    ShowWindow(hMain, SW_HIDE);
    int ok = 0;
    WCHAR exp[MAX_PATH];
    if (ExpandEnvironmentStringsW(file, exp, MAX_PATH) && exp[0]) lstrcpynW(file, exp, 400);
    DWORD at = GetFileAttributesW(file);
    if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) { ui_open_path(NULL, file); ok = 1; }
    else if (ui_find_program(file, path)) {
        WCHAR cmd[900];
        int gui = ui_exe_is_gui(path);
        if (params) wsprintfW(cmd, gui ? L"\"%s\" %s" : L"terminal.exe \"%s\" %s", path, params);
        else wsprintfW(cmd, gui ? L"\"%s\"" : L"terminal.exe \"%s\"", path);
        ok = ui_run(cmd);
    }
    if (!ok) ok = (INT_PTR)ShellExecuteW(NULL, L"open", file, params, NULL, SW_SHOWNORMAL) > 32;
    if (!ok) {
        WCHAR msg[600];
        wsprintfW(msg, L"Portals cannot find '%s'. Make sure you typed the name correctly, and then try again.", file);
        ui_log("[run] not found: %s\n", a);
        MessageBoxW(NULL, msg, L"Run", MB_OK | MB_ICONWARNING);
        ShowWindow(hMain, SW_SHOW); SetFocus(hEdit); SendMessageW(hEdit, EM_SETSEL, 0, -1);
        return;
    }
    DestroyWindow(hMain);
}
static void browse(void)
{
    WCHAR file[MAX_PATH] = L"";
    OPENFILENAMEW of;
    ZeroMemory(&of, sizeof of);
    of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = file; of.nMaxFile = MAX_PATH;
    of.lpstrFilter = L"Programs (*.exe)\0*.exe\0All files (*.*)\0*.*\0"; of.lpstrTitle = L"Browse";
    of.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&of)) {
        WCHAR q[MAX_PATH + 4];
        int sp = 0;
        for (WCHAR *p = file; *p; p++) if (*p == L' ') sp = 1;
        wsprintfW(q, sp ? L"\"%s\"" : L"%s", file);
        SetWindowTextW(hEdit, q);
    }
    SetFocus(hEdit);
}

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); draw(); cv_show_wnd(&cv, dc, h); EndPaint(h, &ps); return 0; }
    case WM_CTLCOLOREDIT: SetTextColor((HDC)w, RGB((T.text >> 16) & 255, (T.text >> 8) & 255, T.text & 255)); SetBkColor((HDC)w, RGB((T.panel >> 16) & 255, (T.panel >> 8) & 255, T.panel & 255)); {
        static HBRUSH br; static u32 was = 0xFFFFFFFF;
        if (was != T.panel) { if (br) DeleteObject(br); br = CreateSolidBrush(RGB((T.panel >> 16) & 255, (T.panel >> 8) & 255, T.panel & 255)); was = T.panel; }
        return (LRESULT)br; }
    case WM_MOUSEMOVE: case WM_MOUSELEAVE: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), nh = 0;
        if (m == WM_MOUSEMOVE) {
            nh = pt_in(x, y, &rc_ok) ? 1 : pt_in(x, y, &rc_cancel) ? 2 : pt_in(x, y, &rc_browse) ? 3 : 0;
            TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 };
            TrackMouseEvent(&t);
        }
        if (nh != hot) { hot = nh; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (pt_in(x, y, &rc_ok)) go();
        else if (pt_in(x, y, &rc_cancel)) DestroyWindow(h);
        else if (pt_in(x, y, &rc_browse)) browse();
        return 0;
    }
    case WM_SETFOCUS: if (hEdit) SetFocus(hEdit); return 0;
    case WM_SETTINGCHANGE: theme_load(); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)cmdl; (void)show;
    HWND other = FindWindowW(L"PortalsRun", NULL);
    if (other) { SetForegroundWindow(other); return 0; }
    theme_load();
    mru_load();
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = Proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsRun"; wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = 460, h = 236;
    hMain = CreateWindowExW(0, L"PortalsRun", L"Run", WS_POPUP | WS_CAPTION | WS_SYSMENU, wa.left + 12, wa.bottom - 12 - h, w, h, NULL, NULL, inst, NULL);
    RECT rc;
    GetClientRect(hMain, &rc);
    hEdit = CreateWindowExW(0, L"EDIT", nmru ? mru[0] : L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 82, 81, rc.right - 82 - 34, 20, hMain, (HMENU)100, inst, NULL);
    SendMessageW(hEdit, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
    ShowWindow(hMain, SW_SHOW);
    SetForegroundWindow(hMain);
    SetFocus(hEdit);
    SendMessageW(hEdit, EM_SETSEL, 0, -1);
    RECT er;
    GetWindowRect(hEdit, &er);
    ui_log("[run] dialog open, edit at %d,%d\n", (int)(er.left + 40), (int)(er.top + 10));
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) { go(); continue; }
            if (msg.wParam == VK_ESCAPE) { DestroyWindow(hMain); continue; }
            if ((msg.wParam == VK_UP || msg.wParam == VK_DOWN) && nmru) {
                mru_pos += msg.wParam == VK_DOWN ? 1 : -1;
                if (mru_pos < 0) mru_pos = nmru - 1;
                if (mru_pos >= nmru) mru_pos = 0;
                SetWindowTextW(hEdit, mru[mru_pos]); SendMessageW(hEdit, EM_SETSEL, 0, -1);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
