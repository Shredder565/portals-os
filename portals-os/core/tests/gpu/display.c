/* display.c - "Display settings": a small Win32 program that lists the
 * display adapter and its modes (EnumDisplayDevicesW, EnumDisplaySettingsW),
 * changes the resolution (ChangeDisplaySettingsExW) and then asks, like
 * Windows, "Keep these display settings?" - reverting by itself after 15
 * seconds unless "Keep changes" is pressed.
 *
 *   display            the settings window
 *   display 1920x1080  the same, and apply that mode at once
 *   display max        only a maximised test window (for the re-layout tests)
 *
 * Reports "GUITEST display ..." lines on stdout (the serial log) for
 * tests/gpu/gpu-test.py. Built with mingw -mwindows. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define MAXM 24
#define ID_APPLY 100
#define ID_MODE0 200
#define ID_KEEP 300
#define ID_REVERT 301
#define REVERT_SECONDS 15

static HINSTANCE inst;
static HWND main_wnd, apply_btn, cur_label, keep_wnd, keep_text, keep_btn, revert_btn, mode_btn[MAXM];
static struct { DWORD w, h, hz; } modes[MAXM];
static int nmodes, sel = -1, countdown;
static DWORD old_w, old_h, old_hz;
static char auto_mode[32];

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("GUITEST display ");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static void center_of(HWND h, int *x, int *y)
{
    RECT r;
    GetWindowRect(h, &r);
    *x = (r.left + r.right) / 2; *y = (r.top + r.bottom) / 2;
}

static void report_positions(void)
{
    int x, y;
    for (int i = 0; i < nmodes; i++) {
        center_of(mode_btn[i], &x, &y);
        say("mode-button %lux%lu at %d,%d", modes[i].w, modes[i].h, x, y);
    }
    center_of(apply_btn, &x, &y);
    say("apply-button at %d,%d", x, y);
}

static void show_current(void)
{
    DEVMODEW dm;
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    wchar_t t[96];
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
        wsprintfW(t, L"Current: %lu x %lu, %lu Hz, %lu bits", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, dm.dmBitsPerPel);
    else wsprintfW(t, L"Current: unknown");
    SetWindowTextW(cur_label, t);
}

static LONG set_mode(DWORD w, DWORD h, DWORD hz)
{
    DEVMODEW dm;
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    dm.dmPelsWidth = w; dm.dmPelsHeight = h; dm.dmBitsPerPel = 32; dm.dmDisplayFrequency = hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | (hz ? DM_DISPLAYFREQUENCY : 0);
    LONG t = ChangeDisplaySettingsExW(NULL, &dm, NULL, CDS_TEST, NULL);
    if (t != DISP_CHANGE_SUCCESSFUL) return t;
    return ChangeDisplaySettingsExW(NULL, &dm, NULL, 0, NULL);
}

static void close_keep(void)
{
    if (!keep_wnd) return;
    KillTimer(keep_wnd, 1);
    HWND k = keep_wnd;
    keep_wnd = NULL;
    EnableWindow(main_wnd, TRUE);
    DestroyWindow(k);
    SetForegroundWindow(main_wnd);
}

static void update_countdown(void)
{
    wchar_t t[96];
    wsprintfW(t, L"Reverting to previous display settings in %d seconds.", countdown);
    SetWindowTextW(keep_text, t);
}

static LRESULT CALLBACK keep_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (--countdown <= 0) {
            close_keep();
            LONG r = set_mode(old_w, old_h, 0);
            say("reverted to %lux%lu (timeout) result=%ld cx=%d cy=%d", old_w, old_h, r, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
            show_current();
        } else update_countdown();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_KEEP || LOWORD(wp) == IDOK) {
            close_keep();
            say("kept %dx%d", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        } else if (LOWORD(wp) == ID_REVERT || LOWORD(wp) == IDCANCEL) {
            close_keep();
            LONG r = set_mode(old_w, old_h, 0);
            say("reverted to %lux%lu (button) result=%ld cx=%d cy=%d", old_w, old_h, r, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
            show_current();
        }
        return 0;
    case WM_CLOSE:
        SendMessageW(h, WM_COMMAND, ID_REVERT, 0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void open_keep(void)
{
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    int w = 460, hh = 190;
    keep_wnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"PortalsKeepDisplay", L"Display Settings",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU, (sw - w) / 2, (sh - hh) / 2 - 40, w, hh, main_wnd, NULL, inst, NULL);
    HFONT bold = CreateFontW(-16, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, 0, L"Segoe UI");
    HWND q = CreateWindowW(L"STATIC", L"Keep these display settings?", WS_CHILD | WS_VISIBLE, 20, 16, 420, 24, keep_wnd, NULL, inst, NULL);
    SendMessageW(q, WM_SETFONT, (WPARAM)bold, TRUE);
    keep_text = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 20, 50, 420, 20, keep_wnd, NULL, inst, NULL);
    keep_btn = CreateWindowW(L"BUTTON", L"Keep changes", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                             w - 2 * 130 - 30, hh - 32 - 56, 130, 32, keep_wnd, (HMENU)ID_KEEP, inst, NULL);
    revert_btn = CreateWindowW(L"BUTTON", L"Revert", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                               w - 130 - 20, hh - 32 - 56, 130, 32, keep_wnd, (HMENU)ID_REVERT, inst, NULL);
    countdown = REVERT_SECONDS;
    update_countdown();
    EnableWindow(main_wnd, FALSE);
    ShowWindow(keep_wnd, SW_SHOW);
    SetFocus(keep_btn);
    SetTimer(keep_wnd, 1, 1000, NULL);
    int kx, ky, rx, ry;
    center_of(keep_btn, &kx, &ky);
    center_of(revert_btn, &rx, &ry);
    say("keep-dialog open keep at %d,%d revert at %d,%d seconds=%d", kx, ky, rx, ry, countdown);
}

static void apply(int i)
{
    if (i < 0 || i >= nmodes || keep_wnd) return;
    DEVMODEW cur;
    memset(&cur, 0, sizeof cur);
    cur.dmSize = sizeof cur;
    EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &cur);
    old_w = cur.dmPelsWidth; old_h = cur.dmPelsHeight; old_hz = cur.dmDisplayFrequency;
    if (old_w == modes[i].w && old_h == modes[i].h) { say("already %lux%lu", old_w, old_h); return; }
    LONG r = set_mode(modes[i].w, modes[i].h, modes[i].hz);
    say("changed %lux%lu -> %lux%lu result=%ld cx=%d cy=%d", old_w, old_h, modes[i].w, modes[i].h, r,
        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    show_current();
    if (r == DISP_CHANGE_SUCCESSFUL) open_keep();
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        DISPLAY_DEVICEW dd;
        memset(&dd, 0, sizeof dd);
        dd.cb = sizeof dd;
        wchar_t title[200] = L"Display 1";
        if (EnumDisplayDevicesW(NULL, 0, &dd, 0)) {
            wsprintfW(title, L"%s: %s", dd.DeviceName, dd.DeviceString);
            char n[64], s[160];
            WideCharToMultiByte(CP_UTF8, 0, dd.DeviceName, -1, n, sizeof n, NULL, NULL);
            WideCharToMultiByte(CP_UTF8, 0, dd.DeviceString, -1, s, sizeof s, NULL, NULL);
            say("device name=[%s] string=[%s] flags=%lx", n, s, dd.StateFlags);
        }
        CreateWindowW(L"STATIC", title, WS_CHILD | WS_VISIBLE, 20, 14, 520, 20, h, NULL, inst, NULL);
        cur_label = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 20, 38, 520, 20, h, NULL, inst, NULL);
        DEVMODEW dm;
        char list[600] = "";
        for (DWORD i = 0; nmodes < MAXM; i++) {
            memset(&dm, 0, sizeof dm);
            dm.dmSize = sizeof dm;
            if (!EnumDisplaySettingsW(NULL, i, &dm)) break;
            int dup = 0;
            for (int k = 0; k < nmodes; k++) if (modes[k].w == dm.dmPelsWidth && modes[k].h == dm.dmPelsHeight) dup = 1;
            if (dup || dm.dmBitsPerPel != 32) continue;
            modes[nmodes].w = dm.dmPelsWidth; modes[nmodes].h = dm.dmPelsHeight; modes[nmodes].hz = dm.dmDisplayFrequency;
            char one[24];
            sprintf(one, " %lux%lu", dm.dmPelsWidth, dm.dmPelsHeight);
            if (strlen(list) + strlen(one) < sizeof list) strcat(list, one);
            nmodes++;
        }
        DEVMODEW cur;
        memset(&cur, 0, sizeof cur);
        cur.dmSize = sizeof cur;
        EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &cur);
        for (int i = 0; i < nmodes; i++) {
            wchar_t t[32];
            wsprintfW(t, L"%lu x %lu", modes[i].w, modes[i].h);
            mode_btn[i] = CreateWindowW(L"BUTTON", t, WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | (i == 0 ? WS_GROUP : 0),
                                        34 + (i % 3) * 170, 92 + (i / 3) * 30, 160, 24, h, (HMENU)(INT_PTR)(ID_MODE0 + i), inst, NULL);
            if (modes[i].w == cur.dmPelsWidth && modes[i].h == cur.dmPelsHeight) { SendMessageW(mode_btn[i], BM_SETCHECK, BST_CHECKED, 0); sel = i; }
        }
        /* the group box after the radio buttons: siblings created earlier are on top */
        CreateWindowW(L"BUTTON", L"Display resolution", WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 14, 66, 532, 300, h, NULL, inst, NULL);
        apply_btn = CreateWindowW(L"BUTTON", L"Apply", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 416, 380, 130, 32, h, (HMENU)ID_APPLY, inst, NULL);
        show_current();
        say("modes=%d list=%s current=%lux%lu@%lu cx=%d cy=%d", nmodes, list, cur.dmPelsWidth, cur.dmPelsHeight, cur.dmDisplayFrequency,
            GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) >= ID_MODE0 && LOWORD(wp) < ID_MODE0 + nmodes) { sel = LOWORD(wp) - ID_MODE0; say("selected %lux%lu", modes[sel].w, modes[sel].h); }
        else if (LOWORD(wp) == ID_APPLY || LOWORD(wp) == IDOK) apply(sel);
        return 0;
    case WM_DISPLAYCHANGE: {
        RECT r;
        GetWindowRect(h, &r);
        say("WM_DISPLAYCHANGE %dx%d bpp=%d window at %ld,%ld", LOWORD(lp), HIWORD(lp), (int)wp, r.left, r.top);
        show_current();
        for (int i = 0; i < nmodes; i++) {               /* the radio buttons follow a change made elsewhere */
            int on = modes[i].w == LOWORD(lp) && modes[i].h == HIWORD(lp);
            SendMessageW(mode_btn[i], BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
            if (on) sel = i;
        }
        report_positions();
        return 0;
    }
    case WM_DESTROY: say("closed"); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK max_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE: say("max-window size %dx%d maximized=%d", LOWORD(lp), HIWORD(lp), wp == SIZE_MAXIMIZED); return 0;
    case WM_DISPLAYCHANGE: say("max-window WM_DISPLAYCHANGE %dx%d", LOWORD(lp), HIWORD(lp)); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH b = CreateSolidBrush(RGB(0x3C, 0x6E, 0x91));
        FillRect(dc, &rc, b);
        DeleteObject(b);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        wchar_t t[64];
        wsprintfW(t, L"Maximised window: client %ld x %ld", rc.right, rc.bottom);
        DrawTextW(dc, t, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)show;
    inst = hi;
    WNDCLASSW wc = { 0 };
    wc.hInstance = hi;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    if (cmd && !strncmp(cmd, "max", 3)) {
        wc.lpfnWndProc = max_proc;
        wc.lpszClassName = L"PortalsMaxTest";
        RegisterClassW(&wc);
        HWND m = CreateWindowW(L"PortalsMaxTest", L"Maximised test window", WS_OVERLAPPEDWINDOW, 60, 60, 500, 300, NULL, NULL, hi, NULL);
        ShowWindow(m, SW_SHOWMAXIMIZED);
        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        return 0;
    }
    if (cmd) { strncpy(auto_mode, cmd, sizeof auto_mode - 1); }
    wc.lpfnWndProc = main_proc;
    wc.lpszClassName = L"PortalsDisplaySettings";
    RegisterClassW(&wc);
    wc.lpfnWndProc = keep_proc;
    wc.lpszClassName = L"PortalsKeepDisplay";
    RegisterClassW(&wc);
    main_wnd = CreateWindowW(L"PortalsDisplaySettings", L"Display settings", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             80, 60, 576, 470, NULL, NULL, hi, NULL);
    ShowWindow(main_wnd, SW_SHOW);
    UpdateWindow(main_wnd);
    report_positions();
    say("ready");
    unsigned aw = 0, ah = 0;
    const char *p = auto_mode;
    while (*p >= '0' && *p <= '9') aw = aw * 10 + (unsigned)(*p++ - '0');
    if (*p == 'x') { p++; while (*p >= '0' && *p <= '9') ah = ah * 10 + (unsigned)(*p++ - '0'); }
    if (aw && ah) {
        for (int i = 0; i < nmodes; i++)
            if (modes[i].w == aw && modes[i].h == ah) { SendMessageW(mode_btn[i], BM_CLICK, 0, 0); apply(i); }
    }
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (keep_wnd && IsDialogMessageW(keep_wnd, &m)) continue;
        if (IsDialogMessageW(main_wnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
