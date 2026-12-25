/*
 * user32.c - the user-mode half of user32.dll (inside portals.dll).
 *
 * The kernel half (../kernel/win32k.c) owns windows, classes, queues and the
 * screen; this half runs in the program's threads and does what must happen
 * in user mode: calling window procedures (with ANSI/Unicode conversion),
 * the message loop, DefWindowProc, the messages around creating and
 * destroying a window, dialog keyboard handling, wsprintf and the small
 * RECT helpers. Built-in controls and MessageBox are in controls.c.
 *
 * "Sent" messages the kernel queues for this thread (WM_SIZE while the
 * user drags a border, WM_ACTIVATE, WM_SETFOCUS...) are delivered by
 * GetMessage/PeekMessage before anything else, and by deliver_sent() right
 * after calls that cause them (ShowWindow, SetFocus, SetWindowPos...), so
 * the program sees them in the order Windows sends them.
 */
#include "u.h"

GUI_SYSCALL(NtRegisterClass, 0x1000);
GUI_SYSCALL(NtUnregisterClass, 0x1001);
GUI_SYSCALL(NtGetClassInfo, 0x1002);
GUI_SYSCALL(NtCreateWindow, 0x1003);
GUI_SYSCALL(NtDestroyWindow, 0x1004);
GUI_SYSCALL(NtWndInfo, 0x1005);
GUI_SYSCALL(NtShowWindow, 0x1006);
GUI_SYSCALL(NtSetWindowPos, 0x1007);
GUI_SYSCALL(NtGetRect, 0x1008);
GUI_SYSCALL(NtMapPoints, 0x1009);
GUI_SYSCALL(NtFocus, 0x100A);
GUI_SYSCALL(NtQuery, 0x100B);
GUI_SYSCALL(NtGetLong, 0x100C);
GUI_SYSCALL(NtSetLong, 0x100D);
GUI_SYSCALL(NtClassLong, 0x100E);
GUI_SYSCALL(NtText, 0x100F);
GUI_SYSCALL(NtInvalidate, 0x1010);
GUI_SYSCALL(NtBeginPaint, 0x1011);
GUI_SYSCALL(NtEndPaint, 0x1012);
GUI_SYSCALL(NtGetMessage, 0x1013);
GUI_SYSCALL(NtPostMessage, 0x1014);
GUI_SYSCALL(NtTranslate, 0x1015);
GUI_SYSCALL(NtTimer, 0x1016);
GUI_SYSCALL(NtKeyState, 0x1017);
GUI_SYSCALL(NtCursor, 0x1018);
GUI_SYSCALL(NtCaret, 0x1019);
GUI_SYSCALL(NtMetrics, 0x101A);
GUI_SYSCALL(NtProp, 0x101B);
GUI_SYSCALL(NtFindWindow, 0x101C);
GUI_SYSCALL(NtListWindows, 0x101D);
GUI_SYSCALL(NtSetMinTrack, 0x101E);
GUI_SYSCALL(NtMsgInfo, 0x101F);
GUI_SYSCALL(NtHitTest, 0x1020);
GUI_SYSCALL(NtLog, 0x1021);
GUI_SYSCALL(NtMenuBar, 0x1022);
GUI_SYSCALL(NtScrollBar, 0x1023);
/* the numbers above must match enum NR_* in ../shared/w32.h */
_Static_assert(NR_MenuBar == 0x1022 && NR_ScrollBar == 0x1023, "user32 system call numbers");

/* ==== helpers ============================================================ */
int wlen(const wchar *s) { int n = 0; if (s) while (s[n]) n++; return n; }
void wcpy(wchar *d, const wchar *s, int n)
{
    int i = 0;
    if (n <= 0) return;
    if (s) for (; s[i] && i < n - 1; i++) d[i] = s[i];
    d[i] = 0;
}
static wchar wlow(wchar c) { return (c >= 'A' && c <= 'Z') ? (wchar)(c + 32) : c; }
int wicmp(const wchar *a, const wchar *b)
{
    for (;; a++, b++) {
        wchar x = wlow(*a), y = wlow(*b);
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
void a2w(const char *s, wchar *d, int n)
{
    if (n <= 0) return;
    if (!s) { d[0] = 0; return; }
    size_t k = utf8_to_utf16(s, strlen(s), d, (size_t)n - 1);
    d[k] = 0;
}
void w2a(const wchar *s, char *d, int n)
{
    if (n <= 0) return;
    if (!s) { d[0] = 0; return; }
    size_t k = utf16_to_utf8(s, (size_t)wlen(s), d, (size_t)n - 1);
    d[k] = 0;
}
wchar *a2w_dup(const char *s)
{
    if (!s) return NULL;
    int n = (int)strlen(s) + 1;
    wchar *d = proc_alloc((size_t)n * 2);
    if (d) a2w(s, d, n);
    return d;
}
char *w2a_dup(const wchar *s)
{
    if (!s) return NULL;
    int n = wlen(s) * 3 + 1;
    char *d = proc_alloc((size_t)n);
    if (d) w2a(s, d, n);
    return d;
}
void gui_log(const char *fmt, ...)
{
    char b[256];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    SYS(NtLog, b);
}
static u32 my_tid(void) { return current_tid_u(); }

static int winfo(HWND h, wnd_info *i) { return h && (int)SYS(NtWndInfo, h, i); }

/* ==== calling window procedures ========================================== */
typedef struct { void *lpCreateParams; HINSTANCE hInstance; HMENU hMenu; HWND hwndParent;
                 int cy, cx, y, x; LONG style; const char *lpszName, *lpszClass; DWORD dwExStyle; } CREATESTRUCTA_;
#define EM_REPLACESEL 0x00C2

static LRESULT call_proc(WNDPROC proc, int unicode, HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!proc) return 0;
    if (unicode) return proc(h, msg, wp, lp);
    /* an ANSI window procedure: convert the strings that travel with messages */
    switch (msg) {
    case WM_SETTEXT: case EM_REPLACESEL: {
        char *a = w2a_dup((const wchar *)lp);
        LRESULT r = proc(h, msg, wp, (LPARAM)a);
        proc_free(a);
        return r;
    }
    case WM_GETTEXT: {
        int n = (int)wp;
        if (n <= 0) return 0;
        char *a = proc_alloc((size_t)n * 3 + 1);
        if (!a) return 0;
        a[0] = 0;
        proc(h, msg, (WPARAM)n * 3, (LPARAM)a);
        a2w(a, (wchar *)lp, n);
        proc_free(a);
        return wlen((wchar *)lp);
    }
    case WM_NCCREATE: case WM_CREATE: {
        const CREATESTRUCTW *cw = (const CREATESTRUCTW *)lp;
        CREATESTRUCTA_ ca;
        memcpy(&ca, cw, sizeof ca);
        char name[256], cls[64];
        w2a(IS_INTRES(cw->lpszName) ? NULL : cw->lpszName, name, sizeof name);
        w2a(IS_INTRES(cw->lpszClass) ? NULL : cw->lpszClass, cls, sizeof cls);
        ca.lpszName = IS_INTRES(cw->lpszName) ? cw->lpszName : name;
        ca.lpszClass = IS_INTRES(cw->lpszClass) ? cw->lpszClass : cls;
        return proc(h, msg, wp, (LPARAM)&ca);
    }
    }
    return proc(h, msg, wp, lp);
}

/* SendMessage: our own thread's windows are called directly; another
 * thread's get the message queued (delivered by its message loop; the
 * result is not waited for yet - see README.md). */
LRESULT send_msg(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    wnd_info i;
    if (!winfo(h, &i)) return 0;
    if (i.tid != my_tid()) { if (SYS(NtPostMessage, h, msg, wp, lp, 3) == 2) TEB_LAST_ERROR(teb()) = 5; return 0; }   /* 2: blocked by UIPI */
    if (msg == WM_PORTALS_DRAG) return clip_portals_drag(h, wp, lp);     /* drag and drop from another process (clipbrd.c) */
    return call_proc(i.proc, i.unicode, h, msg, wp, lp);
}

static int sent_depth;
/* A message the kernel (or another thread) sent. Changes of place, size and visibility come as WM_MOVE, WM_SIZE and
 * WM_SHOWWINDOW; Windows announces them with WM_WINDOWPOSCHANGED as well, and some programs only look at that one. */
typedef struct { HWND hwnd, after; int x, y, cx, cy; UINT flags; } WINDOWPOS_;
static void pos_changed(HWND h, UINT what)
{
    RECT r;
    WINDOWPOS_ p = { h, NULL, 0, 0, 0, 0, what | 0x0014 };                   /* SWP_NOZORDER | SWP_NOACTIVATE */
    if (!SYS(NtGetRect, h, 1, &r)) return;
    HWND par = (HWND)SYS(NtQuery, Q_GETPARENT, h);
    if (par && ((LONG)SYS(NtGetLong, h, (u64)(s64)-16, 4) & WS_CHILD)) SYS(NtMapPoints, 0, par, &r, 2);
    p.x = r.left; p.y = r.top; p.cx = r.right - r.left; p.cy = r.bottom - r.top;
    send_msg(h, 0x0047, 0, (LPARAM)&p);
}
static void deliver(const MSG *m)
{
    /* (not for hidden windows: the first WM_SIZE and WM_MOVE of a new window come without it) */
    int seen = (m->message == WM_SIZE || m->message == WM_MOVE) && ((LONG)SYS(NtGetLong, m->hwnd, (u64)(s64)-16, 4) & WS_VISIBLE);
    if (!seen) { }
    else if (m->message == WM_SIZE) pos_changed(m->hwnd, 0x0002);                 /* SWP_NOMOVE */
    else if (m->message == WM_MOVE) pos_changed(m->hwnd, 0x0001);            /* SWP_NOSIZE */
    send_msg(m->hwnd, m->message, m->wParam, m->lParam);
    if (m->message == WM_SHOWWINDOW) pos_changed(m->hwnd, 0x0003 | (m->wParam ? 0x0040 : 0x0080));      /* SWP_SHOWWINDOW, SWP_HIDEWINDOW */
}
void deliver_sent(void)
{
    if (sent_depth > 32) return;
    sent_depth++;
    MSG m;
    while (SYS(NtGetMessage, &m, 0, 0, 0, GMF_SENT_ONLY | GMF_REMOVE, 0) == GM_SENT) deliver(&m);
    sent_depth--;
}

/* ==== window classes ===================================================== */
static ATOM_ WINAPI RegisterClassExW(const WNDCLASSEX_ *wc) { menu_class_registered(wc, 1); return (ATOM_)SYS(NtRegisterClass, wc, 1); }
static ATOM_ WINAPI RegisterClassExA(const WNDCLASSEX_ *wc) { menu_class_registered(wc, 0); return (ATOM_)SYS(NtRegisterClass, wc, 0); }
typedef struct { UINT style; WNDPROC lpfnWndProc; int cbClsExtra, cbWndExtra; HINSTANCE hInstance;
                 HICON hIcon; HCURSOR hCursor; HBRUSH hbrBackground; const void *lpszMenuName, *lpszClassName; } WNDCLASS_;
static ATOM_ reg_plain(const WNDCLASS_ *c, int u)
{
    if (!c) return 0;
    WNDCLASSEX_ wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc; wc.style = c->style; wc.lpfnWndProc = c->lpfnWndProc; wc.cbClsExtra = c->cbClsExtra;
    wc.cbWndExtra = c->cbWndExtra; wc.hInstance = c->hInstance; wc.hIcon = c->hIcon; wc.hCursor = c->hCursor;
    wc.hbrBackground = c->hbrBackground; wc.lpszMenuName = c->lpszMenuName; wc.lpszClassName = c->lpszClassName;
    menu_class_registered(&wc, u);
    return (ATOM_)SYS(NtRegisterClass, &wc, u);
}
static ATOM_ WINAPI RegisterClassW(const WNDCLASS_ *c) { return reg_plain(c, 1); }
static ATOM_ WINAPI RegisterClassA(const WNDCLASS_ *c) { return reg_plain(c, 0); }
static BOOL WINAPI UnregisterClassW(const wchar *name, HINSTANCE i) { (void)i; return (BOOL)SYS(NtUnregisterClass, name); }
static BOOL WINAPI UnregisterClassA(const char *name, HINSTANCE i)
{
    (void)i;
    wchar n[64];
    if (IS_INTRES(name)) return FALSE;
    a2w(name, n, 64);
    return (BOOL)SYS(NtUnregisterClass, n);
}
static BOOL WINAPI GetClassInfoExW(HINSTANCE i, const wchar *name, WNDCLASSEX_ *out)
{
    (void)i;
    if (!out) return FALSE;
    if (!SYS(NtGetClassInfo, name, out)) return FALSE;
    out->lpszClassName = name;
    return TRUE;
}
static BOOL WINAPI GetClassInfoExA(HINSTANCE i, const char *name, WNDCLASSEX_ *out)
{
    (void)i;
    wchar n[64];
    if (IS_INTRES(name) || !out) return FALSE;
    a2w(name, n, 64);
    if (!SYS(NtGetClassInfo, n, out)) return FALSE;
    out->lpszClassName = name;
    return TRUE;
}
static BOOL WINAPI GetClassInfoW(HINSTANCE i, const wchar *name, WNDCLASS_ *out)
{
    WNDCLASSEX_ x;
    if (!out || !GetClassInfoExW(i, name, &x)) return FALSE;
    memcpy(out, &x.style, sizeof *out);
    return TRUE;
}
static int WINAPI GetClassNameW(HWND h, wchar *buf, int n)
{
    wchar tmp[64];
    if (!buf || n <= 0) return 0;
    SYS(NtClassLong, h, -0x100, 0, tmp);
    if (!IsWindow(h)) return 0;
    wcpy(buf, tmp, n);
    return wlen(buf);
}
static int WINAPI GetClassNameA(HWND h, char *buf, int n)
{
    wchar tmp[64];
    if (!buf || n <= 0 || !GetClassNameW(h, tmp, 64)) return 0;
    w2a(tmp, buf, n);
    return (int)strlen(buf);
}
static ULONG_PTR WINAPI GetClassLongPtrW(HWND h, int i) { return SYS(NtClassLong, h, i, 0, 0); }
static ULONG_PTR WINAPI SetClassLongPtrW(HWND h, int i, LONG_PTR v) { return SYS(NtClassLong, h, i, 1, v); }

/* ==== creating and destroying windows ==================================== */
HWND WINAPI CreateWindowExW(DWORD ex, const wchar *cls, const wchar *title, DWORD style, int x, int y, int cx, int cy,
                            HWND parent, HMENU menu, HINSTANCE inst, void *param)
{
    ctl_register_classes();
    cw_args a = { ex, cls, title ? title : (const wchar *)L"", style, x, y, cx, cy, parent, menu, inst, param };
    HWND h = (HWND)SYS(NtCreateWindow, &a);
    if (!h) return NULL;
    wnd_info i;
    if (!winfo(h, &i)) return NULL;
    if (!(style & WS_CHILD)) menu_window_created(h, menu, cls);     /* hMenu or the class menu (menu.c) */
    if (!(style & WS_CHILD)) {
        MINMAXINFO mmi;
        memset(&mmi, 0, sizeof mmi);
        mmi.ptMinTrackSize.x = 140; mmi.ptMinTrackSize.y = CAPTION_H + 8;
        mmi.ptMaxTrackSize.x = 4096; mmi.ptMaxTrackSize.y = 4096;
        send_msg(h, WM_GETMINMAXINFO, 0, (LPARAM)&mmi);
        SYS(NtSetMinTrack, h, mmi.ptMinTrackSize.x, mmi.ptMinTrackSize.y);
    }
    CREATESTRUCTW cs;
    cs.lpCreateParams = param; cs.hInstance = inst; cs.hMenu = menu; cs.hwndParent = parent;
    cs.cx = i.cx; cs.cy = i.cy; cs.x = x; cs.y = y; cs.style = (LONG)style; cs.lpszName = title; cs.lpszClass = cls; cs.dwExStyle = ex;
    if (!send_msg(h, WM_NCCREATE, 0, (LPARAM)&cs)) { SYS(NtDestroyWindow, h); return NULL; }
    if (!IsWindow(h)) return NULL;
    if (send_msg(h, WM_CREATE, 0, (LPARAM)&cs) == -1) { DestroyWindow(h); return NULL; }
    if (!IsWindow(h) || !winfo(h, &i)) return NULL;
    send_msg(h, WM_SIZE, SIZE_RESTORED, ((LPARAM)(u16)i.client_cy << 16) | (u16)i.client_cx);
    RECT wr;
    SYS(NtGetRect, h, 1, &wr);
    POINT p = { 0, 0 };
    if (style & WS_CHILD) { SYS(NtMapPoints, h, parent, &p, 1); }
    else SYS(NtMapPoints, h, 0, &p, 1);
    send_msg(h, WM_MOVE, 0, ((LPARAM)(u16)p.y << 16) | (u16)p.x);
    if (style & WS_MAXIMIZE) ShowWindow(h, SW_SHOWMAXIMIZED);
    else if (style & WS_MINIMIZE) ShowWindow(h, SW_SHOWMINIMIZED);
    else if (style & WS_VISIBLE) ShowWindow(h, SW_SHOW);
    return h;
}

static HWND WINAPI CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD style, int x, int y, int cx, int cy,
                                   HWND parent, HMENU menu, HINSTANCE inst, void *param)
{
    wchar wc[64];
    const wchar *c = (const wchar *)cls;
    if (!IS_INTRES(cls)) { a2w(cls, wc, 64); c = wc; }
    wchar *wt = a2w_dup(title);
    HWND h = CreateWindowExW(ex, c, wt, style, x, y, cx, cy, parent, menu, inst, param);
    proc_free(wt);
    return h;
}

static void send_destroy(HWND h)
{
    send_msg(h, WM_DESTROY, 0, 0);
    HWND kids[256];
    int n = (int)SYS(NtListWindows, h, kids, 256);
    for (int i = 0; i < n; i++) if (IsWindow(kids[i])) send_destroy(kids[i]);
}
static void send_ncdestroy(HWND h)
{
    HWND kids[256];
    int n = (int)SYS(NtListWindows, h, kids, 256);
    for (int i = 0; i < n; i++) if (IsWindow(kids[i])) send_ncdestroy(kids[i]);
    send_msg(h, WM_NCDESTROY, 0, 0);
    ctl_forget(h);
}

BOOL WINAPI DestroyWindow(HWND h)
{
    wnd_info i;
    if (!winfo(h, &i)) return FALSE;
    if (i.tid != my_tid()) return (BOOL)SYS(NtDestroyWindow, h);     /* not ours: no messages */
    if (!i.parent) {                                                 /* windows it owns go first */
        HWND tops[256];
        int n = (int)SYS(NtListWindows, 0, tops, 256);
        for (int k = 0; k < n; k++) {
            wnd_info o;
            if (tops[k] != h && winfo(tops[k], &o) && o.owner == h) DestroyWindow(tops[k]);
        }
    }
    HWND f = GetFocus();
    if (f && (f == h || SYS(NtQuery, Q_ISCHILD, h, f))) { SYS(NtFocus, FOC_SETFOCUS, 0); deliver_sent(); }
    clip_window_destroying(h);                                       /* WM_RENDERALLFORMATS (clipbrd.c) */
    send_destroy(h);
    if (!IsWindow(h)) return TRUE;
    send_ncdestroy(h);
    if (!i.parent) menu_window_destroyed(h);
    SYS(NtDestroyWindow, h);
    deliver_sent();
    return TRUE;
}

/* ==== showing, moving, sizing ============================================ */
BOOL WINAPI ShowWindow(HWND h, int cmd)
{
    BOOL r = (BOOL)SYS(NtShowWindow, h, cmd);
    deliver_sent();
    return r;
}
static BOOL WINAPI ShowWindowAsync(HWND h, int cmd) { return ShowWindow(h, cmd); }
static BOOL WINAPI SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    BOOL r = (BOOL)SYS(NtSetWindowPos, h, after, (u64)(u32)x | (u64)(u32)y << 32, (u64)(u32)cx | (u64)(u32)cy << 32, flags);
    deliver_sent();
    return r;
}
static BOOL WINAPI MoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint)
{
    (void)repaint;
    return SetWindowPos(h, NULL, x, y, cx, cy, 4 | 0x10);      /* SWP_NOZORDER | SWP_NOACTIVATE */
}
static BOOL WINAPI BringWindowToTop(HWND h) { BOOL r = (BOOL)SYS(NtFocus, FOC_BRINGTOTOP, h); deliver_sent(); return r; }
static BOOL WINAPI CloseWindow(HWND h) { return ShowWindow(h, SW_MINIMIZE); }
static BOOL WINAPI OpenIcon(HWND h) { return ShowWindow(h, SW_RESTORE); }

/* ==== focus and activation =============================================== */
HWND WINAPI SetFocus(HWND h) { HWND r = (HWND)SYS(NtFocus, FOC_SETFOCUS, h); deliver_sent(); return r; }
HWND WINAPI GetFocus(void) { return (HWND)SYS(NtFocus, FOC_GETFOCUS, 0); }
static HWND WINAPI GetActiveWindow(void) { return (HWND)SYS(NtFocus, FOC_GETACTIVE, 0); }
static HWND WINAPI GetForegroundWindow(void) { return (HWND)SYS(NtFocus, FOC_GETACTIVE, 0); }
static HWND WINAPI SetActiveWindow(HWND h) { HWND r = (HWND)SYS(NtFocus, FOC_SETACTIVE, h); deliver_sent(); return r; }
static BOOL WINAPI SetForegroundWindow(HWND h) { BOOL r = (BOOL)SYS(NtFocus, FOC_FOREGROUND, h); deliver_sent(); return r; }
HWND WINAPI SetCapture(HWND h) { return (HWND)SYS(NtFocus, FOC_SETCAPTURE, h); }
BOOL WINAPI ReleaseCapture(void) { SYS(NtFocus, FOC_RELEASECAPTURE, 0); deliver_sent(); return TRUE; }
static HWND WINAPI GetCapture(void) { return (HWND)SYS(NtFocus, FOC_GETCAPTURE, 0); }
BOOL WINAPI EnableWindow(HWND h, BOOL en) { BOOL r = (BOOL)SYS(NtQuery, Q_ENABLE, h, en != 0); deliver_sent(); return r; }

/* ==== queries ============================================================= */
BOOL WINAPI IsWindow(HWND h) { return h && (BOOL)SYS(NtQuery, Q_ISWINDOW, h); }
static BOOL WINAPI IsWindowVisible(HWND h) { return (BOOL)SYS(NtQuery, Q_ISVISIBLE, h); }
static BOOL WINAPI IsWindowEnabled(HWND h) { return (BOOL)SYS(NtQuery, Q_ISENABLED, h); }
static BOOL WINAPI IsIconic(HWND h) { return (BOOL)SYS(NtQuery, Q_ISICONIC, h); }
static BOOL WINAPI IsZoomed(HWND h) { return (BOOL)SYS(NtQuery, Q_ISZOOMED, h); }
static BOOL WINAPI IsChild(HWND p, HWND c) { return (BOOL)SYS(NtQuery, Q_ISCHILD, p, c); }
HWND WINAPI GetParent(HWND h) { return (HWND)SYS(NtQuery, Q_GETPARENT, h); }
static HWND WINAPI GetAncestor(HWND h, UINT flags) { return flags == 1 ? GetParent(h) : (HWND)SYS(NtQuery, Q_GETANCESTOR, h); }
static HWND WINAPI GetWindow(HWND h, UINT cmd) { return (HWND)SYS(NtQuery, Q_GETWINDOW, h, cmd); }
static HWND WINAPI GetTopWindow(HWND h) { if (h) return GetWindow(h, 5); HWND t[1]; return SYS(NtListWindows, 0, t, 1) ? t[0] : NULL; }
static HWND WINAPI GetDesktopWindow(void) { return (HWND)SYS(NtQuery, Q_DESKTOP, 0); }
static HWND WINAPI GetDlgItem(HWND h, int id) { return (HWND)SYS(NtQuery, Q_GETDLGITEM, h, (u64)(u32)id); }
static int WINAPI GetDlgCtrlID(HWND h) { return (int)SYS(NtQuery, Q_GETDLGCTRLID, h); }
static HWND WINAPI WindowFromPoint(POINT p) { return (HWND)SYS(NtQuery, Q_FROMPOINT, 0, (u64)(u32)p.x | (u64)(u32)p.y << 32); }
static HWND WINAPI ChildWindowFromPoint(HWND h, POINT p)
{
    POINT s = p;
    SYS(NtMapPoints, h, 0, &s, 1);
    HWND w = WindowFromPoint(s);
    return (w == h || IsChild(h, w)) ? w : NULL;
}
static HWND WINAPI FindWindowW(const wchar *cls, const wchar *title) { return (HWND)SYS(NtFindWindow, IS_INTRES(cls) ? NULL : cls, title); }
static HWND WINAPI FindWindowA(const char *cls, const char *title)
{
    wchar c[64], t[256];
    if (cls && !IS_INTRES(cls)) a2w(cls, c, 64);
    if (title) a2w(title, t, 256);
    return FindWindowW(cls && !IS_INTRES(cls) ? c : NULL, title ? t : NULL);
}
typedef BOOL (WINAPI *WNDENUMPROC)(HWND, LPARAM);
static BOOL enum_children(HWND h, WNDENUMPROC fn, LPARAM lp)
{
    HWND kids[256];
    int n = (int)SYS(NtListWindows, h, kids, 256);
    for (int i = 0; i < n; i++) {
        if (!IsWindow(kids[i])) continue;
        if (!fn(kids[i], lp)) return FALSE;
        if (!enum_children(kids[i], fn, lp)) return FALSE;
    }
    return TRUE;
}
static BOOL WINAPI EnumChildWindows(HWND h, WNDENUMPROC fn, LPARAM lp) { if (!fn) return FALSE; enum_children(h, fn, lp); return TRUE; }
static BOOL WINAPI EnumWindows(WNDENUMPROC fn, LPARAM lp)
{
    HWND t[256];
    int n = (int)SYS(NtListWindows, 0, t, 256);
    for (int i = 0; i < n; i++) if (IsWindow(t[i]) && !fn(t[i], lp)) return FALSE;
    return TRUE;
}
static BOOL WINAPI EnumThreadWindows(DWORD tid, WNDENUMPROC fn, LPARAM lp)
{
    HWND t[256];
    int n = (int)SYS(NtListWindows, 0, t, 256);
    for (int i = 0; i < n; i++) { wnd_info w; if (winfo(t[i], &w) && w.tid == tid && !fn(t[i], lp)) return FALSE; }
    return TRUE;
}
static DWORD WINAPI GetWindowThreadProcessId(HWND h, DWORD *pid)
{
    wnd_info i;
    if (!winfo(h, &i)) return 0;
    if (pid) *pid = i.pid;
    return i.tid;
}

/* ==== geometry =========================================================== */
BOOL WINAPI GetClientRect(HWND h, RECT *r) { return r && (BOOL)SYS(NtGetRect, h, 0, r); }
static BOOL WINAPI GetWindowRect(HWND h, RECT *r) { return r && (BOOL)SYS(NtGetRect, h, 1, r); }
static BOOL WINAPI ClientToScreen(HWND h, POINT *p) { return p && SYS(NtMapPoints, h, 0, p, 1) != 0; }
static BOOL WINAPI ScreenToClient(HWND h, POINT *p) { return p && SYS(NtMapPoints, 0, h, p, 1) != 0; }
static int WINAPI MapWindowPoints(HWND from, HWND to, POINT *pts, UINT n)
{
    u64 r = SYS(NtMapPoints, from, to, pts, n);
    return (int)(((r >> 32) & 0xFFFF) << 16 | (r & 0xFFFF));
}

void nc_metrics(UINT style, UINT exstyle, int child, int *l, int *t, int *r, int *b)
{
    int e = (exstyle & WS_EX_CLIENTEDGE) ? 2 : 0;
    if (child) { int bw = ((style & WS_BORDER) || e) ? 1 : 0; *l = *r = *t = *b = bw; }
    else {
        if ((style & WS_CAPTION) == WS_CAPTION) { *l = *r = *b = 1; *t = CAPTION_H; }
        else if (style & (WS_BORDER | WS_THICKFRAME | WS_DLGFRAME)) { *l = *r = *t = *b = 1; }
        else { *l = *r = *t = *b = 0; }
        *l += e; *r += e; *t += e; *b += e;
    }
    if (style & WS_VSCROLL) *r += SB_SIZE;           /* standard scroll bars (as kernel/wm.c) */
    if (style & WS_HSCROLL) *b += SB_SIZE;
}

static BOOL WINAPI AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex)
{
    int l, t, rr, b;
    if (!r) return FALSE;
    if (!(style & (WS_CHILD | WS_POPUP))) style |= WS_CAPTION;
    nc_metrics(style, ex, (style & WS_CHILD) != 0, &l, &t, &rr, &b);
    if (menu && (style & WS_CAPTION) == WS_CAPTION) t += MENUBAR_H;
    r->left -= l; r->top -= t; r->right += rr; r->bottom += b;
    return TRUE;
}
static BOOL WINAPI AdjustWindowRect(RECT *r, DWORD style, BOOL menu) { return AdjustWindowRectEx(r, style, menu, 0); }
static BOOL WINAPI AdjustWindowRectExForDpi(RECT *r, DWORD style, BOOL menu, DWORD ex, UINT dpi) { (void)dpi; return AdjustWindowRectEx(r, style, menu, ex); }
int WINAPI GetSystemMetrics(int i) { return (int)SYS(NtMetrics, 0, i); }
static int WINAPI GetSystemMetricsForDpi(int i, UINT dpi) { (void)dpi; return GetSystemMetrics(i); }
static BOOL WINAPI SystemParametersInfoW(UINT action, UINT p1, void *pv, UINT ini)
{
    (void)p1; (void)ini;
    if (action == 0x30 && pv) return (BOOL)SYS(NtMetrics, 1, 0, pv);           /* SPI_GETWORKAREA */
    if (action == 0x2F) { BOOL r = (BOOL)spi_set_work_area(pv); deliver_sent(); return r; }   /* SPI_SETWORKAREA (the shell; shellapi.c) */
    if (action == 0x68 && pv) { *(UINT *)pv = 3; return TRUE; }                  /* SPI_GETWHEELSCROLLLINES */
    if (action == 0x29 && pv) { memset((u8 *)pv + 4, 0, 4); return FALSE; }     /* SPI_GETNONCLIENTMETRICS: not yet */
    return FALSE;
}

/* RECT helpers */
static BOOL WINAPI SetRect(RECT *r, int l, int t, int rr, int b) { if (!r) return FALSE; r->left = l; r->top = t; r->right = rr; r->bottom = b; return TRUE; }
static BOOL WINAPI SetRectEmpty(RECT *r) { if (!r) return FALSE; memset(r, 0, sizeof *r); return TRUE; }
static BOOL WINAPI CopyRect(RECT *d, const RECT *s) { if (!d || !s) return FALSE; *d = *s; return TRUE; }
static BOOL WINAPI InflateRect(RECT *r, int dx, int dy) { if (!r) return FALSE; r->left -= dx; r->top -= dy; r->right += dx; r->bottom += dy; return TRUE; }
static BOOL WINAPI OffsetRect(RECT *r, int dx, int dy) { if (!r) return FALSE; r->left += dx; r->top += dy; r->right += dx; r->bottom += dy; return TRUE; }
static BOOL WINAPI IsRectEmpty(const RECT *r) { return !r || r->right <= r->left || r->bottom <= r->top; }
static BOOL WINAPI PtInRect(const RECT *r, POINT p) { return r && p.x >= r->left && p.x < r->right && p.y >= r->top && p.y < r->bottom; }
static BOOL WINAPI EqualRect(const RECT *a, const RECT *b) { return a && b && !memcmp(a, b, sizeof *a); }
static BOOL WINAPI IntersectRect(RECT *d, const RECT *a, const RECT *b)
{
    RECT r = { a->left > b->left ? a->left : b->left, a->top > b->top ? a->top : b->top,
               a->right < b->right ? a->right : b->right, a->bottom < b->bottom ? a->bottom : b->bottom };
    if (r.right <= r.left || r.bottom <= r.top) { memset(d, 0, sizeof *d); return FALSE; }
    *d = r;
    return TRUE;
}
static BOOL WINAPI UnionRect(RECT *d, const RECT *a, const RECT *b)
{
    if (IsRectEmpty(a)) { *d = *b; return !IsRectEmpty(d); }
    if (IsRectEmpty(b)) { *d = *a; return TRUE; }
    RECT r = { a->left < b->left ? a->left : b->left, a->top < b->top ? a->top : b->top,
               a->right > b->right ? a->right : b->right, a->bottom > b->bottom ? a->bottom : b->bottom };
    *d = r;
    return TRUE;
}
static BOOL WINAPI SubtractRect(RECT *d, const RECT *a, const RECT *b)
{
    *d = *a;
    if (b->left <= a->left && b->right >= a->right) {
        if (b->top <= a->top && b->bottom > a->top) d->top = b->bottom;
        else if (b->bottom >= a->bottom && b->top < a->bottom) d->bottom = b->top;
    } else if (b->top <= a->top && b->bottom >= a->bottom) {
        if (b->left <= a->left && b->right > a->left) d->left = b->right;
        else if (b->right >= a->right && b->left < a->right) d->right = b->left;
    }
    return !IsRectEmpty(d);
}

/* ==== window data ======================================================== */
static LONG_PTR WINAPI GetWindowLongPtrW(HWND h, int i) { return (LONG_PTR)SYS(NtGetLong, h, (u64)(s64)i, 8); }
static LONG_PTR WINAPI SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { LONG_PTR r = (LONG_PTR)SYS(NtSetLong, h, (u64)(s64)i, v, 8, 1); deliver_sent(); return r; }
static LONG_PTR WINAPI SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { LONG_PTR r = (LONG_PTR)SYS(NtSetLong, h, (u64)(s64)i, v, 8, 0); deliver_sent(); return r; }
static LONG WINAPI GetWindowLongW(HWND h, int i) { return (LONG)SYS(NtGetLong, h, (u64)(s64)i, 4); }
static LONG WINAPI SetWindowLongW(HWND h, int i, LONG v) { return (LONG)SYS(NtSetLong, h, (u64)(s64)i, (u64)(s64)v, 4, 1); }
static LONG WINAPI SetWindowLongA(HWND h, int i, LONG v) { return (LONG)SYS(NtSetLong, h, (u64)(s64)i, (u64)(s64)v, 4, 0); }
static WORD WINAPI GetWindowWord(HWND h, int i) { return (WORD)SYS(NtGetLong, h, (u64)(s64)i, 4); }

static BOOL WINAPI SetPropW(HWND h, const wchar *n, HANDLE v) { return (BOOL)SYS(NtProp, 0, h, n, v); }
static HANDLE WINAPI GetPropW(HWND h, const wchar *n) { return (HANDLE)SYS(NtProp, 1, h, n); }
static HANDLE WINAPI RemovePropW(HWND h, const wchar *n) { return (HANDLE)SYS(NtProp, 2, h, n); }
static BOOL WINAPI SetPropA(HWND h, const char *n, HANDLE v) { wchar w[32]; if (IS_INTRES(n)) return FALSE; a2w(n, w, 32); return SetPropW(h, w, v); }
static HANDLE WINAPI GetPropA(HWND h, const char *n) { wchar w[32]; if (IS_INTRES(n)) return NULL; a2w(n, w, 32); return GetPropW(h, w); }
static HANDLE WINAPI RemovePropA(HWND h, const char *n) { wchar w[32]; if (IS_INTRES(n)) return NULL; a2w(n, w, 32); return RemovePropW(h, w); }

/* ==== text =============================================================== */
static BOOL WINAPI SetWindowTextW(HWND h, const wchar *t) { return (BOOL)send_msg(h, WM_SETTEXT, 0, (LPARAM)(t ? t : (const wchar *)L"")); }
static BOOL WINAPI SetWindowTextA(HWND h, const char *t)
{
    wchar *w = a2w_dup(t ? t : "");
    BOOL r = SetWindowTextW(h, w);
    proc_free(w);
    return r;
}
int WINAPI GetWindowTextW(HWND h, wchar *buf, int n)
{
    wnd_info i;
    if (!buf || n <= 0 || !winfo(h, &i)) return 0;
    buf[0] = 0;
    if (i.tid != my_tid()) return (int)SYS(NtText, 0, h, buf, n);
    return (int)send_msg(h, WM_GETTEXT, (WPARAM)n, (LPARAM)buf);
}
static int WINAPI GetWindowTextA(HWND h, char *buf, int n)
{
    if (!buf || n <= 0) return 0;
    wchar *t = proc_alloc(4096 * 2);
    if (!t) return 0;
    GetWindowTextW(h, t, 4096);
    w2a(t, buf, n);
    proc_free(t);
    return (int)strlen(buf);
}
static int WINAPI GetWindowTextLengthW(HWND h)
{
    wnd_info i;
    if (!winfo(h, &i)) return 0;
    if (i.tid != my_tid()) return (int)SYS(NtText, 2, h);
    return (int)send_msg(h, WM_GETTEXTLENGTH, 0, 0);
}

/* ==== painting =========================================================== */
BOOL WINAPI InvalidateRect(HWND h, const RECT *r, BOOL erase) { return (BOOL)SYS(NtInvalidate, 0, h, r, erase != 0); }
static BOOL WINAPI ValidateRect(HWND h, const RECT *r) { return (BOOL)SYS(NtInvalidate, 1, h, r); }
static BOOL WINAPI InvalidateRgn(HWND h, HRGN rgn, BOOL erase) { (void)rgn; return InvalidateRect(h, NULL, erase); }
static BOOL WINAPI ValidateRgn(HWND h, HRGN rgn) { (void)rgn; return ValidateRect(h, NULL); }
static BOOL WINAPI GetUpdateRect(HWND h, RECT *r, BOOL erase) { (void)erase; return (BOOL)SYS(NtInvalidate, 2, h, r); }

HDC WINAPI BeginPaint(HWND h, PAINTSTRUCT *ps)
{
    if (!ps) return NULL;
    HDC dc = (HDC)SYS(NtBeginPaint, h, ps);
    if (dc && ps->fErase) ps->fErase = send_msg(h, WM_ERASEBKGND, (WPARAM)dc, 0) ? FALSE : TRUE;
    return dc;
}
BOOL WINAPI EndPaint(HWND h, const PAINTSTRUCT *ps) { return ps && (BOOL)SYS(NtEndPaint, h, ps); }

static BOOL WINAPI UpdateWindow(HWND h)
{
    if (!IsWindow(h)) return FALSE;
    if (SYS(NtInvalidate, 2, h, NULL) && IsWindowVisible(h)) send_msg(h, WM_PAINT, 0, 0);
    return TRUE;
}
#define RDW_INVALIDATE 1
#define RDW_ERASE 4
#define RDW_ALLCHILDREN 0x80
#define RDW_UPDATENOW 0x100
#define RDW_ERASENOW 0x200
static BOOL WINAPI RedrawWindow(HWND h, const RECT *r, HRGN rgn, UINT flags)
{
    (void)rgn;
    if (!IsWindow(h)) return FALSE;
    if (flags & RDW_INVALIDATE) InvalidateRect(h, r, (flags & RDW_ERASE) != 0);
    if (flags & (RDW_UPDATENOW | RDW_ERASENOW)) {
        UpdateWindow(h);
        if (flags & RDW_ALLCHILDREN) {
            HWND kids[256];
            int n = (int)SYS(NtListWindows, h, kids, 256);
            for (int i = 0; i < n; i++) RedrawWindow(kids[i], NULL, NULL, flags & ~RDW_INVALIDATE);
        }
    }
    return TRUE;
}

/* ==== messages ============================================================ */
BOOL WINAPI GetMessageW(MSG *m, HWND h, UINT lo, UINT hi)
{
    if (!m) return -1;
    proc_flush_stdout();
    for (;;) {
        m->message = WM_QUIT; m->wParam = 0; m->hwnd = NULL;
        u64 r = SYS(NtGetMessage, m, h, lo, hi, GMF_REMOVE | GMF_WAIT, 0);
        if (r == GM_SENT) { deliver(m); continue; }
        if (r == GM_MSG) { clip_fix_message(m); return m->message != WM_QUIT; }
        m->message = WM_QUIT;
        return FALSE;                               /* GM_QUIT (or the thread is being ended) */
    }
}

static BOOL WINAPI PeekMessageW(MSG *m, HWND h, UINT lo, UINT hi, UINT flags)
{
    static u64 last_flush;
    if (!m) return FALSE;
    if (tick_ms() - last_flush > 50) { proc_flush_stdout(); last_flush = tick_ms(); }
    for (;;) {
        u64 r = SYS(NtGetMessage, m, h, lo, hi, (flags & PM_REMOVE) ? GMF_REMOVE : 0, 0);
        if (r == GM_SENT) { deliver(m); continue; }
        if (r == GM_MSG && (flags & PM_REMOVE)) clip_fix_message(m);
        return r != GM_NONE;
    }
}

static BOOL WINAPI WaitMessage(void)
{
    MSG m;
    for (;;) {
        u64 r = SYS(NtGetMessage, &m, 0, 0, 0, GMF_NOWAIT_INPUT, 0);
        if (r == GM_SENT) { deliver(&m); continue; }
        return TRUE;
    }
}

static DWORD WINAPI MsgWaitForMultipleObjectsEx(DWORD n, const HANDLE *hs, DWORD ms, DWORD mask, DWORD flags)
{
    (void)mask;
    u64 end = ms == 0xFFFFFFFF ? 0 : tick_ms() + ms;
    for (;;) {
        if (n && hs) {
            u64 w = sys_wait(n, (const u64 *)hs, (flags & 1) != 0, 0);
            if (w < n || (w >= 0x80 && w < 0x80 + n)) return (DWORD)w;
        }
        MSG m;
        u64 left = end ? (end > tick_ms() ? end - tick_ms() : 0) : 0;
        if (end && !left) {
            if (SYS(NtGetMessage, &m, 0, 0, 0, 0, 0) != GM_NONE) return n;
            return 0x102;                                     /* WAIT_TIMEOUT */
        }
        u64 slice = n ? 10 : left;                            /* with handles: look at both every 10 ms */
        u64 r = SYS(NtGetMessage, &m, 0, 0, 0, GMF_NOWAIT_INPUT, slice ? slice : 0);
        if (r == GM_SENT) { deliver(&m); continue; }
        if (r != GM_NONE) return n;                           /* WAIT_OBJECT_0 + nCount: input */
    }
}
static DWORD WINAPI MsgWaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, DWORD mask)
{
    return MsgWaitForMultipleObjectsEx(n, hs, ms, mask, all ? 1 : 0);
}

BOOL WINAPI TranslateMessage(const MSG *m) { return m && (BOOL)SYS(NtTranslate, m); }

LRESULT WINAPI DispatchMessageW(const MSG *m)
{
    if (!m) return 0;
    if (m->message == WM_TIMER && m->lParam) {
        ((TIMERPROC)m->lParam)(m->hwnd, WM_TIMER, m->wParam, m->time);
        return 0;
    }
    if (!m->hwnd) return 0;
    return send_msg(m->hwnd, m->message, m->wParam, m->lParam);
}

static BOOL WINAPI GetMessageA(MSG *m, HWND h, UINT lo, UINT hi) { return GetMessageW(m, h, lo, hi); }
static BOOL WINAPI PeekMessageA(MSG *m, HWND h, UINT lo, UINT hi, UINT f) { return PeekMessageW(m, h, lo, hi, f); }
static LRESULT WINAPI DispatchMessageA(const MSG *m) { return DispatchMessageW(m); }

/* the kernel answers 2 when UIPI blocked the message (a window of a higher integrity level): ERROR_ACCESS_DENIED */
static BOOL posted(u64 r) { if (r == 2) { TEB_LAST_ERROR(teb()) = 5; return FALSE; } return (BOOL)r; }
BOOL WINAPI PostMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return posted(SYS(NtPostMessage, h, msg, wp, lp, 0)); }
static BOOL WINAPI PostThreadMessageW(DWORD tid, UINT msg, WPARAM wp, LPARAM lp) { return posted(SYS(NtPostMessage, (HWND)(ULONG_PTR)tid, msg, wp, lp, 1)); }
void WINAPI PostQuitMessage(int code) { SYS(NtPostMessage, 0, WM_QUIT, (u64)(s64)code, 0, 2); }

LRESULT WINAPI SendMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return send_msg(h, msg, wp, lp); }
static LRESULT WINAPI SendMessageA(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT lr;
    if (ctl_ansi_message(h, msg, wp, lp, &lr)) return lr;      /* LB_ / CB_ strings (controls2.c) */
    if (msg == WM_SETTEXT || msg == EM_REPLACESEL) {
        wchar *t = a2w_dup(lp ? (const char *)lp : "");
        LRESULT r = send_msg(h, msg, wp, (LPARAM)t);
        proc_free(t);
        return r;
    }
    if (msg == WM_GETTEXT) {
        int n = (int)wp;
        if (n <= 0 || !lp) return 0;
        wchar *t = proc_alloc((size_t)n * 2 + 2);
        if (!t) return 0;
        t[0] = 0;
        send_msg(h, msg, (WPARAM)n, (LPARAM)t);
        w2a(t, (char *)lp, n);
        proc_free(t);
        return (LRESULT)strlen((char *)lp);
    }
    return send_msg(h, msg, wp, lp);
}
static LRESULT WINAPI SendMessageTimeoutW(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT fl, UINT ms, ULONG_PTR *res)
{
    (void)fl; (void)ms;
    LRESULT r = send_msg(h, msg, wp, lp);
    if (res) *res = (ULONG_PTR)r;
    return 1;
}
static BOOL WINAPI SendNotifyMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp) { send_msg(h, msg, wp, lp); return TRUE; }
static LRESULT WINAPI CallWindowProcW(WNDPROC proc, HWND h, UINT msg, WPARAM wp, LPARAM lp) { return proc ? proc(h, msg, wp, lp) : 0; }
static DWORD WINAPI GetMessageTime(void) { return (DWORD)SYS(NtMsgInfo, 0); }
static DWORD WINAPI GetMessagePos(void) { return (DWORD)SYS(NtMsgInfo, 1); }
static BOOL WINAPI InSendMessage(void) { return FALSE; }
static DWORD WINAPI GetQueueStatus(UINT flags)
{
    (void)flags;
    MSG m;
    return SYS(NtGetMessage, &m, 0, 0, 0, 0, 0) != GM_NONE ? 0x00FF00FF : 0;
}
static BOOL WINAPI GetInputState(void) { return GetQueueStatus(0) != 0; }

/* ==== timers ============================================================== */
static UINT_PTR WINAPI SetTimer(HWND h, UINT_PTR id, UINT ms, TIMERPROC proc) { return (UINT_PTR)SYS(NtTimer, 0, h, id, ms, proc); }
static BOOL WINAPI KillTimer(HWND h, UINT_PTR id) { return (BOOL)SYS(NtTimer, 1, h, id); }

/* ==== DefWindowProc ======================================================== */
static HBRUSH class_brush(HWND h)
{
    ULONG_PTR b = GetClassLongPtrW(h, -10);
    if (b && b <= 31) return GetSysColorBrush((int)b - 1);
    return (HBRUSH)b;
}

LRESULT WINAPI DefWindowProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        if (cs && cs->lpszName && !IS_INTRES(cs->lpszName)) SYS(NtText, 1, h, cs->lpszName);
        return TRUE;
    }
    case WM_NCHITTEST: return (LRESULT)(s64)SYS(NtHitTest, h, (u64)(s64)(short)(lp & 0xFFFF), (u64)(s64)(short)(lp >> 16));
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: {
        HBRUSH b = class_brush(h);
        if (!b) return 0;
        RECT r;
        GetClientRect(h, &r);
        FillRect((HDC)wp, &r, b);
        return 1;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_RBUTTONUP: {                                             /* -> WM_CONTEXTMENU at the screen point */
        POINT p = { (short)(lp & 0xFFFF), (short)(lp >> 16) };
        SYS(NtMapPoints, h, 0, &p, 1);
        send_msg(h, WM_CONTEXTMENU, (WPARAM)h, (LPARAM)((u32)(u16)p.x | (u32)(u16)p.y << 16));
        return 0;
    }
    case WM_CONTEXTMENU: {                                           /* a child passes it to its parent */
        wnd_info i;
        if (winfo(h, &i) && (i.style & WS_CHILD) && i.parent) return send_msg(i.parent, WM_CONTEXTMENU, wp, lp);
        return 0;
    }
    case WM_NCLBUTTONDOWN:
        if (wp == HTMENU) menu_nc_click(h, lp);
        else if (wp == HTVSCROLL || wp == HTHSCROLL) sb_nc_click(h, (int)wp, lp);    /* controls2.c */
        return 0;
    case WM_SYSCOMMAND:
        switch (wp & 0xFFF0) {
        case SC_CLOSE: send_msg(h, WM_CLOSE, 0, 0); return 0;
        case SC_MINIMIZE: ShowWindow(h, SW_MINIMIZE); return 0;
        case SC_MAXIMIZE: ShowWindow(h, SW_SHOWMAXIMIZED); return 0;
        case SC_RESTORE: ShowWindow(h, SW_RESTORE); return 0;
        }
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F4) { HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); send_msg(t, WM_SYSCOMMAND, SC_CLOSE, 0); }
        return 0;
    case WM_SETTEXT: return (LRESULT)SYS(NtText, 1, h, lp ? lp : (LPARAM)L"");
    case WM_GETTEXT: return (LRESULT)SYS(NtText, 0, h, lp, wp);
    case WM_GETTEXTLENGTH: return (LRESULT)SYS(NtText, 2, h);
    case WM_SETFONT: SYS(NtSetLong, h, (u64)(s64)GWLP_PORTALS_FONT, wp, 8, 1); if (lp) InvalidateRect(h, NULL, TRUE); return 0;
    case WM_GETFONT: return (LRESULT)SYS(NtGetLong, h, (u64)(s64)GWLP_PORTALS_FONT, 8);
    case WM_SETICON: return (LRESULT)SYS(NtSetLong, h, (u64)(s64)GWLP_PORTALS_ICON, lp, 8, 1);
    case WM_GETICON: return (LRESULT)SYS(NtGetLong, h, (u64)(s64)GWLP_PORTALS_ICON, 8);
    case WM_ACTIVATE:
        if ((wp & 0xFFFF) != WA_INACTIVE && !IsIconic(h)) {
            HWND f = GetFocus();
            if (!f || (f != h && !IsChild(h, f))) SetFocus(h);
        }
        return 0;
    case WM_NCACTIVATE: return TRUE;
    case WM_MOUSEACTIVATE: return 1;
    case WM_SETCURSOR: return 0;
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLORDLG: {
        HBRUSH b = class_brush(h);
        if (!b) b = GetSysColorBrush(15);
        LOGBRUSH lb;
                if (GetObjectW(b, sizeof lb, &lb)) SetBkColor((HDC)wp, lb.lbColor);
        SetTextColor((HDC)wp, px2cref(TH_CTRL_TEXT));
        return (LRESULT)b;
    }
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)wp, RGBc(255, 255, 255));
        SetTextColor((HDC)wp, px2cref(TH_CTRL_TEXT));
        return (LRESULT)GetStockObject(0);
    case WM_MOUSEWHEEL: {
        HWND p = GetParent(h);
        wnd_info i;
        if (p && winfo(h, &i) && (i.style & WS_CHILD)) return send_msg(p, msg, wp, lp);
        return 0;
    }
    case WM_GETMINMAXINFO: return 0;
    case WM_GETDLGCODE: return 0;
    }
    return 0;
}

static LRESULT WINAPI DefWindowProcA(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCREATE: case WM_CREATE: {
        const CREATESTRUCTA_ *ca = (const CREATESTRUCTA_ *)lp;
        CREATESTRUCTW cw;
        memcpy(&cw, ca, sizeof cw);
        wchar name[256];
        if (ca && ca->lpszName && !IS_INTRES(ca->lpszName)) { a2w(ca->lpszName, name, 256); cw.lpszName = name; }
        return DefWindowProcW(h, msg, wp, (LPARAM)&cw);
    }
    case WM_SETTEXT: {
        wchar *t = a2w_dup(lp ? (const char *)lp : "");
        LRESULT r = DefWindowProcW(h, msg, wp, (LPARAM)t);
        proc_free(t);
        return r;
    }
    case WM_GETTEXT: {
        int n = (int)wp;
        if (n <= 0 || !lp) return 0;
        wchar tmp[1024];
        DefWindowProcW(h, msg, 1024, (LPARAM)tmp);
        w2a(tmp, (char *)lp, n);
        return (LRESULT)strlen((char *)lp);
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== dialog-style helpers ================================================= */
static LRESULT WINAPI SendDlgItemMessageW(HWND h, int id, UINT m, WPARAM wp, LPARAM lp) { return send_msg(GetDlgItem(h, id), m, wp, lp); }
static LRESULT WINAPI SendDlgItemMessageA(HWND h, int id, UINT m, WPARAM wp, LPARAM lp) { return SendMessageA(GetDlgItem(h, id), m, wp, lp); }
static BOOL WINAPI SetDlgItemTextW(HWND h, int id, const wchar *t) { return SetWindowTextW(GetDlgItem(h, id), t); }
static BOOL WINAPI SetDlgItemTextA(HWND h, int id, const char *t) { return SetWindowTextA(GetDlgItem(h, id), t); }
static UINT WINAPI GetDlgItemTextW(HWND h, int id, wchar *b, int n) { return (UINT)GetWindowTextW(GetDlgItem(h, id), b, n); }
static UINT WINAPI GetDlgItemTextA(HWND h, int id, char *b, int n) { return (UINT)GetWindowTextA(GetDlgItem(h, id), b, n); }
static BOOL WINAPI SetDlgItemInt(HWND h, int id, UINT v, BOOL sign)
{
    char a[16];
    fmt_snprintf(a, sizeof a, sign ? "%d" : "%u", v);
    return SetDlgItemTextA(h, id, a);
}
static UINT WINAPI GetDlgItemInt(HWND h, int id, BOOL *ok, BOOL sign)
{
    char a[32];
    GetDlgItemTextA(h, id, a, sizeof a);
    char *end;
    long v = strtol(a, &end, 10);
    BOOL good = end != a && (sign || v >= 0);
    if (ok) *ok = good;
    return good ? (UINT)v : 0;
}
static BOOL WINAPI CheckDlgButton(HWND h, int id, UINT c) { send_msg(GetDlgItem(h, id), 0xF1, c, 0); return TRUE; }
static UINT WINAPI IsDlgButtonChecked(HWND h, int id) { return (UINT)send_msg(GetDlgItem(h, id), 0xF0, 0, 0); }
static BOOL WINAPI CheckRadioButton(HWND h, int first, int last, int check)
{
    for (int id = first; id <= last; id++) send_msg(GetDlgItem(h, id), 0xF1, id == check, 0);
    return TRUE;
}

static int is_class_w(HWND h, const char *name)
{
    wchar n[64], c[32];
    if (!GetClassNameW(h, n, 64)) return 0;
    a2w(name, c, 32);
    return !wicmp(n, c);
}

/* IsDialogMessage: Tab / Shift+Tab move the focus between WS_TABSTOP controls,
 * Enter clicks the default button, Esc sends IDCANCEL. */
static BOOL WINAPI IsDialogMessageW(HWND dlg, MSG *m)
{
    if (!m || !IsWindow(dlg)) return FALSE;
    if (m->hwnd != dlg && !IsChild(dlg, m->hwnd)) return FALSE;
    if (m->message == WM_KEYDOWN && m->wParam == VK_TAB) {
        HWND kids[128], list[128], f = GetFocus();
        int n = (int)SYS(NtListWindows, dlg, kids, 128), k = 0, cur = -1;
        for (int i = 0; i < n; i++) {
            wnd_info w;
            if (!winfo(kids[i], &w) || !(w.style & WS_TABSTOP) || !(w.style & WS_VISIBLE) || (w.style & WS_DISABLED)) continue;
            if (kids[i] == f) cur = k;
            list[k++] = kids[i];
        }
        if (!k) return TRUE;
        int back = (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0;
        SetFocus(list[cur < 0 ? 0 : (cur + (back ? k - 1 : 1)) % k]);
        return TRUE;
    }
    if (m->message == WM_KEYDOWN && m->wParam == VK_RETURN) {
        HWND f = GetFocus();
        wnd_info fi;
        if (f && is_class_w(f, "EDIT") && winfo(f, &fi) && (fi.style & 4)) return FALSE;      /* multi-line edit */
        HWND kids[128];
        int n = (int)SYS(NtListWindows, dlg, kids, 128);
        for (int i = 0; i < n; i++) {
            wnd_info w;
            if (winfo(kids[i], &w) && is_class_w(kids[i], "BUTTON") && (w.style & 0xF) == 1) {
                send_msg(dlg, WM_COMMAND, (WPARAM)(u16)w.id, (LPARAM)kids[i]);
                return TRUE;
            }
        }
        send_msg(dlg, WM_COMMAND, 1, 0);
        return TRUE;
    }
    if (m->message == WM_KEYDOWN && m->wParam == VK_ESCAPE) { send_msg(dlg, WM_COMMAND, 2, 0); return TRUE; }
    TranslateMessage(m);
    DispatchMessageW(m);
    return TRUE;
}

/* ==== keyboard, mouse, cursor, caret ======================================= */
static short WINAPI GetKeyState(int vk) { return (short)SYS(NtKeyState, 0, vk); }
static short WINAPI GetAsyncKeyState(int vk) { return (short)SYS(NtKeyState, 1, vk); }
static BOOL WINAPI GetKeyboardState(BYTE *k) { return (BOOL)SYS(NtKeyState, 2, 0, k); }
static BOOL WINAPI GetCursorPos(POINT *p) { return p && (BOOL)SYS(NtCursor, 1, 0, p); }
static BOOL WINAPI SetCursorPos(int x, int y) { (void)x; (void)y; return TRUE; }        /* the pointer is the user's */
static int WINAPI ShowCursor(BOOL show) { return (int)SYS(NtCursor, 2, show != 0); }
static UINT WINAPI GetDoubleClickTime(void) { return 500; }
/* MessageBeep: a short generated tone per kind (core/win32/winmm, system call 0x1C07, asynchronous) */
GUI_SYSCALL(NtPortalsMessageBeep, 0x1C07);
static BOOL WINAPI MessageBeep(UINT t) { SYS(NtPortalsMessageBeep, t, 0, 3); return TRUE; }
static UINT WINAPI MapVirtualKeyW(UINT code, UINT type) { (void)type; return code; }
static short WINAPI VkKeyScanW(wchar c)
{
    if (c >= 'a' && c <= 'z') return (short)(c - 32);
    if (c >= 'A' && c <= 'Z') return (short)(c | 0x100);
    if (c >= '0' && c <= '9') return (short)c;
    return c == ' ' ? 0x20 : -1;
}

/* LoadCursor, LoadIcon, LoadImage, DestroyIcon/Cursor: image.c (icons and cursors from resources) */
static HCURSOR cur_cursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512);
static HCURSOR WINAPI SetCursor(HCURSOR c)
{
    HCURSOR old = cur_cursor;
    cur_cursor = c;
    if (c) SYS(NtCursor, 0, c);
    return old;
}
static HCURSOR WINAPI GetCursor(void) { return cur_cursor; }

static BOOL WINAPI CreateCaret(HWND h, HBITMAP bmp, int w, int hgt) { (void)bmp; return (BOOL)SYS(NtCaret, 0, h, w, hgt); }
static BOOL WINAPI DestroyCaret(void) { return (BOOL)SYS(NtCaret, 1, 0); }
static BOOL WINAPI ShowCaret(HWND h) { return (BOOL)SYS(NtCaret, 2, h); }
static BOOL WINAPI HideCaret(HWND h) { return (BOOL)SYS(NtCaret, 3, h); }
static BOOL WINAPI SetCaretPos(int x, int y) { return (BOOL)SYS(NtCaret, 4, 0, x, y); }
static BOOL WINAPI GetCaretPos(POINT *p) { return p && (BOOL)SYS(NtCaret, 5, 0, 0, 0, p); }
static UINT WINAPI GetCaretBlinkTime(void) { return 530; }

/* ==== colours ============================================================= */
static const u32 syscol[31] = {
    0xE8E0D8, TH_DESK_TOP, TH_BAR, TH_BAR_INACTIVE, 0xFAF6F2, TH_WINDOW, 0x4E3A2C, TH_CTRL_TEXT, TH_CTRL_TEXT,
    TH_TEXT, TH_OUTLINE, TH_OUTLINE_INACTIVE, 0xD9C3A5, TH_ACCENT, 0xFFFFFF, TH_FACE, 0xBFB2A5, 0x8F8277,
    TH_CTRL_TEXT, TH_TEXT_INACTIVE, 0xFFFFFF, 0x6B5D52, 0xEFE7DF, TH_CTRL_TEXT, 0xFFF8E6, 0, TH_ACCENT_DARK,
    TH_BAR, TH_BAR_INACTIVE, TH_ACCENT, 0xFAF6F2,
};
static DWORD WINAPI GetSysColor(int i) { return (i >= 0 && i < 31) ? px2cref(syscol[i]) : 0; }

/* ==== wsprintf ============================================================= */
/* wsprintfW: like sprintf, but %s is a wide string and %hs a narrow one. */
static int wfmt(wchar *out, int max, const wchar *f, va_list ap)
{
    int n = 0;
    while (*f && n < max - 1) {
        if (*f != '%') { out[n++] = *f++; continue; }
        char spec[32];
        int k = 0;
        spec[k++] = '%';
        f++;
        while (*f && k < 20 && (*f == '-' || *f == '+' || *f == ' ' || *f == '#' || (*f >= '0' && *f <= '9') || *f == '.')) spec[k++] = (char)*f++;
        int narrow = 0, l64 = 0;
        if (*f == 'h') { narrow = 1; f++; }
        else if (*f == 'l') { f++; if (*f == 'l') { l64 = 1; f++; } }
        else if (*f == 'I' && f[1] == '6' && f[2] == '4') { l64 = 1; f += 3; }
        char c = (char)*f++;
        char tmp[512];
        tmp[0] = 0;
        switch (c) {
        case 's': case 'S': {
            spec[k++] = 's'; spec[k] = 0;
            if (narrow || c == 'S') fmt_snprintf(tmp, sizeof tmp, spec, va_arg(ap, const char *));
            else { const wchar *s = va_arg(ap, const wchar *); char a[480]; w2a(s ? s : (const wchar *)L"(null)", a, sizeof a); fmt_snprintf(tmp, sizeof tmp, spec, a); }
            break;
        }
        case 'c': { int ch = va_arg(ap, int); tmp[0] = (char)ch; tmp[1] = 0; break; }
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
            if (l64) { spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = c; spec[k] = 0; fmt_snprintf(tmp, sizeof tmp, spec, va_arg(ap, long long)); }
            else { spec[k++] = c; spec[k] = 0; fmt_snprintf(tmp, sizeof tmp, spec, va_arg(ap, int)); }
            break;
        case 'p': fmt_snprintf(tmp, sizeof tmp, "%p", va_arg(ap, void *)); break;
        case '%': tmp[0] = '%'; tmp[1] = 0; break;
        default: tmp[0] = c; tmp[1] = 0; break;
        }
        wchar wt[512];
        a2w(tmp, wt, 512);
        for (int i = 0; wt[i] && n < max - 1; i++) out[n++] = wt[i];
    }
    out[n] = 0;
    return n;
}
static int WINAPI wvsprintfW(wchar *out, const wchar *f, va_list ap) { return wfmt(out, 1024, f, ap); }
static int WINAPI wsprintfW(wchar *out, const wchar *f, ...)
{
    va_list ap; va_start(ap, f);
    int n = wfmt(out, 1024, f, ap);
    va_end(ap);
    return n;
}
static int WINAPI wvsprintfA(char *out, const char *f, va_list ap) { return fmt_vsnprintf(out, 1024, f, ap); }
static int WINAPI wsprintfA(char *out, const char *f, ...)
{
    va_list ap; va_start(ap, f);
    int n = fmt_vsnprintf(out, 1024, f, ap);
    va_end(ap);
    return n;
}

static wchar *WINAPI CharUpperW(wchar *s)
{
    if (IS_INTRES(s)) { wchar c = (wchar)(ULONG_PTR)s; return (wchar *)(ULONG_PTR)((c >= 'a' && c <= 'z') ? c - 32 : c); }
    for (wchar *p = s; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (wchar)(*p - 32);
    return s;
}
static wchar *WINAPI CharLowerW(wchar *s)
{
    if (IS_INTRES(s)) { wchar c = (wchar)(ULONG_PTR)s; return (wchar *)(ULONG_PTR)((c >= 'A' && c <= 'Z') ? c + 32 : c); }
    for (wchar *p = s; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (wchar)(*p + 32);
    return s;
}
static char *WINAPI CharUpperA(char *s)
{
    if (IS_INTRES(s)) { char c = (char)(ULONG_PTR)s; return (char *)(ULONG_PTR)(u8)((c >= 'a' && c <= 'z') ? c - 32 : c); }
    for (char *p = s; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
    return s;
}
static char *WINAPI CharLowerA(char *s)
{
    if (IS_INTRES(s)) { char c = (char)(ULONG_PTR)s; return (char *)(ULONG_PTR)(u8)((c >= 'A' && c <= 'Z') ? c + 32 : c); }
    for (char *p = s; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    return s;
}
static wchar *WINAPI CharNextW(const wchar *s) { return (wchar *)(*s ? s + 1 : s); }
static char *WINAPI CharNextA(const char *s) { return (char *)(*s ? s + 1 : s); }
static wchar *WINAPI CharPrevW(const wchar *start, const wchar *s) { return (wchar *)(s > start ? s - 1 : start); }
static char *WINAPI CharPrevA(const char *start, const char *s) { return (char *)(s > start ? s - 1 : start); }
static BOOL WINAPI IsCharAlphaW(wchar c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
static BOOL WINAPI IsCharAlphaNumericW(wchar c) { return IsCharAlphaW(c) || (c >= '0' && c <= '9'); }
static BOOL WINAPI IsCharUpperW(wchar c) { return c >= 'A' && c <= 'Z'; }
static BOOL WINAPI IsCharLowerW(wchar c) { return c >= 'a' && c <= 'z'; }
/* LoadString: src/user/rsrc.c */

/* menus: menu.c; dialogs from templates: dialog.c */

static BOOL WINAPI SetProcessDPIAware(void) { return TRUE; }
static BOOL WINAPI SetProcessDpiAwarenessContext(HANDLE c) { (void)c; return TRUE; }
static UINT WINAPI GetDpiForWindow(HWND h) { (void)h; return 96; }
static UINT WINAPI GetDpiForSystem(void) { return 96; }
static BOOL WINAPI GetMonitorInfoW(HANDLE mon, void *mi)
{
    (void)mon;
    u32 *p = mi;
    if (!p) return FALSE;
    p[1] = 0; p[2] = 0; p[3] = (u32)GetSystemMetrics(0); p[4] = (u32)GetSystemMetrics(1);
    SYS(NtMetrics, 1, 0, &p[5]);
    p[9] = 1;
    return TRUE;
}
static HANDLE WINAPI MonitorFromWindow(HWND h, DWORD f) { (void)h; (void)f; return (HANDLE)0x10020; }
static HANDLE WINAPI MonitorFromPoint(POINT p, DWORD f) { (void)p; (void)f; return (HANDLE)0x10020; }
static BOOL WINAPI FlashWindow(HWND h, BOOL inv) { (void)h; (void)inv; return FALSE; }
static BOOL WINAPI TrackMouseEvent(void *t) { (void)t; return TRUE; }      /* WM_MOUSELEAVE comes anyway */

/* gdi32.c and controls.c functions that user32.dll exports */
extern int WINAPI FrameRect(HDC, const RECT *, HBRUSH);
extern BOOL WINAPI InvertRect(HDC, const RECT *);
extern BOOL WINAPI DrawFocusRect(HDC, const RECT *);
extern BOOL WINAPI DrawEdge(HDC, RECT *, UINT, UINT);
extern int WINAPI DrawTextA(HDC, const char *, int, RECT *, UINT);
extern int WINAPI DrawTextExW(HDC, wchar *, int, RECT *, UINT, void *);
extern HDC WINAPI GetWindowDC(HWND);
extern HDC WINAPI GetDCEx(HWND, HRGN, DWORD);
extern BOOL WINAPI DrawIcon(HDC, int, int, HICON);
extern BOOL WINAPI DrawIconEx(HDC, int, int, HICON, int, int, UINT, HBRUSH, UINT);
extern BOOL WINAPI ScrollWindow(HWND, int, int, const RECT *, const RECT *);
extern int WINAPI ScrollWindowEx(HWND, int, int, const RECT *, const RECT *, HRGN, RECT *, UINT);
extern int WINAPI MessageBoxW(HWND, const wchar *, const wchar *, UINT);
extern int WINAPI MessageBoxA(HWND, const char *, const char *, UINT);
extern int WINAPI MessageBoxExW(HWND, const wchar *, const wchar *, UINT, WORD);
extern int WINAPI MessageBoxExA(HWND, const char *, const char *, UINT, WORD);
extern int WINAPI MessageBoxIndirectW(const void *);
extern int WINAPI FillRect(HDC, const RECT *, HBRUSH);

/* display.c */
BOOL WINAPI EnumDisplaySettingsW(const wchar *dev, DWORD mode, void *dm);
BOOL WINAPI EnumDisplaySettingsA(const char *dev, DWORD mode, void *dm);
BOOL WINAPI EnumDisplaySettingsExW(const wchar *dev, DWORD mode, void *dm, DWORD flags);
BOOL WINAPI EnumDisplaySettingsExA(const char *dev, DWORD mode, void *dm, DWORD flags);
LONG WINAPI ChangeDisplaySettingsExW(const wchar *dev, const void *dm, HWND hwnd, DWORD flags, void *lparam);
LONG WINAPI ChangeDisplaySettingsExA(const char *dev, const void *dm, HWND hwnd, DWORD flags, void *lparam);
LONG WINAPI ChangeDisplaySettingsW(const void *dm, DWORD flags);
LONG WINAPI ChangeDisplaySettingsA(const void *dm, DWORD flags);
BOOL WINAPI EnumDisplayDevicesW(const wchar *dev, DWORD i, void *dd, DWORD flags);
BOOL WINAPI EnumDisplayDevicesA(const char *dev, DWORD i, void *dd, DWORD flags);
#define E(n) { #n, (void *)n }
static const export_t user32_exports[] = {
    E(AdjustWindowRect), E(AdjustWindowRectEx), E(AdjustWindowRectExForDpi), 
    E(BeginPaint), E(BringWindowToTop), { "CallWindowProcA", (void *)CallWindowProcW }, E(CallWindowProcW),
    E(CharLowerA), E(CharLowerW), E(CharNextA), E(CharNextW), E(CharPrevA), E(CharPrevW), E(CharUpperA), E(CharUpperW),
    E(CheckDlgButton), E(CheckRadioButton), E(ChildWindowFromPoint), E(ClientToScreen),
    E(CloseWindow), E(CopyRect), E(CreateCaret), 
    E(CreateWindowExA), E(CreateWindowExW), E(DefWindowProcA),
    E(DefWindowProcW), E(DestroyCaret), E(DestroyWindow),
    E(DispatchMessageA), E(DispatchMessageW), E(DrawEdge), E(DrawFocusRect), E(DrawIcon), E(DrawIconEx),
    E(DrawTextA), E(DrawTextExW), E(DrawTextW), E(EnableWindow), E(EndPaint),
    E(EnumChildWindows), E(EnumThreadWindows), E(EnumWindows), E(EqualRect), E(FillRect), E(FindWindowA),
    E(FindWindowW), E(FlashWindow), E(FrameRect), E(GetActiveWindow), E(GetAncestor), E(GetAsyncKeyState),
    E(GetCapture), E(GetCaretBlinkTime), E(GetCaretPos), E(GetClassInfoExA), E(GetClassInfoExW), E(GetClassInfoW),
    E(GetClassLongPtrW), { "GetClassLongPtrA", (void *)GetClassLongPtrW }, { "GetClassLongW", (void *)GetClassLongPtrW },
    E(GetClassNameA), E(GetClassNameW), E(GetClientRect), E(GetCursor), E(GetCursorPos), E(GetDC), E(GetDCEx),
    E(GetDesktopWindow), E(GetDlgCtrlID), E(GetDlgItem), E(GetDlgItemInt), E(GetDlgItemTextA), E(GetDlgItemTextW),
    E(GetDoubleClickTime), E(GetDpiForSystem), E(GetDpiForWindow), E(GetFocus), E(GetForegroundWindow),
    E(GetInputState), E(GetKeyState), E(GetKeyboardState), E(GetMessageA), E(GetMessagePos),
    E(GetMessageTime), E(GetMessageW), { "GetMonitorInfoA", (void *)GetMonitorInfoW }, E(GetMonitorInfoW),
    E(GetParent), E(GetPropA), E(GetPropW), E(GetQueueStatus), E(GetSysColor),
    E(GetSysColorBrush), E(GetSystemMetrics), E(GetSystemMetricsForDpi), E(GetTopWindow),
    E(GetUpdateRect), E(GetWindow), E(GetWindowDC), { "GetWindowLongA", (void *)GetWindowLongW },
    { "GetWindowLongPtrA", (void *)GetWindowLongPtrW }, E(GetWindowLongPtrW), E(GetWindowLongW), E(GetWindowRect),
    E(GetWindowTextA), { "GetWindowTextLengthA", (void *)GetWindowTextLengthW }, E(GetWindowTextLengthW),
    E(GetWindowTextW), E(GetWindowThreadProcessId), E(GetWindowWord), E(HideCaret), E(InSendMessage),
    E(InflateRect), E(IntersectRect), E(InvalidateRect), E(InvalidateRgn), E(InvertRect), E(IsCharAlphaNumericW),
    E(IsCharAlphaW), E(IsCharLowerW), E(IsCharUpperW), E(IsChild),
    { "IsDialogMessage", (void *)IsDialogMessageW }, { "IsDialogMessageA", (void *)IsDialogMessageW }, E(IsDialogMessageW),
    E(IsDlgButtonChecked), E(IsIconic), E(IsRectEmpty), E(IsWindow), E(IsWindowEnabled), E(IsWindowVisible),
    E(IsZoomed), E(KillTimer), 
    E(MapVirtualKeyW), { "MapVirtualKeyA", (void *)MapVirtualKeyW },
    E(MapWindowPoints), E(MessageBeep), E(MessageBoxA), E(MessageBoxExA), E(MessageBoxExW), E(MessageBoxIndirectW),
    E(MessageBoxW), E(MonitorFromPoint), E(MonitorFromWindow), E(MoveWindow), E(MsgWaitForMultipleObjects),
    E(MsgWaitForMultipleObjectsEx), E(OffsetRect), E(OpenIcon), E(PeekMessageA), E(PeekMessageW),
    { "PostMessageA", (void *)PostMessageW }, E(PostMessageW), E(PostQuitMessage),
    { "PostThreadMessageA", (void *)PostThreadMessageW }, E(PostThreadMessageW), E(PtInRect), E(RedrawWindow),
    E(RegisterClassA), E(RegisterClassExA), E(RegisterClassExW), E(RegisterClassW), E(ReleaseCapture), E(ReleaseDC),
    E(RemovePropA), E(RemovePropW), E(ScreenToClient), E(ScrollWindow), E(ScrollWindowEx), E(SendDlgItemMessageA),
    E(SendDlgItemMessageW), E(SendMessageA), { "SendMessageTimeoutA", (void *)SendMessageTimeoutW },
    E(SendMessageTimeoutW), E(SendMessageW), { "SendNotifyMessageA", (void *)SendNotifyMessageW }, E(SendNotifyMessageW),
    E(SetActiveWindow), E(SetCapture), E(SetCaretPos), E(SetClassLongPtrW), { "SetClassLongW", (void *)SetClassLongPtrW },
    E(SetCursor), E(SetCursorPos), E(SetDlgItemInt), E(SetDlgItemTextA), E(SetDlgItemTextW), E(SetFocus),
    E(SetForegroundWindow), E(SetProcessDPIAware), E(SetProcessDpiAwarenessContext), E(SetPropA),
    E(SetPropW), E(SetRect), E(SetRectEmpty), E(SetTimer), E(SetWindowLongA), E(SetWindowLongPtrA),
    E(SetWindowLongPtrW), E(SetWindowLongW), E(SetWindowPos), E(SetWindowTextA), E(SetWindowTextW), E(ShowCaret),
    E(ShowCursor), E(ShowWindow), E(ShowWindowAsync), E(SubtractRect), { "SystemParametersInfoA", (void *)SystemParametersInfoW },
    E(SystemParametersInfoW), E(TrackMouseEvent), E(TranslateMessage), E(UnionRect), E(UnregisterClassA),
    E(UnregisterClassW), E(UpdateWindow), E(ValidateRect), E(ValidateRgn), E(VkKeyScanW), E(WaitMessage),
    E(WindowFromPoint), E(wsprintfA), E(wsprintfW), E(wvsprintfA), E(wvsprintfW),
    /* display settings (display.c) */
    E(ChangeDisplaySettingsA), E(ChangeDisplaySettingsExA), E(ChangeDisplaySettingsExW), E(ChangeDisplaySettingsW),
    E(EnumDisplayDevicesA), E(EnumDisplayDevicesW), E(EnumDisplaySettingsA), E(EnumDisplaySettingsExA),
    E(EnumDisplaySettingsExW), E(EnumDisplaySettingsW),
    { NULL, NULL }
};
USER_DLL(user32, "user32.dll", user32_exports);
