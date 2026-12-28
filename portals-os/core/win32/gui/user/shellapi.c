/*
 * shellapi.c - the user-mode half of the shell interface (kernel/shell.c):
 *
 *   user32   RegisterShellHookWindow, DeregisterShellHookWindow,
 *            SetTaskmanWindow, GetTaskmanWindow, SetShellWindow(Ex),
 *            GetShellWindow, RegisterHotKey, UnregisterHotKey,
 *            SetLayeredWindowAttributes, GetLayeredWindowAttributes,
 *            SwitchToThisWindow, ExitWindowsEx, GetLastInputInfo,
 *            IsHungAppWindow, LockWorkStation (not yet: FALSE)
 *   shell32  Shell_NotifyIconW/A (the icon's pixels, tip and callback message
 *            go to the kernel's notification area table; the shell program
 *            draws them and posts the callback), SHAppBarMessage,
 *            PortalsTrayEnum (private: the shell lists the icons)
 *   dwmapi   DwmSetWindowAttribute (DWMWA_WINDOW_CORNER_PREFERENCE: rounded
 *            popups with a shadow, DWMWA_BORDER_COLOR), DwmIsCompositionEnabled,
 *            DwmExtendFrameIntoClientArea, DwmFlush, DwmGetWindowAttribute,
 *            DwmDefWindowProc
 */
#include "u.h"

GUI_SYSCALL(NtShell, 0x1024);
_Static_assert(NR_Shell == 0x1024, "shell system call number");

typedef UINT (WINAPI *regmsg_fn)(const wchar *);
static UINT shellhook_msg(void)
{
    static UINT m;
    if (!m) { regmsg_fn f = (regmsg_fn)find_export(find_dll("user32.dll"), "RegisterWindowMessageW"); if (f) m = f((const wchar *)L"SHELLHOOK"); }
    return m;
}
static BOOL WINAPI RegisterShellHookWindow(HWND h) { return (BOOL)SYS(NtShell, SH_HOOK, h, 1, shellhook_msg()); }
static BOOL WINAPI DeregisterShellHookWindow(HWND h) { return (BOOL)SYS(NtShell, SH_HOOK, h, 0, 0); }
static BOOL WINAPI SetTaskmanWindow(HWND h) { BOOL r = (BOOL)SYS(NtShell, SH_TASKMAN, 1, h); deliver_sent(); return r; }
static HWND WINAPI GetTaskmanWindow(void) { return (HWND)SYS(NtShell, SH_TASKMAN, 0, 0); }
static BOOL WINAPI SetShellWindow(HWND h) { return (BOOL)SYS(NtShell, SH_SHELLWND, 1, h); }
static BOOL WINAPI SetShellWindowEx(HWND h, HWND listview) { (void)listview; return SetShellWindow(h); }
static HWND WINAPI GetShellWindow(void) { return (HWND)SYS(NtShell, SH_SHELLWND, 0, 0); }
static BOOL WINAPI RegisterHotKey(HWND h, int id, UINT mods, UINT vk)
{
    if (SYS(NtShell, SH_HOTKEY, h, KA((s64)id), KA((mods & 0xFFFF)) | KA((vk & 0xFF)) << 16, 1)) return TRUE;
    TEB_LAST_ERROR(teb()) = 1409;                      /* ERROR_HOTKEY_ALREADY_REGISTERED */
    return FALSE;
}
static BOOL WINAPI UnregisterHotKey(HWND h, int id) { return (BOOL)SYS(NtShell, SH_HOTKEY, h, KA((s64)id), 0, 0); }
static BOOL WINAPI SetLayeredWindowAttributes(HWND h, COLORREF key, BYTE alpha, DWORD flags)
{
    return (BOOL)SYS(NtShell, SH_LAYERED, h, 1, cref2px(key), KA(alpha) | KA((flags & 3)) << 8);
}
static BOOL WINAPI GetLayeredWindowAttributes(HWND h, COLORREF *key, BYTE *alpha, DWORD *flags)
{
    u64 r = SYS(NtShell, SH_LAYERED, h, 0, 0, 0);
    if (!r) return FALSE;
    if (key) *key = px2cref((u32)r & 0xFFFFFF);
    if (alpha) *alpha = (BYTE)(r >> 32);
    if (flags) *flags = (DWORD)(r >> 40) & 3;
    return TRUE;
}
static void WINAPI SwitchToThisWindow(HWND h, BOOL alt_tab) { (void)alt_tab; SYS(NtShell, SH_SWITCH, h); deliver_sent(); }
#define EWX_REBOOT 2
USER_SYSCALL(se_priv_op_, 0x1B12);
USER_SYSCALL(se_session_op_, 0x1B14);          /* src/se.c SE_SYS_SESSION: 1 = lock, 2 = sign out (win32/logon) */
static BOOL WINAPI ExitWindowsEx(UINT flags, DWORD reason)
{
    (void)reason;
    if (!(flags & (1 | 2 | 8))) {                                                  /* EWX_LOGOFF: the session is signed out */
        u64 e = KCALL(se_session_op_, 2);
        if (e) { TEB_LAST_ERROR(teb()) = (u32)e; return FALSE; }
        return TRUE;
    }
    /* shut down / restart: the caller must have enabled SeShutdownPrivilege (src/se.c SE_SYS_PRIV: checked, logged,
     * and done by the kernel - with or without the desktop) */
    u64 e = KCALL(se_priv_op_, 1 /* SEP_SHUTDOWN */, (flags & EWX_REBOOT) ? 1 : 0);
    if (e) { TEB_LAST_ERROR(teb()) = (u32)e; return FALSE; }
    return TRUE;
}
typedef struct { UINT cbSize; DWORD dwTime; } LASTINPUTINFO_;
static BOOL WINAPI GetLastInputInfo(LASTINPUTINFO_ *l) { if (!l) return FALSE; l->dwTime = (DWORD)SYS(NtShell, SH_INFO, SHI_LASTINPUT); return TRUE; }
static BOOL WINAPI IsHungAppWindow(HWND h) { (void)h; return FALSE; }
static BOOL WINAPI LockWorkStation(void) { u64 e = KCALL(se_session_op_, 1); if (e) { TEB_LAST_ERROR(teb()) = (u32)e; return FALSE; } return TRUE; }
/* private (user32): leave the desktop for the text console (the built-in Start menu's "Console") */
static BOOL WINAPI PortalsLeaveDesktop(void) { return (BOOL)SYS(NtShell, SH_POWER, 3); }
static BOOL WINAPI PortalsBuiltinShell(void) { return (BOOL)SYS(NtShell, SH_INFO, SHI_BUILTIN); }

#define E(n) { #n, (void *)n }
static const export_t shellapi_user32[] = {
    E(DeregisterShellHookWindow), E(ExitWindowsEx), E(GetLastInputInfo), E(GetLayeredWindowAttributes), E(GetShellWindow),
    E(GetTaskmanWindow), E(IsHungAppWindow), E(LockWorkStation), E(PortalsBuiltinShell), E(PortalsLeaveDesktop), E(RegisterHotKey),
    E(RegisterShellHookWindow), E(SetLayeredWindowAttributes), E(SetShellWindow), E(SetShellWindowEx), E(SetTaskmanWindow),
    E(SwitchToThisWindow), E(UnregisterHotKey),
    { NULL, NULL }
};
USER_DLL(user32_shellapi, "user32.dll", shellapi_user32);

/* ---- shell32: the notification area and appbars ---------------------------------- */
const u32 *uicon_pixels(HICON h, int *w, int *hh);     /* image.c */
typedef struct { DWORD cbSize; HWND hWnd; UINT uID, uFlags, uCallbackMessage; HICON hIcon; wchar szTip[128]; DWORD dwState, dwStateMask; } NOTIFYICONDATAW_;

static BOOL WINAPI Shell_NotifyIconW(DWORD msg, const NOTIFYICONDATAW_ *d)
{
    if (!d || d->cbSize < 40) return FALSE;
    tray_item *it = proc_alloc(sizeof *it);
    if (!it) return FALSE;
    memset(it, 0, sizeof *it);
    it->hwnd = d->hWnd; it->id = d->uID; it->flags = d->uFlags; it->cbmsg = d->uCallbackMessage;
    int tipmax = d->cbSize >= 40 + 256 ? 128 : d->cbSize >= 40 + 128 ? 64 : 0;
    if ((d->uFlags & 4) && tipmax) wcpy(it->tip, d->szTip, tipmax);
    if (d->cbSize >= 40 + 256 + 8 && (d->uFlags & 8)) it->state = d->dwState & d->dwStateMask;
    if ((d->uFlags & 2) && d->hIcon) {                 /* NIF_ICON: scale to 16x16 (box filter), straight ARGB */
        int w = 0, h = 0;
        const u32 *px = uicon_pixels(d->hIcon, &w, &h);
        if (px && w > 0 && h > 0) {
            for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
                int x0 = x * w / 16, x1 = (x + 1) * w / 16, y0 = y * h / 16, y1 = (y + 1) * h / 16;
                if (x1 <= x0) x1 = x0 + 1;
                if (y1 <= y0) y1 = y0 + 1;
                u32 a = 0, r = 0, g = 0, b = 0, n = 0;
                for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
                    u32 p = px[yy * w + xx], pa = p >> 24;
                    a += pa; r += ((p >> 16) & 0xFF) * pa; g += ((p >> 8) & 0xFF) * pa; b += (p & 0xFF) * pa; n++;
                }
                if (a) { r /= a; g /= a; b /= a; }
                it->icon[y * 16 + x] = (a / n) << 24 | r << 16 | g << 8 | b;
            }
            it->has_icon = 1;
        }
    }
    BOOL r = (BOOL)SYS(NtShell, SH_TRAY, msg, it);
    proc_free(it);
    return r;
}
typedef struct { DWORD cbSize; HWND hWnd; UINT uID, uFlags, uCallbackMessage; HICON hIcon; char szTip[128]; DWORD dwState, dwStateMask; } NOTIFYICONDATAA_;
static BOOL WINAPI Shell_NotifyIconA(DWORD msg, const NOTIFYICONDATAA_ *d)
{
    if (!d || d->cbSize < 40) return FALSE;
    NOTIFYICONDATAW_ w; memset(&w, 0, sizeof w);
    memcpy(&w, d, 40); w.cbSize = sizeof w;
    const int tip = d->cbSize >= 40 + 128 ? 128 : d->cbSize >= 40 + 64 ? 64 : 0;
    if ((d->uFlags & 4) && tip) { char t[129]; memcpy(t, d->szTip, (size_t)tip); t[tip] = 0; a2w(t, w.szTip, 128); }
    if (d->cbSize >= 40 + 128 + 8) { w.dwState = d->dwState; w.dwStateMask = d->dwStateMask; }
    return Shell_NotifyIconW(msg, &w);
}
/* private: the shell program lists the icons (index 0..; FALSE at the end) */
static BOOL WINAPI PortalsTrayEnum(int index, tray_item *out) { return (BOOL)SYS(NtShell, SH_TRAY_ENUM, index, out); }

typedef struct { DWORD cbSize; HWND hWnd; UINT uCallbackMessage, uEdge; RECT rc; LPARAM lParam; } APPBARDATA_;
static UINT_PTR WINAPI SHAppBarMessage(DWORD msg, APPBARDATA_ *d)
{
    if (!d) return 0;
    appbar_data a = { d->hWnd, d->uCallbackMessage, d->uEdge, d->rc, d->lParam };
    UINT_PTR r = (UINT_PTR)SYS(NtShell, SH_APPBAR, msg, &a);
    if (msg == 2 || msg == 3 || msg == 5) { d->rc = a.rc; d->uEdge = a.edge; }
    deliver_sent();
    return r;
}
static const export_t shellapi_shell32[] = {
    E(PortalsTrayEnum), E(SHAppBarMessage), E(Shell_NotifyIconW), E(Shell_NotifyIconA),
    { "Shell_NotifyIcon", (void *)Shell_NotifyIconA },
    { NULL, NULL }
};
USER_DLL(shell32_shellapi, "shell32.dll", shellapi_shell32);

/* ---- dwmapi ---------------------------------------------------------------------- */
typedef LONG HRESULT_;
static HRESULT_ WINAPI DwmSetWindowAttribute(HWND h, DWORD attr, const void *pv, DWORD cb)
{
    if (!pv || cb < 4) return (HRESULT_)0x80070057;
    u32 v = *(const u32 *)pv;
    if (attr == DWMWA_BORDER_COLOR) v = cref2px(v);
    if (attr == DWMWA_WINDOW_CORNER_PREFERENCE || attr == DWMWA_BORDER_COLOR)
        return SYS(NtShell, SH_DWM, h, attr, v) ? 0 : (HRESULT_)0x80070006;
    return 0;                                          /* dark mode, backdrop...: accepted, nothing to do */
}
static HRESULT_ WINAPI DwmGetWindowAttribute(HWND h, DWORD attr, void *pv, DWORD cb)
{
    if (attr == 9 && pv && cb >= sizeof(RECT)) { SYS(NtGetRect, h, 1, pv); return 0; }     /* DWMWA_EXTENDED_FRAME_BOUNDS */
    if (pv && cb >= 4) { memset(pv, 0, cb); return 0; }
    return (HRESULT_)0x80070057;
}
static HRESULT_ WINAPI DwmIsCompositionEnabled(BOOL *on) { if (on) *on = TRUE; return 0; }
static HRESULT_ WINAPI DwmExtendFrameIntoClientArea(HWND h, const void *margins) { (void)h; (void)margins; return 0; }
static HRESULT_ WINAPI DwmFlush(void) { return 0; }
/* What is behind is not blurred, but the other half of the promise holds: the alpha of the client area's pixels counts from now on. */
static HRESULT_ WINAPI DwmEnableBlurBehindWindow(HWND h, const void *bb)
{
    const DWORD *b = bb;                                    /* dwFlags, fEnable, hRgnBlur, fTransitionOnMaximized */
    if (!b) return (HRESULT_)0x80070057;
    if (!IsWindow(h)) return (HRESULT_)0x80070006;
    if (b[0] & 1) SYS(NtShell, SH_DWM, KA(h), 0xFFFF0001u, KA((b[1] != 0)));
    return 0;
}
static HRESULT_ WINAPI DwmGetColorizationColor(DWORD *c, BOOL *opaque) { if (!c || !opaque) return (HRESULT_)0x80070057; *c = 0xFF000000u | ((DWORD)SYS(NtShell, SH_THEME, 0, 0) & 0xFFFFFF); *opaque = TRUE; return 0; }
static BOOL WINAPI DwmDefWindowProc(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *r) { (void)h; (void)m; (void)w; (void)l; (void)r; return FALSE; }
static const export_t dwmapi_exports[] = {
    E(DwmEnableBlurBehindWindow), E(DwmGetColorizationColor), E(DwmDefWindowProc), E(DwmExtendFrameIntoClientArea), E(DwmFlush), E(DwmGetWindowAttribute), E(DwmIsCompositionEnabled),
    E(DwmSetWindowAttribute), { NULL, NULL }
};
USER_DLL(dwmapi, "dwmapi.dll", dwmapi_exports);

int spi_set_work_area(const void *rc) { return (int)SYS(NtShell, SH_WORKAREA, rc); }

/* private (user32): what closing the lid does (0 nothing, 1 display off; -1 asks), for Settings > Power and the shell */
static int WINAPI PortalsLidAction(int action) { return (int)SYS(NtShell, SH_LID, KA((s64)action)); }
/* private (user32): the user's accent colour (0x00RRGGBB) and dark mode for what win32k and user32 draw themselves
 * (menu bars, popup menus, focus marks); the shell program sets it from HKCU\Software\Portals\Theme. */
static DWORD WINAPI PortalsSetTheme(DWORD accent, int dark) { return (DWORD)SYS(NtShell, SH_THEME, 1, KA(((accent & 0xFFFFFF) | (dark ? 1u << 24 : 0)))); }
static DWORD WINAPI PortalsGetTheme(void) { return (DWORD)SYS(NtShell, SH_THEME, 0, 0); }
static const export_t shellapi_user32b[] = { { "PortalsLidAction", (void *)PortalsLidAction }, { "PortalsSetTheme", (void *)PortalsSetTheme },
                                             { "PortalsGetTheme", (void *)PortalsGetTheme }, { NULL, NULL } };
USER_DLL(user32_shellapi2, "user32.dll", shellapi_user32b);
