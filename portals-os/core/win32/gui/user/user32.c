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
static const wchar big_icon[] = { 'P', 'o', 'r', 't', 'a', 'l', 's', 'B', 'i', 'g', 'I', 'c', 'o', 'n', 0 };
void wnd_icon_changed(HWND h);                            /* image.c */
static BOOL WINAPI SetPropW(HWND h, const wchar *name, HANDLE v);
static HANDLE WINAPI GetPropW(HWND h, const wchar *name);
static HANDLE WINAPI RemovePropW(HWND h, const wchar *name);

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
GUI_SYSCALL(NtUserMisc, 0x1025);
/* the numbers above must match enum NR_* in ../shared/w32.h */
_Static_assert(NR_MenuBar == 0x1022 && NR_ScrollBar == 0x1023 && NR_UserMisc == 0x1025, "user32 system call numbers");

/* The kernel writes 64 bits for each window. */
int list_windows(HWND parent, HWND *out, int max)
{
    u64 w[512];
    if (max > 512) max = 512;
    return wide_list((int)SYS(NtListWindows, parent, w, max), w, out, max);
}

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

/* SendMessage: our own thread's windows are called directly; another thread's get the message queued, and the sender waits
 * until that thread's message loop has handled it (delivering what is sent to the sender meanwhile). ms: 0 = for ever.
 * Between processes the texts of WM_SETTEXT / WM_GETTEXT and the data of WM_COPYDATA are copied; other messages of the
 * system that carry a pointer are not sent there. */
typedef struct { ULONG_PTR kind; DWORD size; const void *data; } COPYDATA_;
typedef struct { u64 kind; u32 size, pad; u64 pad2; } copy_head;    /* on its way to another process, 32-bit or not: this, then the data */
static void deliver(const MSG *m);
static int send_wait(HWND h, const wnd_info *i, UINT msg, WPARAM wp, LPARAM lp, UINT ms, LRESULT *res)
{
    send_args a = { h, msg, wp, lp, NULL, 0, 0 };
    static u32 mypid;
    if (!mypid) { wnd_info me; (void)me; mypid = (u32)TEB_PID(teb()); }        /* TEB.ClientId.UniqueProcess */
    u8 *tmp = NULL;
    *res = 0;
    if (msg == WM_GETTEXT && wp < 1u << 20) a.back = (u32)wp * 2;      /* deliver_wait() answers with a copy */
    if (i->pid != mypid) {
        if (msg == WM_SETTEXT) { a.data = (const void *)lp; a.size = lp ? (u32)(wlen((const wchar *)lp) + 1) * 2 : 0; }
        else if (msg == 0x4A && lp) {                      /* WM_COPYDATA: the structure, then the data */
            const COPYDATA_ *c = (const COPYDATA_ *)lp;
            copy_head w = { c->kind, c->size, 0, 0 };
            tmp = proc_alloc(sizeof w + c->size);
            if (!tmp) return 0;
            memcpy(tmp, &w, sizeof w);
            if (c->size) memcpy(tmp + sizeof w, c->data, c->size);
            a.data = tmp; a.size = (u32)sizeof w + c->size;
        } else if (lp && (msg == WM_CREATE || msg == WM_NCCREATE || msg == WM_GETMINMAXINFO || msg == WM_NCCALCSIZE || msg == 0x46 || msg == 0x47 || msg == 0x2B || msg == 0x2C || msg == 0x4E ||
                   (msg >= 0x140 && msg < 0x163 && lp > 0xFFFF) || (msg >= 0x180 && msg < 0x1B2 && lp > 0xFFFF) || msg == EM_REPLACESEL)) { TEB_LAST_ERROR(teb()) = 1159; return 0; }      /* ERROR_MESSAGE_SYNC_ONLY */
    }
    const u64 id = SYS(NtUserMisc, UM_SEND, &a);
    proc_free(tmp);
    if (id == ~0ull) { TEB_LAST_ERROR(teb()) = 5; return 0; }          /* blocked by UIPI */
    if (!id) { TEB_LAST_ERROR(teb()) = 1400; return 0; }
    const u64 end = ms ? tick_ms() + ms : 0;
    for (;;) {
        MSG m;
        const u64 now = ms ? tick_ms() : 0;
        const u64 r = SYS(NtUserMisc, UM_WAIT, id, ms ? (end > now ? end - now : 1) : 0, &m);
        if (r == GM_SENT) { deliver(&m); continue; }
        if (r == GM_MSG) { *res = (LRESULT)m.wParam; return 1; }
        TEB_LAST_ERROR(teb()) = r == GM_NONE ? 1460 : 1400;               /* ERROR_TIMEOUT */
        return 0;
    }
}
LRESULT send_msg(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    wnd_info i;
    LRESULT r;
    if (!winfo(h, &i)) return 0;
    if (i.tid != my_tid()) { send_wait(h, &i, msg, wp, lp, 0, &r); return r; }
    if (msg == WM_PORTALS_DRAG) return clip_portals_drag(h, wp, lp);     /* drag and drop from another process (clipbrd.c) */
    hook_send(h, msg, wp, lp);
    return call_proc(i.proc, i.unicode, h, msg, wp, lp);
}
/* who sent the message that this thread is handling (InSendMessage, ReplyMessage): threads and the numbers of UM_SEND */
static struct { u32 tid, id; } handling[64];
static ulock_t handling_lock;
static u32 set_handling(u32 id)                            /* -> the one before */
{
    const u32 t = my_tid();
    int f = -1;
    u32 old = 0;
    ulock(&handling_lock);
    for (int k = 0; k < 64; k++) { if (handling[k].tid == t) { f = k; old = handling[k].id; break; } if (!handling[k].tid && f < 0) f = k; }
    if (f >= 0) { handling[f].tid = id ? t : 0; handling[f].id = id; }
    uunlock(&handling_lock);
    return old;
}
static u32 get_handling(void) { const u32 t = my_tid(); for (int k = 0; k < 64; k++) if (handling[k].tid == t) return handling[k].id; return 0; }
static void reply(u32 id, LRESULT r, const void *data, u32 n) { SYS(NtUserMisc, UM_REPLY, id, r, data, n); }
static BOOL WINAPI ReplyMessage(LRESULT r) { const u32 id = get_handling(); if (!id) return FALSE; reply(id, r, NULL, 0); set_handling(0); return TRUE; }
static void deliver_wait(const MSG *m)                     /* a message whose sender waits */
{
    LRESULT r = 0;
    MSG k = *m;
    const u32 from = MSG_SENDER(m);
    const u32 before = set_handling(from), n = (u32)SYS(NtUserMisc, UM_DATA, from, 0, 0);
    u8 *b = NULL;
    if (n && (b = proc_alloc((size_t)n + 2)) != NULL) {
        SYS(NtUserMisc, UM_DATA, from, b, n);
        b[n] = b[n + 1] = 0;
        COPYDATA_ c;
        k.lParam = (LPARAM)b;
        if (m->message == 0x4A && n >= sizeof(copy_head)) {
            const copy_head *w = (const copy_head *)b;
            c.kind = (ULONG_PTR)w->kind; c.size = w->size > n - sizeof *w ? (DWORD)(n - sizeof *w) : w->size; c.data = c.size ? b + sizeof *w : NULL;
            k.lParam = (LPARAM)&c;
        }
        r = send_msg(k.hwnd, k.message, k.wParam, k.lParam);
    } else if (m->message == WM_GETTEXT && m->wParam && m->wParam < 1u << 20) {         /* into a buffer of our own; UM_WAIT copies it into the sender's */
        wnd_info i;
        b = proc_alloc((size_t)m->wParam * 2 + 2);
        if (b && winfo(m->hwnd, &i)) {
            ((wchar *)b)[0] = 0;
            r = send_msg(k.hwnd, k.message, k.wParam, (LPARAM)b);
            if (get_handling() == from) reply(from, r, b, (u32)m->wParam * 2);
        }
    } else r = send_msg(k.hwnd, k.message, k.wParam, k.lParam);
    if (get_handling() == from) reply(from, r, NULL, 0);
    set_handling(before);
    proc_free(b);
}

/* WM_GETMINMAXINFO: the program's limits for this window; the smallest size goes to the kernel */
static void ask_minmax_(HWND h, MINMAXINFO *mmi)
{
    RECT wa = { 0, 0, 0, 0 };
    memset(mmi, 0, sizeof *mmi);
    SYS(NtMetrics, 1, 0, &wa);
    mmi->ptMaxSize.x = wa.right - wa.left; mmi->ptMaxSize.y = wa.bottom - wa.top;
    mmi->ptMinTrackSize.x = 140; mmi->ptMinTrackSize.y = CAPTION_H + 8;
    mmi->ptMaxTrackSize.x = GetSystemMetrics(78) + 12; mmi->ptMaxTrackSize.y = GetSystemMetrics(79) + 12;
    send_msg(h, WM_GETMINMAXINFO, 0, (LPARAM)mmi);
    SYS(NtSetMinTrack, h, mmi->ptMinTrackSize.x, mmi->ptMinTrackSize.y);
}
static void ask_minmax(HWND h) { MINMAXINFO m; ask_minmax_(h, &m); }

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
    if (par && ((LONG)SYS(NtGetLong, h, KA((s64)-16), 4) & WS_CHILD)) SYS(NtMapPoints, 0, par, &r, 2);
    p.x = r.left; p.y = r.top; p.cx = r.right - r.left; p.cy = r.bottom - r.top;
    send_msg(h, 0x0047, 0, (LPARAM)&p);
}
/* Windows that have not had their WM_NCCREATE and WM_CREATE yet: the menu bar and the smallest size of a window may change
 * its size, but its program must not hear of that before (it has nothing to answer with; Notepad++ crashes). */
static HWND unborn[8];
static int is_unborn(HWND h) { for (int i = 0; i < 8; i++) if (unborn[i] == h) return 1; return 0; }
static void deliver(const MSG *m)
{
    if (MSG_SENDER(m)) { deliver_wait(m); return; }
    if ((m->message == WM_SIZE || m->message == WM_MOVE) && is_unborn(m->hwnd)) return;
    if (m->message == WM_GETMINMAXINFO && !m->lParam) { ask_minmax(m->hwnd); return; }          /* the user begins to size the window */
    /* (not for hidden windows: the first WM_SIZE and WM_MOVE of a new window come without it) */
    int seen = (m->message == WM_SIZE || m->message == WM_MOVE) && ((LONG)SYS(NtGetLong, m->hwnd, KA((s64)-16), 4) & WS_VISIBLE);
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
    out->lpszClassName = name; out->lpszMenuName = (void *)menu_class_name(name);
    return TRUE;
}
static BOOL WINAPI GetClassInfoExA(HINSTANCE i, const char *name, WNDCLASSEX_ *out)
{
    (void)i;
    wchar n[64];
    if (IS_INTRES(name) || !out) return FALSE;
    a2w(name, n, 64);
    if (!SYS(NtGetClassInfo, n, out)) return FALSE;
    out->lpszClassName = name; out->lpszMenuName = (void *)menu_class_name(n);
    return TRUE;
}
/* (not a copy: WNDCLASSEX has its size before the style, so the two start their pointers at different places) */
static void plain_class(WNDCLASS_ *o, const WNDCLASSEX_ *x)
{
    o->style = x->style; o->lpfnWndProc = x->lpfnWndProc; o->cbClsExtra = x->cbClsExtra; o->cbWndExtra = x->cbWndExtra; o->hInstance = x->hInstance; o->hIcon = x->hIcon;
    o->hCursor = x->hCursor; o->hbrBackground = x->hbrBackground; o->lpszMenuName = x->lpszMenuName; o->lpszClassName = x->lpszClassName;
}
static BOOL WINAPI GetClassInfoW(HINSTANCE i, const wchar *name, WNDCLASS_ *out)
{
    WNDCLASSEX_ x;
    if (!out || !GetClassInfoExW(i, name, &x)) return FALSE;
    plain_class(out, &x);
    return TRUE;
}
static BOOL WINAPI GetClassInfoA(HINSTANCE i, const char *name, WNDCLASS_ *out)
{
    WNDCLASSEX_ x;
    if (!out || !GetClassInfoExA(i, name, &x)) return FALSE;
    plain_class(out, &x);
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
static ULONG_PTR WINAPI SetClassLongPtrW(HWND h, int i, LONG_PTR v) { const ULONG_PTR r = SYS(NtClassLong, h, i, 1, v); if (i == -14 || i == -34) wnd_icon_changed(h); return r; }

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
    int slot = 0;
    while (slot < 7 && !__sync_bool_compare_and_swap(&unborn[slot], NULL, h)) slot++;      /* (slot 7: nobody is that deep) */
    if (!(style & WS_CHILD)) menu_window_created(h, menu, cls);     /* hMenu or the class menu (menu.c) */
    if (!(style & WS_CHILD)) {
        ask_minmax(h);
    }
    CREATESTRUCTW cs;
    cs.lpCreateParams = param; cs.hInstance = inst; cs.hMenu = menu; cs.hwndParent = parent;
    cs.cx = i.cx; cs.cy = i.cy; cs.x = x; cs.y = y; cs.style = (LONG)style; cs.lpszName = title; cs.lpszClass = cls; cs.dwExStyle = ex;
    if (hook_cbt(3, (WPARAM)h, (LPARAM)&(struct { CREATESTRUCTW *cs; HWND after; }){ &cs, NULL })) { if (slot < 7) unborn[slot] = NULL; DestroyWindow(h); return NULL; }        /* HCBT_CREATEWND */
    const int nc = send_msg(h, WM_NCCREATE, 0, (LPARAM)&cs) != 0;
    if (nc && IsWindow(h)) { nc_calc(h, FALSE); deliver_sent(); }
    if (slot < 7) unborn[slot] = NULL;
    if (!nc) { SYS(NtDestroyWindow, h); return NULL; }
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
    if (!(style & WS_CHILD)) wnd_icon_changed(h);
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
    int n = list_windows(h, kids, 256);
    for (int i = 0; i < n; i++) if (IsWindow(kids[i])) send_destroy(kids[i]);
}
static void send_ncdestroy(HWND h)
{
    HWND kids[256];
    int n = list_windows(h, kids, 256);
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
        int n = list_windows(0, tops, 256);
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
/* WM_NCCALCSIZE: the program may give its client area another place than the standard frame leaves (DefWindowProc) */
void nc_calc(HWND h, BOOL full)
{
    struct { RECT r[3]; WINDOWPOS_ *pos; } p;
    WINDOWPOS_ wp = { h, NULL, 0, 0, 0, 0, 0x27 };         /* NOSIZE | NOMOVE | NOZORDER | FRAMECHANGED */
    RECT w, c;
    if (!SYS(NtGetRect, h, 1, &w)) return;
    HWND par = ((LONG)SYS(NtGetLong, h, KA((s64)-16), 4) & WS_CHILD) ? (HWND)SYS(NtQuery, Q_GETPARENT, h) : NULL;
    if (par) SYS(NtMapPoints, 0, par, &w, 2);
    p.r[0] = p.r[1] = p.r[2] = w; p.pos = &wp;
    wp.x = w.left; wp.y = w.top; wp.cx = w.right - w.left; wp.cy = w.bottom - w.top;
    send_msg(h, WM_NCCALCSIZE, full, (LPARAM)&p);
    c = p.r[0];
    int v[4] = { c.left - w.left, c.top - w.top, w.right - c.right, w.bottom - c.bottom };
    if (w.right - w.left < 1 || w.bottom - w.top < 1) return;             /* a window without a size: ask again when it has one */
    SYS(NtUserMisc, UM_NCINSETS, h, 1, v);
}
static BOOL WINAPI SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    wnd_info i;
    if (!(flags & 0x400) && winfo(h, &i) && i.tid == my_tid()) {          /* not SWP_NOSENDCHANGING */
        WINDOWPOS_ p = { h, after, x, y, cx, cy, flags };
        if (flags & 3) {                                   /* what does not change is filled in, as on Windows */
            RECT q;
            SYS(NtGetRect, h, 1, &q);
            if ((i.style & WS_CHILD) && i.parent) SYS(NtMapPoints, 0, i.parent, &q, 2);
            if (flags & 2) { p.x = q.left; p.y = q.top; }
            if (flags & 1) { p.cx = q.right - q.left; p.cy = q.bottom - q.top; }
        }
        send_msg(h, 0x46, 0, (LPARAM)&p);                  /* WM_WINDOWPOSCHANGING */
        after = p.after; x = p.x; y = p.y; cx = p.cx; cy = p.cy; flags = p.flags;
    }
    if (flags & 0x20) nc_calc(h, TRUE);
    BOOL r = (BOOL)SYS(NtSetWindowPos, h, after, KA((u32)x) | KA((u32)y) << 32, KA((u32)cx) | KA((u32)cy) << 32, flags);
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
static HWND WINAPI GetTopWindow(HWND h) { if (h) return GetWindow(h, 5); HWND t[1]; return list_windows(0, t, 1) ? t[0] : NULL; }
static HWND GetDesktopWindow_(void) { return (HWND)SYS(NtQuery, Q_DESKTOP, 0); }
static HWND WINAPI GetDesktopWindow(void) { return GetDesktopWindow_(); }
static HWND WINAPI GetDlgItem(HWND h, int id) { return (HWND)SYS(NtQuery, Q_GETDLGITEM, h, KA((u32)id)); }
static int WINAPI GetDlgCtrlID(HWND h) { return (int)SYS(NtQuery, Q_GETDLGCTRLID, h); }
static HWND WINAPI WindowFromPoint(POINT p) { return (HWND)SYS(NtQuery, Q_FROMPOINT, 0, KA((u32)p.x) | KA((u32)p.y) << 32); }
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
    int n = list_windows(h, kids, 256);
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
    int n = list_windows(0, t, 256);
    for (int i = 0; i < n; i++) if (IsWindow(t[i]) && !fn(t[i], lp)) return FALSE;
    return TRUE;
}
static BOOL WINAPI EnumThreadWindows(DWORD tid, WNDENUMPROC fn, LPARAM lp)
{
    HWND t[256];
    int n = list_windows(0, t, 256);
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

BOOL WINAPI AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex)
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
int WINAPI GetSystemMetrics(int i) { return (int)SYS(NtMetrics, 0, i); }
static int WINAPI GetSystemMetricsForDpi(int i, UINT dpi) { (void)dpi; return GetSystemMetrics(i); }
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
static LONG_PTR WINAPI GetWindowLongPtrW(HWND h, int i) { return (LONG_PTR)SYS(NtGetLong, h, KA((s64)i), LONGSIZE(i)); }
static LONG_PTR WINAPI SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { LONG_PTR r = (LONG_PTR)SYS(NtSetLong, h, KA((s64)i), v, LONGSIZE(i), 1); deliver_sent(); return r; }
static LONG_PTR WINAPI SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { LONG_PTR r = (LONG_PTR)SYS(NtSetLong, h, KA((s64)i), v, LONGSIZE(i), 0); deliver_sent(); return r; }
static LONG WINAPI GetWindowLongW(HWND h, int i) { return (LONG)SYS(NtGetLong, h, KA((s64)i), 4); }
static LONG WINAPI SetWindowLongW(HWND h, int i, LONG v) { return (LONG)SYS(NtSetLong, h, KA((s64)i), KA((s64)v), 4, 1); }
static LONG WINAPI SetWindowLongA(HWND h, int i, LONG v) { return (LONG)SYS(NtSetLong, h, KA((s64)i), KA((s64)v), 4, 0); }
static WORD WINAPI GetWindowWord(HWND h, int i) { return (WORD)SYS(NtGetLong, h, KA((s64)i), 4); }

static BOOL WINAPI SetPropW(HWND h, const wchar *n, HANDLE v) { return (BOOL)SYS(NtProp, 0, h, n, v); }
static HANDLE WINAPI GetPropW(HWND h, const wchar *n) { return (HANDLE)SYS(NtProp, 1, h, n); }
static HANDLE WINAPI RemovePropW(HWND h, const wchar *n) { return (HANDLE)SYS(NtProp, 2, h, n); }
static BOOL WINAPI SetPropA(HWND h, const char *n, HANDLE v) { wchar w[32]; if (IS_INTRES(n)) return SetPropW(h, (const wchar *)n, v); a2w(n, w, 32); return SetPropW(h, w, v); }
static HANDLE WINAPI GetPropA(HWND h, const char *n) { wchar w[32]; if (IS_INTRES(n)) return GetPropW(h, (const wchar *)n); a2w(n, w, 32); return GetPropW(h, w); }
static HANDLE WINAPI RemovePropA(HWND h, const char *n) { wchar w[32]; if (IS_INTRES(n)) return RemovePropW(h, (const wchar *)n); a2w(n, w, 32); return RemovePropW(h, w); }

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
static void erase_now(HWND h);
BOOL WINAPI InvalidateRect(HWND h, const RECT *r, BOOL erase) { return (BOOL)SYS(NtInvalidate, 0, h, r, erase != 0); }
static BOOL WINAPI ValidateRect(HWND h, const RECT *r) { return (BOOL)SYS(NtInvalidate, 1, h, r); }
static BOOL WINAPI InvalidateRgn(HWND h, HRGN rgn, BOOL erase) { return (BOOL)SYS(NtRegion, RG_REDRAW, h, rgn, erase ? 5 : 1); }       /* RDW_INVALIDATE | RDW_ERASE */
static BOOL WINAPI ValidateRgn(HWND h, HRGN rgn) { return (BOOL)SYS(NtRegion, RG_REDRAW, h, rgn, 8); }
static BOOL WINAPI GetUpdateRect(HWND h, RECT *r, BOOL erase) { if (erase) erase_now(h); return (BOOL)SYS(NtInvalidate, 2, h, r); }
static int WINAPI GetUpdateRgn(HWND h, HRGN rgn, BOOL erase) { if (erase) erase_now(h); return (int)SYS(NtRegion, RG_UPDATE, h, rgn); }
static int WINAPI ExcludeUpdateRgn(HDC dc, HWND h)
{
    HRGN g = (HRGN)SYS(NtRegion, RG_FROMRECTS, 0, 0);
    SYS(NtRegion, RG_UPDATE, h, g);
    const int r = (int)SYS(NtRegion, RG_EXTSELECT, dc, g, 4);
    SYS(NtDeleteObject, g);
    return r;
}
static int WINAPI SetWindowRgn(HWND h, HRGN rgn, BOOL redraw)
{
    if (!SYS(NtRegion, RG_SETWINDOW, h, rgn, redraw)) return 0;
    if (rgn) SYS(NtDeleteObject, rgn);                     /* the system owns it now; the kernel keeps a copy */
    return 1;
}
static int WINAPI GetWindowRgn(HWND h, HRGN rgn) { return (int)SYS(NtRegion, RG_GETWINDOW, h, rgn); }

static void erase_now(HWND h)                             /* WM_ERASEBKGND for the update region, which stays invalid */
{
    RECT r;
    if (!SYS(NtInvalidate, 2, h, &r)) return;
    HRGN g = (HRGN)SYS(NtRegion, RG_FROMRECTS, 0, 0);
    PAINTSTRUCT ps;
    SYS(NtRegion, RG_UPDATE, h, g);
    HDC dc = (HDC)SYS(NtBeginPaint, h, &ps);
    int again = 0;
    if (dc && ps.fErase) again = !send_msg(h, WM_ERASEBKGND, (WPARAM)dc, 0);
    SYS(NtEndPaint, h, &ps);
    SYS(NtRegion, RG_REDRAW, h, g, again ? 0x45 : 0x41);   /* RDW_NOCHILDREN */
    SYS(NtDeleteObject, g);
}
/* this thread's ctl_paint_into calls, innermost first: a free place in our TEB (after the CRT's) */
typedef struct paint_into { struct paint_into *up; HWND h; HDC dc; } paint_into;
#define PAINT_INTO (*(paint_into **)(teb() + ON64(0x1910, 0x1010)))
LRESULT ctl_paint_into(WNDPROC p, HWND h, HDC dc)
{
    paint_into me = { PAINT_INTO, h, dc };
    const int saved = (int)SYS(NtSaveRestoreDC, dc, 0);
    HGDIOBJ f = (HGDIOBJ)send_msg(h, WM_GETFONT, 0, 0);
    if (f) SelectObject(dc, f);
    PAINT_INTO = &me;
    const LRESULT r = p(h, WM_PAINT, 0, 0);
    PAINT_INTO = me.up;
    if (saved) SYS(NtSaveRestoreDC, dc, 1, KA((s64)saved));
    return r;
}
HDC WINAPI BeginPaint(HWND h, PAINTSTRUCT *ps)
{
    if (!ps) return NULL;
    if (PAINT_INTO && PAINT_INTO->h == h) { memset(ps, 0, sizeof *ps); ps->hdc = PAINT_INTO->dc; GetClientRect(h, &ps->rcPaint); return ps->hdc; }
    HDC dc = (HDC)SYS(NtBeginPaint, h, ps);
    if (dc && ps->fErase) ps->fErase = send_msg(h, WM_ERASEBKGND, (WPARAM)dc, 0) ? FALSE : TRUE;
    return dc;
}
BOOL WINAPI EndPaint(HWND h, const PAINTSTRUCT *ps) { if (ps && PAINT_INTO && PAINT_INTO->h == h && PAINT_INTO->dc == ps->hdc) return TRUE; return ps && (BOOL)SYS(NtEndPaint, h, ps); }

static BOOL WINAPI UpdateWindow(HWND h)
{
    if (!IsWindow(h)) return FALSE;
    if (SYS(NtInvalidate, 2, h, NULL) && IsWindowVisible(h)) send_msg(h, WM_PAINT, 0, 0);
    return TRUE;
}
#define RDW_INVALIDATE 1
#define RDW_INTERNALPAINT 2
#define RDW_ERASE 4
#define RDW_VALIDATE 8
#define RDW_NOINTERNALPAINT 0x10
#define RDW_ALLCHILDREN 0x80
#define RDW_UPDATENOW 0x100
#define RDW_ERASENOW 0x200
static BOOL WINAPI RedrawWindow(HWND h, const RECT *r, HRGN rgn, UINT flags)
{
    if (!h || h == GetDesktopWindow_()) { if (flags & RDW_INVALIDATE) return InvalidateRect(NULL, NULL, TRUE); return TRUE; }
    if (!IsWindow(h)) return FALSE;
    if (flags & (RDW_INVALIDATE | RDW_VALIDATE | RDW_INTERNALPAINT | RDW_NOINTERNALPAINT)) {
        HRGN t = !rgn && r ? (HRGN)SYS(NtRegion, RG_FROMRECTS, r, 1) : NULL;
        SYS(NtRegion, RG_REDRAW, h, t ? t : rgn, flags);
        if (t) SYS(NtDeleteObject, t);
    }
    if ((flags & RDW_ERASENOW) && !(flags & RDW_UPDATENOW)) erase_now(h);
    if (flags & RDW_UPDATENOW) {
        UpdateWindow(h);
        if (flags & RDW_ALLCHILDREN) {
            HWND kids[256];
            int n = list_windows(h, kids, 256);
            for (int i = 0; i < n; i++) RedrawWindow(kids[i], NULL, NULL, flags & (RDW_UPDATENOW | RDW_ALLCHILDREN));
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
        if (r == GM_MSG) { if (!msg_taken(m, 1)) continue; clip_fix_message(m); return m->message != WM_QUIT; }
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
        if (r == GM_MSG && !msg_taken(m, (flags & PM_REMOVE) != 0)) { if (!(flags & PM_REMOVE)) SYS(NtUserMisc, UM_DISCARD, m->hwnd, m->message, m->message); continue; }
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
void WINAPI PostQuitMessage(int code) { SYS(NtPostMessage, 0, WM_QUIT, KA((s64)code), 0, 2); }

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
    (void)fl;
    LRESULT r = 0;
    wnd_info i;
    if (res) *res = 0;
    if (h == (HWND)0xFFFF) {                               /* HWND_BROADCAST: each top-level window gets that long */
        HWND t[256];
        int n = list_windows(0, t, 256);
        for (int k = 0; k < n; k++) if (winfo(t[k], &i)) { if (i.tid == my_tid()) send_msg(t[k], msg, wp, lp); else send_wait(t[k], &i, msg, wp, lp, ms ? ms : 1, &r); }
        return 1;
    }
    if (!winfo(h, &i)) { TEB_LAST_ERROR(teb()) = 1400; return 0; }
    if (i.tid == my_tid()) r = send_msg(h, msg, wp, lp);
    else if (!send_wait(h, &i, msg, wp, lp, ms ? ms : 1, &r)) return 0;
    if (res) *res = (ULONG_PTR)r;
    return 1;
}
static BOOL WINAPI SendNotifyMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp)      /* another thread's window: not waited for */
{
    wnd_info i;
    if (h == (HWND)0xFFFF) { HWND t[256]; int n = list_windows(0, t, 256); for (int k = 0; k < n; k++) SendNotifyMessageW(t[k], msg, wp, lp); return TRUE; }
    if (!winfo(h, &i)) { TEB_LAST_ERROR(teb()) = 1400; return FALSE; }
    if (i.tid == my_tid()) { send_msg(h, msg, wp, lp); return TRUE; }
    return posted(SYS(NtPostMessage, h, msg, wp, lp, 3));
}
static HCURSOR WINAPI SetCursor(HCURSOR c);
static LRESULT WINAPI CallWindowProcW(WNDPROC proc, HWND h, UINT msg, WPARAM wp, LPARAM lp) { return proc ? proc(h, msg, wp, lp) : 0; }
static DWORD WINAPI GetMessageTime(void) { return (DWORD)SYS(NtMsgInfo, 0); }
static DWORD WINAPI GetMessagePos(void) { return (DWORD)SYS(NtMsgInfo, 1); }
static BOOL WINAPI InSendMessage(void) { return get_handling() != 0; }
static DWORD WINAPI InSendMessageEx(void *p) { (void)p; return get_handling() ? 1 : 0; }        /* ISMEX_SEND */
static DWORD WINAPI GetQueueStatus(UINT flags)
{
    const DWORD now = (DWORD)SYS(NtUserMisc, UM_QSTATUS) & flags;       /* "new since the last call" is not kept apart from "there" */
    return now | now << 16;
}
static BOOL WINAPI GetInputState(void) { return GetQueueStatus(5) != 0; }                       /* QS_KEY | QS_MOUSEBUTTON */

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

static int *alt_alone(void) { return (int *)(teb() + ON64(0x1918, 0x1018)); }          /* Alt went down and nothing else since: its release opens the menu bar */
LRESULT WINAPI DefWindowProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        if (cs && cs->lpszName && !IS_INTRES(cs->lpszName)) SYS(NtText, 1, h, cs->lpszName);
        return TRUE;
    }
    case WM_NCHITTEST: return (LRESULT)(s64)SYS(NtHitTest, h, KA((s64)(short)(lp & 0xFFFF)), KA((s64)(short)(lp >> 16)));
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
    case WM_NCCALCSIZE: {                                            /* the standard frame, title bar, menu bar and scroll bars */
        if (!lp) return 0;
        RECT *r = (RECT *)lp;
        int l, t, rr, b;
        const UINT st = (UINT)SYS(NtGetLong, h, KA((s64)-16), 4);
        nc_metrics(st, (UINT)SYS(NtGetLong, h, KA((s64)-20), 4), (st & WS_CHILD) != 0, &l, &t, &rr, &b);
        if (!(st & WS_CHILD) && (st & WS_CAPTION) == WS_CAPTION && menu_has_bar(h)) t += MENUBAR_H;
        r->left += l; r->top += t; r->right -= rr; r->bottom -= b;
        return 0;
    }
    case WM_NCPAINT: SYS(NtUserMisc, UM_NCPAINT, h); return 0;
    case WM_NCLBUTTONDOWN:
        if (wp == HTCAPTION) { send_msg(h, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, lp); return 0; }
        if (wp >= HTLEFT && wp <= HTBOTTOMRIGHT) { send_msg(h, WM_SYSCOMMAND, SC_SIZE | (wp - HTLEFT + 1), lp); return 0; }
        if (wp == HTCLOSE || wp == HTMINBUTTON || wp == HTMAXBUTTON) return 0;      /* the program's own buttons: on the release */
        if (wp == HTMENU) menu_nc_click(h, lp);
        else if (wp == HTVSCROLL || wp == HTHSCROLL) sb_nc_click(h, (int)wp, lp);    /* controls2.c */
        return 0;
    case WM_SYSCOMMAND:
        switch (wp & 0xFFF0) {
        case SC_CLOSE: send_msg(h, WM_CLOSE, 0, 0); return 0;
        case SC_MINIMIZE: ShowWindow(h, SW_MINIMIZE); return 0;
        case SC_MAXIMIZE: ShowWindow(h, SW_SHOWMAXIMIZED); return 0;
        case SC_RESTORE: ShowWindow(h, SW_RESTORE); return 0;
        case SC_MOVE: SYS(NtUserMisc, UM_MOVESIZE, h, HTCAPTION); deliver_sent(); return 0;
        case 0xF100: { HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); if (lp != ' ') menu_key(t ? t : h, (wchar)lp); return 0; }         /* SC_KEYMENU */
        case SC_SIZE: if (wp & 15) SYS(NtUserMisc, UM_MOVESIZE, h, HTLEFT + (wp & 15) - 1); deliver_sent(); return 0;
        }
        return 0;
    case WM_SYSCHAR: if (wp > ' ') { HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); send_msg(t ? t : h, WM_SYSCOMMAND, 0xF100, (LPARAM)wp); } return 0;
    case WM_KEYDOWN: *alt_alone() = 0; if (wp == 0x79) { HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); send_msg(t ? t : h, WM_SYSCOMMAND, 0xF100, 0); } return 0;        /* F10 */
    case WM_SYSKEYUP: case WM_KEYUP: if (wp == VK_MENU && *alt_alone()) { *alt_alone() = 0; HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); send_msg(t ? t : h, WM_SYSCOMMAND, 0xF100, 0); } return 0;
    case WM_SYSKEYDOWN:
        if (wp != VK_MENU) *alt_alone() = 0; else if (!(lp & 1 << 30)) *alt_alone() = 1;
        if (wp == VK_F4) { HWND t = (HWND)SYS(NtQuery, Q_GETANCESTOR, h); send_msg(t, WM_SYSCOMMAND, SC_CLOSE, 0); }
        return 0;
    case WM_SETTEXT: return (LRESULT)SYS(NtText, 1, h, lp ? (const wchar *)lp : (const wchar *)L"");
    case WM_GETTEXT: return (LRESULT)SYS(NtText, 0, h, (wchar *)lp, wp);
    case WM_GETTEXTLENGTH: return (LRESULT)SYS(NtText, 2, h);
    case WM_SETFONT: SYS(NtSetLong, h, KA((s64)GWLP_PORTALS_FONT), wp, 8, 1); if (lp) InvalidateRect(h, NULL, TRUE); return 0;
    case WM_GETFONT: return (LRESULT)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_FONT), 8);
    case WM_SETICON: {                                               /* 0 small, 1 big: both are kept; the title bar shows the small one if there is one */
        LRESULT old;
        if (wp == 1) { old = (LRESULT)GetPropW(h, big_icon); if (lp) SetPropW(h, big_icon, (HANDLE)lp); else RemovePropW(h, big_icon); }
        else old = (LRESULT)SYS(NtSetLong, h, KA((s64)GWLP_PORTALS_ICON), lp, 8, 1);
        wnd_icon_changed(h);
        return old;
    }
    case WM_GETICON: return wp == 1 ? (LRESULT)GetPropW(h, big_icon) : (LRESULT)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_ICON), 8);
    case WM_ACTIVATE:
        if ((wp & 0xFFFF) != WA_INACTIVE && !IsIconic(h)) {
            HWND f = GetFocus();
            if (!f || (f != h && !IsChild(h, f))) SetFocus(h);
        }
        return 0;
    case WM_NCACTIVATE: return TRUE;
    case WM_MOUSEACTIVATE: return 1;
    case WM_SETCURSOR: {
        wnd_info i;
        const int ht = (short)(lp & 0xFFFF);
        if (!winfo(h, &i)) return FALSE;
        if ((i.style & WS_CHILD) && i.parent) { wnd_info p; if (winfo(i.parent, &p) && p.tid == my_tid() && send_msg(i.parent, WM_SETCURSOR, wp, lp)) return TRUE; }
        if (ht == HTCLIENT) {                              /* the class's pointer of the window the mouse is in */
            HCURSOR c = (HCURSOR)GetClassLongPtrW((HWND)wp, -12);
            if (!c) return FALSE;
            SetCursor(c);
            return TRUE;
        }
        if ((i.style & WS_CHILD) && ht != HTVSCROLL && ht != HTHSCROLL) return FALSE;
        SetCursor((HCURSOR)(ULONG_PTR)(CURSOR_TAG | (ht == HTLEFT || ht == HTRIGHT ? 32644 : ht == HTTOP || ht == HTBOTTOM ? 32645 : ht == HTTOPLEFT || ht == HTBOTTOMRIGHT ? 32642 : ht == HTTOPRIGHT || ht == HTBOTTOMLEFT ? 32643 : 32512)));
        return TRUE;
    }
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
/* The controls of a dialog in tab order; those inside a WS_EX_CONTROLPARENT window count as the dialog's own. */
static int dlg_kids(HWND p, HWND *out, int n, int max, int depth)
{
    HWND k[256];
    const int c = list_windows(p, k, 256);
    for (int i = 0; i < c && n < max; i++) {
        wnd_info w;
        if (!winfo(k[i], &w)) continue;
        if (w.exstyle & 0x10000 && depth < 8) { if (w.style & WS_VISIBLE && !(w.style & WS_DISABLED)) n = dlg_kids(k[i], out, n, max, depth + 1); }
        else out[n++] = k[i];
    }
    return n;
}
static int dlg_usable(HWND h, wnd_info *w) { return winfo(h, w) && w->style & WS_VISIBLE && !(w->style & WS_DISABLED); }
static UINT dlg_code(HWND h, MSG *m) { return h ? (UINT)send_msg(h, 0x87, m ? m->wParam : 0, (LPARAM)m) : 0; }     /* WM_GETDLGCODE */
static void dlg_focus(HWND h)
{
    SetFocus(h);
    if (dlg_code(h, NULL) & 8) send_msg(h, 0xB1, 0, -1);     /* DLGC_HASSETSEL: a text field is selected whole */
}
static HWND dlg_next(HWND dlg, HWND from, int back, int group)
{
    HWND k[512];
    wnd_info w;
    const int n = dlg_kids(dlg, k, 0, 512, 0);
    int cur = -1;
    for (int i = 0; i < n; i++) if (k[i] == from || (from && IsChild(k[i], from))) { cur = i; break; }
    if (group && cur >= 0) {                                  /* from the WS_GROUP before to the one after */
        int a = cur, z = cur + 1;
        while (a > 0 && !(winfo(k[a], &w) && w.style & WS_GROUP)) a--;
        while (z < n && !(winfo(k[z], &w) && w.style & WS_GROUP)) z++;
        for (int i = 1; i <= z - a; i++) { const int j = a + (cur - a + (back ? z - a - i : i)) % (z - a); if (dlg_usable(k[j], &w) && !(dlg_code(k[j], NULL) & 0x100)) return k[j]; }
        return from;
    }
    for (int i = 1; i <= n; i++) { const int j = cur < 0 ? (back ? n - i : i - 1) : (cur + (back ? n - i : i)) % n; if (dlg_usable(k[j], &w) && w.style & WS_TABSTOP) return k[j]; }
    return NULL;
}
static HWND WINAPI GetNextDlgTabItem(HWND dlg, HWND from, BOOL back) { return dlg_next(dlg, from, back != 0, 0); }
static HWND WINAPI GetNextDlgGroupItem(HWND dlg, HWND from, BOOL back) { return dlg_next(dlg, from, back != 0, 1); }
static int dlg_mnemonic(HWND dlg, wchar c)
{
    HWND k[512], hit = NULL;
    const int n = dlg_kids(dlg, k, 0, 512, 0);
    int cur = 0;
    const HWND f = GetFocus();
    if (c >= 'a' && c <= 'z') c = (wchar)(c - 32);
    for (int i = 0; i < n; i++) if (k[i] == f) cur = i + 1;     /* several with the same letter: one after the other */
    for (int i = 0; i < n && !hit; i++) {
        const int j = (cur + i) % n;
        wchar t[256];
        wnd_info w;
        if (!dlg_usable(k[j], &w)) continue;
        const UINT code = dlg_code(k[j], NULL);
        if (code & 0x80 && !(code & 0x100)) continue;         /* it takes characters itself: its text is not a label */
        if ((code & 0x100) && is_class_w(k[j], "STATIC") && w.style & 0x80) continue;                    /* SS_NOPREFIX */
        t[0] = 0; SYS(NtText, 0, k[j], t, 256);
        for (int x = 0; t[x]; x++) if (t[x] == '&') { if (t[x + 1] == '&') { x++; continue; } const wchar q = t[x + 1] >= 'a' && t[x + 1] <= 'z' ? (wchar)(t[x + 1] - 32) : t[x + 1]; if (q == c && c) hit = k[j]; break; }
        if (hit) {
            if (code & 0x30) { SetFocus(hit); send_msg(hit, 0xF5, 0, 0); }                                  /* a push button: BM_CLICK */
            else if (code & 0x2040) { SetFocus(hit); send_msg(hit, 0xF5, 0, 0); }                          /* check box, radio button */
            else { for (int y = j + 1; y < n; y++) if (dlg_usable(k[y], &w) && !(dlg_code(k[y], NULL) & 0x100)) { dlg_focus(k[y]); break; } }        /* a label or group: the control after it */
        }
    }
    return hit != NULL;
}
static BOOL WINAPI IsDialogMessageW(HWND dlg, MSG *m)
{
    if (!m || !IsWindow(dlg)) return FALSE;
    if (m->hwnd != dlg && !IsChild(dlg, m->hwnd)) return FALSE;
    for (wnd_info i, p; winfo(dlg, &i) && i.style & 0x400 && i.style & WS_CHILD && i.parent && is_class_w(i.parent, "#32770") && winfo(i.parent, &p); ) dlg = i.parent;      /* a page (DS_CONTROL) in a dialog: Tab, Enter and the underlined letters belong to the whole */
    const HWND f = m->hwnd == dlg ? NULL : m->hwnd;
    if (m->message == WM_KEYDOWN) {
        const UINT code = dlg_code(f, m);
        wnd_info w;
        if (!(code & 4)) switch (m->wParam) {                 /* DLGC_WANTALLKEYS (= DLGC_WANTMESSAGE) */
        case VK_TAB:
            if (!(code & 2) && !(SYS(NtKeyState, 0, VK_CONTROL) & 0x8000)) { const HWND to = dlg_next(dlg, GetFocus(), (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0, 0); if (to) dlg_focus(to); return TRUE; }
            break;
        case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
            if (!(code & 1) && f) {
                const HWND to = dlg_next(dlg, f, m->wParam == VK_LEFT || m->wParam == VK_UP, 1);
                if (to && to != f) { dlg_focus(to); if (dlg_code(to, NULL) & 0x40 && winfo(to, &w) && (w.style & 0xF) == 9) send_msg(to, 0xF5, 0, 0); }          /* an automatic radio button is chosen as well */
                return TRUE;
            }
            break;
        case VK_RETURN: case VK_ESCAPE: case 3: {             /* 3: VK_CANCEL */
            if (m->wParam == VK_RETURN && f && is_class_w(f, "EDIT") && winfo(f, &w) && (w.style & 4) && (w.style & 0x1000)) break;            /* ES_WANTRETURN */
            int id = m->wParam == VK_RETURN ? 0 : 2;
            HWND b = NULL;
            if (!id && code & 0x30 && winfo(f, &w)) { id = (int)(u16)w.id; b = f; }                          /* the button with the focus */
            if (!id) { const LRESULT d = send_msg(dlg, 0x400, 0, 0); if ((u32)d >> 16 == 0x534B) id = (int)(d & 0xFFFF); }       /* DM_GETDEFID */
            HWND k[512];
            const int n = dlg_kids(dlg, k, 0, 512, 0);
            for (int i = 0; i < n && !b; i++) if (winfo(k[i], &w) && (id ? (u16)w.id == (u16)id && dlg_code(k[i], NULL) & 0x30 : (dlg_code(k[i], NULL) & 0x10) != 0)) { b = k[i]; id = (int)(u16)w.id; }
            if (b && winfo(b, &w) && w.style & WS_DISABLED) return TRUE;
            send_msg(dlg, WM_COMMAND, (WPARAM)(u16)(id ? id : 1), (LPARAM)b);
            return TRUE;
        }
        }
    }
    if (m->message == WM_SYSCHAR && m->wParam != ' ' && dlg_mnemonic(dlg, (wchar)m->wParam)) return TRUE;
    if (m->message == WM_CHAR && m->wParam > ' ' && f && !(dlg_code(f, m) & 0x84) && dlg_mnemonic(dlg, (wchar)m->wParam)) return TRUE;       /* the letter alone will do where nothing is typed */
    TranslateMessage(m);
    DispatchMessageW(m);
    return TRUE;
}

/* ==== keyboard, mouse, cursor, caret ======================================= */
static short WINAPI GetKeyState(int vk) { return (short)SYS(NtKeyState, 0, vk); }
static short WINAPI GetAsyncKeyState(int vk) { return (short)SYS(NtKeyState, 1, vk); }
static BOOL WINAPI GetKeyboardState(BYTE *k) { return (BOOL)SYS(NtKeyState, 2, 0, k); }
static BOOL WINAPI GetCursorPos(POINT *p) { return p && (BOOL)SYS(NtCursor, 1, 0, p); }
static BOOL WINAPI SetCursorPos(int x, int y) { return (BOOL)SYS(NtUserMisc, UM_SETCURSORPOS, KA((s64)x), KA((s64)y)); }
static int WINAPI ShowCursor(BOOL show) { return (int)SYS(NtCursor, 2, show != 0); }
static UINT WINAPI GetDoubleClickTime(void) { return 500; }
/* MessageBeep: a short generated tone per kind (core/win32/winmm, system call 0x1C07, asynchronous) */
GUI_SYSCALL(NtPortalsMessageBeep, 0x1C07);
static BOOL WINAPI MessageBeep(UINT t) { SYS(NtPortalsMessageBeep, t, 0, 3); return TRUE; }
/* Scan codes (set 1) of the US keyboard: codes 0..0x58, and the ones after an E0 */
static const u8 sc_vk[0x59] = { 0, 0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, 8, 9, 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD, 13, 0xA2, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0,
    0xA0, 0xDC, 'Z', 'X', 'C', 'V', 'B', 'N', 'M', 0xBC, 0xBE, 0xBF, 0xA1, 0x6A, 0xA4, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x24, 0x26, 0x21, 0x6D, 0x25, 0x0C, 0x27, 0x6B, 0x23, 0x28, 0x22, 0x2D, 0x2E, 0, 0, 0xE2, 0x7A, 0x7B };
static const u8 e0_vk[][2] = { { 0x1C, 13 }, { 0x1D, 0xA3 }, { 0x35, 0x6F }, { 0x37, 0x2C }, { 0x38, 0xA5 }, { 0x46, 3 }, { 0x47, 0x24 }, { 0x48, 0x26 }, { 0x49, 0x21 }, { 0x4B, 0x25 }, { 0x4D, 0x27 }, { 0x4F, 0x23 }, { 0x50, 0x28 }, { 0x51, 0x22 }, { 0x52, 0x2D }, { 0x53, 0x2E }, { 0x5B, 0x5B }, { 0x5C, 0x5C }, { 0x5D, 0x5D },
    { 0x20, 0xAD }, { 0x2E, 0xAE }, { 0x30, 0xAF }, { 0x19, 0xB0 }, { 0x10, 0xB1 }, { 0x24, 0xB2 }, { 0x22, 0xB3 } };
UINT us_map_key(UINT code, UINT type)                         /* the keys that are the same in every layout, for win32/nls/user/keys.c */
{
    if (type == 1 || type == 3) {                             /* MAPVK_VSC_TO_VK; _EX tells left from right */
        UINT vk = code < 0x59 ? sc_vk[code] : 0;
        if ((code & 0xFF00) == 0xE000 && type == 3) for (unsigned i = 0; i < sizeof e0_vk / 2; i++) if (e0_vk[i][0] == (code & 0xFF)) vk = e0_vk[i][1];
        if (type == 1 && code >= 0x5B && code <= 0x5D) vk = code;
        if (type == 1 && vk >= 0xA0 && vk <= 0xA5) vk = 0x10 + (vk - 0xA0) / 2;
        return vk;
    }
    if (type == 0 || type == 4) {                             /* MAPVK_VK_TO_VSC; _EX adds the E0 */
        if (code >= 0x10 && code <= 0x12) code = 0xA0 + (code - 0x10) * 2;
        for (unsigned i = 0; i < sizeof e0_vk / 2; i++) if (e0_vk[i][1] == code && code != 13) return (type == 4 ? 0xE000u : 0) | e0_vk[i][0];
        for (UINT i = 1; i < 0x59; i++) if (sc_vk[i] == code) return i;
        return code >= 0x60 && code <= 0x69 ? (UINT)"\x52\x4F\x50\x51\x4B\x4C\x4D\x47\x48\x49"[code - 0x60] : code == 0x6E ? 0x53 : 0;       /* the number pad with NumLock */
    }
    if (type == 2) {                                          /* MAPVK_VK_TO_CHAR: without Shift; letters in capitals */
        static const char oem[] = ";=,-./`", br[] = "[\\]'";
        if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ' || code == 8 || code == 9 || code == 13 || code == 27) return code;
        if (code >= 0xBA && code <= 0xC0) return (UINT)oem[code - 0xBA];
        if (code >= 0xDB && code <= 0xDE) return (UINT)br[code - 0xDB];
        if (code >= 0x60 && code <= 0x69) return code - 0x30;
        if (code >= 0x6A && code <= 0x6F) return (UINT)"*+\0-./"[code - 0x6A];
        return code == 0xE2 ? '\\' : 0;
    }
    return 0;
}

/* LoadCursor, LoadIcon, LoadImage, DestroyIcon/Cursor: image.c (icons and cursors from resources) */
static HCURSOR cur_cursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512);
static HCURSOR WINAPI SetCursor(HCURSOR c)
{
    HCURSOR old = cur_cursor;
    cur_cursor = c;
    if (c && uicon_is(c)) {                                /* a picture: the kernel shows it */
        static HCURSOR shown;
        if (c != shown || c != old) {
            int w, hh, hx, hy;
            u32 *px = uicon_cursor(c, &w, &hh, &hx, &hy);
            if (px) SYS(NtUserMisc, UM_CURSORIMAGE, px, w, hh, (u32)hx | (u32)hy << 16);
            proc_free(px);
            shown = c;
        }
    } else SYS(NtCursor, 0, c);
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
        else if (*f == 'I') { f++; if (f[0] == '3' && f[1] == '2') f += 2; else if (f[0] == '6' && f[1] == '4') { l64 = 1; f += 2; } else l64 = ON64(1, 0); }      /* the size of a pointer: %Id, %Ix */
        else if (*f == 'l') { f++; if (*f == 'l') { l64 = 1; f++; } }
        char c = (char)*f++;
        char tmp[512];
        tmp[0] = 0;
        switch (c) {
        case 's': case 'S': {
            if (k == 1 && !narrow && c == 's') {                /* plain %s: as long as it is, no conversion */
                const wchar *s = va_arg(ap, const wchar *);
                if (!s) s = (const wchar *)L"(null)";
                for (; *s && n < max - 1; s++) out[n++] = *s;
                continue;
            }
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
    E(AdjustWindowRect), E(AdjustWindowRectEx), 
    E(BeginPaint), E(BringWindowToTop), { "CallWindowProcA", (void *)CallWindowProcW }, E(CallWindowProcW),
    E(CharLowerA), E(CharLowerW), E(CharNextA), E(CharNextW), E(CharPrevA), E(CharPrevW), E(CharUpperA), E(CharUpperW),
    E(CheckDlgButton), E(CheckRadioButton), E(ChildWindowFromPoint), E(ClientToScreen),
    E(CloseWindow), E(CopyRect), E(CreateCaret), 
    E(CreateWindowExA), E(CreateWindowExW), E(DefWindowProcA),
    E(DefWindowProcW), E(DestroyCaret), E(DestroyWindow),
    E(DispatchMessageA), E(DispatchMessageW), E(DrawEdge), E(DrawFocusRect), E(DrawIcon), E(DrawIconEx),
    E(DrawTextA), E(DrawTextExW), E(DrawTextW), E(EnableWindow), E(EndPaint),
    E(EnumChildWindows), E(EnumThreadWindows), E(EnumWindows), E(EqualRect), E(FillRect), E(FindWindowA),
    E(FindWindowW), E(FrameRect), E(GetActiveWindow), E(GetAncestor), E(GetAsyncKeyState),
    E(GetCapture), E(GetCaretBlinkTime), E(GetCaretPos), E(GetClassInfoA), E(GetClassInfoExA), E(GetClassInfoExW), E(GetClassInfoW),
    E(GetClassLongPtrW), { "GetClassLongPtrA", (void *)GetClassLongPtrW }, { "GetClassLongW", (void *)GetClassLongPtrW },
    E(GetClassNameA), E(GetClassNameW), E(GetClientRect), E(GetCursor), E(GetCursorPos), E(GetDC), E(GetDCEx),
    E(GetDesktopWindow), E(GetDlgCtrlID), E(GetDlgItem), E(GetDlgItemInt), E(GetDlgItemTextA), E(GetDlgItemTextW),
    E(GetDoubleClickTime), E(GetFocus), E(GetForegroundWindow),
    E(GetInputState), E(GetKeyState), E(GetKeyboardState), E(GetMessageA), E(GetMessagePos),
    E(GetMessageTime), E(GetMessageW), 
    E(GetParent), E(GetPropA), E(GetPropW), E(GetQueueStatus), E(GetSysColor),
    E(GetSysColorBrush), E(GetSystemMetrics), E(GetSystemMetricsForDpi), E(GetTopWindow),
    E(GetUpdateRect), E(GetWindow), E(GetWindowDC), { "GetWindowLongA", (void *)GetWindowLongW },
    { "GetWindowLongPtrA", (void *)GetWindowLongPtrW }, E(GetWindowLongPtrW), E(GetWindowLongW), E(GetWindowRect),
    E(GetWindowTextA), { "GetWindowTextLengthA", (void *)GetWindowTextLengthW }, E(GetWindowTextLengthW),
    E(GetWindowTextW), E(GetWindowThreadProcessId), E(GetWindowWord), E(HideCaret), E(InSendMessage), E(InSendMessageEx), E(ReplyMessage), E(GetUpdateRgn), E(ExcludeUpdateRgn), E(SetWindowRgn), E(GetWindowRgn),
    E(InflateRect), E(IntersectRect), E(InvalidateRect), E(InvalidateRgn), E(InvertRect), E(IsCharAlphaNumericW),
    E(IsCharAlphaW), E(IsCharLowerW), E(IsCharUpperW), E(IsChild),
    { "IsDialogMessage", (void *)IsDialogMessageW }, { "IsDialogMessageA", (void *)IsDialogMessageW }, E(IsDialogMessageW), E(GetNextDlgTabItem), E(GetNextDlgGroupItem),
    E(IsDlgButtonChecked), E(IsIconic), E(IsRectEmpty), E(IsWindow), E(IsWindowEnabled), E(IsWindowVisible),
    E(IsZoomed), E(KillTimer), 
    E(MapWindowPoints), E(MessageBeep), E(MessageBoxA), E(MessageBoxExA), E(MessageBoxExW), E(MessageBoxIndirectW),
    E(MessageBoxW), E(MoveWindow), E(MsgWaitForMultipleObjects),
    E(MsgWaitForMultipleObjectsEx), E(OffsetRect), E(OpenIcon), E(PeekMessageA), E(PeekMessageW),
    { "PostMessageA", (void *)PostMessageW }, E(PostMessageW), E(PostQuitMessage),
    { "PostThreadMessageA", (void *)PostThreadMessageW }, E(PostThreadMessageW), E(PtInRect), E(RedrawWindow),
    E(RegisterClassA), E(RegisterClassExA), E(RegisterClassExW), E(RegisterClassW), E(ReleaseCapture), E(ReleaseDC),
    E(RemovePropA), E(RemovePropW), E(ScreenToClient), E(ScrollWindow), E(ScrollWindowEx), E(SendDlgItemMessageA),
    E(SendDlgItemMessageW), E(SendMessageA), { "SendMessageTimeoutA", (void *)SendMessageTimeoutW },
    E(SendMessageTimeoutW), E(SendMessageW), { "SendNotifyMessageA", (void *)SendNotifyMessageW }, E(SendNotifyMessageW),
    E(SetActiveWindow), E(SetCapture), E(SetCaretPos), E(SetClassLongPtrW), { "SetClassLongW", (void *)SetClassLongPtrW },
    E(SetCursor), E(SetCursorPos), E(SetDlgItemInt), E(SetDlgItemTextA), E(SetDlgItemTextW), E(SetFocus),
    E(SetForegroundWindow), E(SetPropA),
    E(SetPropW), E(SetRect), E(SetRectEmpty), E(SetTimer), E(SetWindowLongA), E(SetWindowLongPtrA),
    E(SetWindowLongPtrW), E(SetWindowLongW), E(SetWindowPos), E(SetWindowTextA), E(SetWindowTextW), E(ShowCaret),
    E(ShowCursor), E(ShowWindow), E(ShowWindowAsync), E(SubtractRect), 
    E(TranslateMessage), E(UnionRect), E(UnregisterClassA),
    E(UnregisterClassW), E(UpdateWindow), E(ValidateRect), E(ValidateRgn), E(WaitMessage),
    E(WindowFromPoint), E(wsprintfA), E(wsprintfW), E(wvsprintfA), E(wvsprintfW),
    /* display settings (display.c) */
    E(ChangeDisplaySettingsA), E(ChangeDisplaySettingsExA), E(ChangeDisplaySettingsExW), E(ChangeDisplaySettingsW),
    E(EnumDisplayDevicesA), E(EnumDisplayDevicesW), E(EnumDisplaySettingsA), E(EnumDisplaySettingsExA),
    E(EnumDisplaySettingsExW), E(EnumDisplaySettingsW),
    { NULL, NULL }
};
USER_DLL(user32, "user32.dll", user32_exports);
