/*
 * winmore.c - user32: what GetMessage does with a mouse message before the program sees it (WM_NCHITTEST, WM_SETCURSOR,
 * WM_PARENTNOTIFY), hooks inside the program, DPI (every screen has 96), monitors, SystemParametersInfo, layered windows
 * with their own pixels, pointer position, clipping and pictures, mouse tracking, DeferWindowPos; touch, pen,
 * gestures, DDE and MDI answer that they are not there.
 */
#include "u.h"
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void *u32f(const char *n) { return find_export(find_dll("user32.dll"), n); }
#define W(name, ...) static __typeof__(__VA_ARGS__) name##_; if (!name##_) name##_ = (__VA_ARGS__)u32f(#name)
#define E_INVALIDARG_ ((int)0x80070057)
static LONG style_of(HWND h) { return (LONG)SYS(NtGetLong, h, KA((s64)-16), 4); }
static LONG exstyle_of(HWND h) { return (LONG)SYS(NtGetLong, h, KA((s64)-20), 4); }

/* ==== hooks: of the threads of this program (another program's are refused in ../../logon/user/logonapi.c) ======== */
typedef LRESULT (WINAPI *HOOKPROC_)(int, WPARAM, LPARAM);
typedef struct hook { struct hook *next; int type; u32 tid; HOOKPROC_ fn; int dead, busy; } hook;
static hook *hooks;                                        /* the newest first */
static ulock_t hook_lock;
static struct { u32 tid; hook *at; } running[32];          /* which hook a thread is in: CallNextHookEx goes on from there */

void *hook_install(int type, void *fn, u32 tid)
{
    /* WH_MSGFILTER -1, WH_KEYBOARD 2, WH_GETMESSAGE 3, WH_CALLWNDPROC 4, WH_CBT 5, WH_MOUSE 7. The low-level and the journal hooks need every program's input */
    if (!fn) { set_err(1427); return NULL; }               /* ERROR_INVALID_HOOK_FILTER */
    if (!tid || !(type == -1 || type == 2 || type == 3 || type == 4 || type == 5 || type == 7)) { set_err(50); return NULL; }
    hook *h = proc_alloc(sizeof *h);
    if (!h) { set_err(8); return NULL; }
    memset(h, 0, sizeof *h);
    h->type = type; h->tid = tid; h->fn = (HOOKPROC_)fn;
    ulock(&hook_lock); h->next = hooks; hooks = h; uunlock(&hook_lock);
    return h;
}
BOOL hook_remove(void *id)
{
    int ok = 0;
    ulock(&hook_lock);
    for (hook **pp = &hooks; *pp; pp = &(*pp)->next) if (*pp == id && !(*pp)->dead) {
        hook *h = *pp;
        ok = 1; h->dead = 1;
        if (!h->busy) { *pp = h->next; proc_free(h); }
        break;
    }
    uunlock(&hook_lock);
    if (!ok) set_err(1404);                                /* ERROR_INVALID_HOOK_HANDLE */
    return ok;
}
static hook *hook_next(hook *from, int type)               /* lock held */
{
    const u32 t = current_tid_u();
    for (hook *h = from; h; h = h->next) if (!h->dead && h->type == type && h->tid == t) return h;
    return NULL;
}
static LRESULT hook_run(hook *h, int code, WPARAM wp, LPARAM lp)       /* h->busy is counted already */
{
    const u32 t = current_tid_u();
    int k = -1;
    hook *before = NULL;
    ulock(&hook_lock);
    for (int i = 0; i < 32; i++) { if (running[i].tid == t) { k = i; before = running[i].at; break; } if (!running[i].tid && k < 0) k = i; }
    if (k >= 0) { running[k].tid = t; running[k].at = h; }
    uunlock(&hook_lock);
    const LRESULT r = h->fn(code, wp, lp);
    ulock(&hook_lock);
    if (k >= 0) { running[k].at = before; if (!before) running[k].tid = 0; }
    if (!--h->busy && h->dead) { for (hook **pp = &hooks; *pp; pp = &(*pp)->next) if (*pp == h) { *pp = h->next; break; } proc_free(h); }
    uunlock(&hook_lock);
    return r;
}
static LRESULT hook_call(int type, int code, WPARAM wp, LPARAM lp)
{
    if (!hooks) return 0;
    ulock(&hook_lock);
    hook *h = hook_next(hooks, type);
    if (h) h->busy++;
    uunlock(&hook_lock);
    return h ? hook_run(h, code, wp, lp) : 0;
}
LRESULT hook_call_next(int code, WPARAM wp, LPARAM lp)
{
    const u32 t = current_tid_u();
    hook *h = NULL;
    ulock(&hook_lock);
    for (int i = 0; i < 32; i++) if (running[i].tid == t && running[i].at) { h = hook_next(running[i].at->next, running[i].at->type); break; }
    if (h) h->busy++;
    uunlock(&hook_lock);
    return h ? hook_run(h, code, wp, lp) : 0;
}
void hook_send(HWND h, UINT msg, WPARAM wp, LPARAM lp) { struct { LPARAM lp; WPARAM wp; UINT msg; HWND h; } c = { lp, wp, msg, h }; if (hooks) hook_call(4, 0, 0, (LPARAM)&c); }
LRESULT hook_cbt(int code, WPARAM wp, LPARAM lp) { return hook_call(5, code, wp, lp); }
int hook_msgfilter(int code, MSG *m) { return hook_call(-1, code, 0, (LPARAM)m) != 0; }
static BOOL WINAPI CallMsgFilterW(MSG *m, int code) { return hook_msgfilter(code, m); }

/* ==== a mouse message on its way to the program ================================================================== */
static int mouse_msg(MSG *m)
{
    HWND h = m->hwnd;
    const int down = m->message == WM_LBUTTONDOWN || m->message == WM_RBUTTONDOWN || m->message == WM_MBUTTONDOWN || m->message == 0x20B;
    if (!h || m->message == WM_MOUSEWHEEL || m->message == 0x20E) return 1;
    int ht = HTCLIENT;
    if (!SYS(NtFocus, FOC_GETCAPTURE, 0)) {
        POINT s = m->pt;
        if (m->message != WM_MOUSEMOVE) { s.x = (short)(m->lParam & 0xFFFF); s.y = (short)(m->lParam >> 16); SYS(NtMapPoints, h, 0, &s, 1); }
        const LPARAM sp = (LPARAM)((u32)(u16)s.x | (u32)(u16)s.y << 16);
        for (int tries = 0; tries < 32; tries++) {
            ht = (int)send_msg(h, WM_NCHITTEST, 0, sp);
            if (ht != HTTRANSPARENT) break;
            HWND n = h, par = GetParent(h);                /* the next window of this thread below it, then the parent */
            if (!(style_of(h) & WS_CHILD)) return 1;
            while ((n = (HWND)SYS(NtQuery, Q_GETWINDOW, n, 2)) != NULL) {
                RECT r;
                if ((style_of(n) & WS_VISIBLE) && SYS(NtGetRect, n, 1, &r) && s.x >= r.left && s.y >= r.top && s.x < r.right && s.y < r.bottom) break;
            }
            h = n ? n : par;
            if (!h) return 0;
        }
        if (!IsWindow(h)) return 0;
        if (h != m->hwnd) { POINT c = s; SYS(NtMapPoints, 0, h, &c, 1); m->hwnd = h; m->lParam = (LPARAM)((u32)(u16)c.x | (u32)(u16)c.y << 16); }
        if (down) {                                        /* WM_PARENTNOTIFY goes up to the top */
            HWND p[32];
            u64 w[32];
            const int n = wide_list((int)SYS(NtUserMisc, UM_PARENTS, h, w, 32), w, p, 32);
            for (int i = 1; i < n && !(exstyle_of(p[i - 1]) & 4); i++) { POINT c = s; SYS(NtMapPoints, 0, p[i], &c, 1); send_msg(p[i], 0x210, m->message, (LPARAM)((u32)(u16)c.x | (u32)(u16)c.y << 16)); }
        }
        send_msg(h, WM_SETCURSOR, (WPARAM)h, (LPARAM)((u32)(u16)ht | (u32)m->message << 16));
        if (ht != HTCLIENT) {                              /* the program says it is part of the frame */
            if (ht == HTNOWHERE || ht == HTERROR) return 1;
            m->message = m->message - WM_MOUSEMOVE + WM_NCMOUSEMOVE; m->wParam = (WPARAM)(s64)ht; m->lParam = sp;
        }
    }
    struct { POINT pt; HWND h; UINT ht; ULONG_PTR extra; } hs = { m->pt, m->hwnd, (UINT)ht, 0 };
    return !(hooks && hook_call(7, 0, m->message, (LPARAM)&hs));
}
int msg_taken(MSG *m, int remove)
{
    const UINT was = m->message;
    if (hooks && was >= WM_KEYDOWN && was <= WM_SYSKEYUP && was != WM_CHAR && was != 0x103 && hook_call(2, remove ? 0 : 3, m->wParam, m->lParam)) return 0;
    if (remove && was >= WM_MOUSEFIRST && was <= WM_MOUSELAST && !mouse_msg(m)) return 0;
    if (hooks) hook_call(3, 0, (WPARAM)(remove != 0), (LPARAM)m);
    return 1;
}

/* ==== DPI: 96 on every screen ===================================================================================== */
#define DPI_UNAWARE ((HANDLE)(LONG_PTR)-1)
static HANDLE dpi_ctx = (HANDLE)(LONG_PTR)-1;
static int dpi_set;
static HANDLE norm(HANDLE c) { const LONG_PTR v = (LONG_PTR)c; return v >= -5 && v <= -1 ? c : v == 0x6010 ? (HANDLE)(LONG_PTR)-1 : v == 0x9011 ? (HANDLE)(LONG_PTR)-2 : v == 0x12 ? (HANDLE)(LONG_PTR)-3 : v == 0x22 ? (HANDLE)(LONG_PTR)-4 : NULL; }
static BOOL WINAPI IsValidDpiAwarenessContext(HANDLE c) { return norm(c) != NULL; }
static BOOL WINAPI AreDpiAwarenessContextsEqual(HANDLE a, HANDLE b) { return norm(a) && norm(a) == norm(b); }
static BOOL WINAPI SetProcessDpiAwarenessContext(HANDLE c)
{
    c = norm(c);
    if (!c) { set_err(87); return FALSE; }
    if (dpi_set) { set_err(5); return FALSE; }
    dpi_set = 1; dpi_ctx = c;
    return TRUE;
}
static BOOL WINAPI SetProcessDPIAware(void) { if (!dpi_set) { dpi_set = 1; dpi_ctx = (HANDLE)(LONG_PTR)-2; } return TRUE; }
static BOOL WINAPI IsProcessDPIAware(void) { return dpi_ctx != DPI_UNAWARE && dpi_ctx != (HANDLE)(LONG_PTR)-5; }
static int WINAPI SetProcessDpiAwareness(int a) { if (a < 0 || a > 2) return E_INVALIDARG_; if (dpi_set) return (int)0x80070005; dpi_set = 1; dpi_ctx = (HANDLE)(LONG_PTR)(-1 - a); return 0; }
static int WINAPI GetProcessDpiAwareness(HANDLE p, int *a) { (void)p; if (!a) return E_INVALIDARG_; const LONG_PTR v = (LONG_PTR)dpi_ctx; *a = v == -2 ? 1 : v == -3 || v == -4 ? 2 : 0; return 0; }
static struct { u32 tid; HANDLE c; } tctx[64];
static HANDLE WINAPI GetThreadDpiAwarenessContext(void) { const u32 t = current_tid_u(); for (int i = 0; i < 64; i++) if (tctx[i].tid == t) return tctx[i].c; return dpi_ctx; }
static HANDLE WINAPI SetThreadDpiAwarenessContext(HANDLE c)
{
    HANDLE old = GetThreadDpiAwarenessContext();
    c = norm(c);
    if (!c) { set_err(87); return NULL; }
    const u32 t = current_tid_u();
    int f = -1;
    for (int i = 0; i < 64; i++) { if (tctx[i].tid == t) { f = i; break; } if (!tctx[i].tid && f < 0) f = i; }
    if (f >= 0) { tctx[f].tid = c == dpi_ctx ? 0 : t; tctx[f].c = c; }
    return old;
}
static HANDLE WINAPI GetWindowDpiAwarenessContext(HWND h) { return IsWindow(h) ? dpi_ctx : NULL; }
static int WINAPI GetAwarenessFromDpiAwarenessContext(HANDLE c) { const LONG_PTR v = (LONG_PTR)norm(c); return v == -1 || v == -5 ? 0 : v == -2 ? 1 : v ? 2 : -1; }
static UINT WINAPI GetDpiForWindow(HWND h) { return IsWindow(h) ? 96 : 0; }
static UINT WINAPI GetDpiForSystem(void) { return 96; }
static UINT WINAPI GetSystemDpiForProcess(HANDLE p) { (void)p; return 96; }
static int WINAPI GetDpiForMonitor(HANDLE m, int t, UINT *x, UINT *y) { if (m != (HANDLE)0x10020 || t < 0 || t > 2 || !x || !y) return E_INVALIDARG_; *x = *y = 96; return 0; }
static int WINAPI GetScaleFactorForMonitor(HANDLE m, int *s) { if (m != (HANDLE)0x10020 || !s) return E_INVALIDARG_; *s = 100; return 0; }
static BOOL WINAPI dpi_yes(HWND h) { return IsWindow(h); }                 /* EnableNonClientDpiScaling, LogicalToPhysicalPoint... */
static int WINAPI GetSystemMetricsForDpi(int i, UINT dpi) { const int v = GetSystemMetrics(i); return dpi && dpi != 96 && (i == 2 || i == 3 || i == 4 || i == 11 || i == 12 || i == 15 || i == 30 || i == 31 || i == 49 || i == 50) ? (int)((UINT)v * dpi / 96) : v; }
BOOL WINAPI AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex);
static BOOL WINAPI AdjustWindowRectExForDpi(RECT *r, DWORD style, BOOL menu, DWORD ex, UINT dpi) { (void)dpi; return AdjustWindowRectEx(r, style, menu, ex); }        /* the frame does not grow with the DPI */

/* ==== monitors: one, the whole screen ============================================================================= */
#define MON ((HANDLE)0x10020)
static BOOL mon_info(HANDLE mon, void *mi, int ansi)
{
    u32 *p = mi;
    if (mon != MON || !p || p[0] < 40) { set_err(p ? 1461 : 87); return FALSE; }        /* ERROR_INVALID_MONITOR_HANDLE */
    p[1] = 0; p[2] = 0; p[3] = (u32)GetSystemMetrics(0); p[4] = (u32)GetSystemMetrics(1);
    SYS(NtMetrics, 1, 0, &p[5]);
    p[9] = 1;                                              /* MONITORINFOF_PRIMARY */
    if (p[0] >= (ansi ? 72u : 104u)) {
        static const char name[] = "\\\\.\\DISPLAY1";
        if (ansi) { memset(p + 10, 0, 32); memcpy(p + 10, name, sizeof name); } else a2w(name, (wchar *)(p + 10), 32);
    }
    return TRUE;
}
static BOOL WINAPI GetMonitorInfoW(HANDLE m, void *mi) { return mon_info(m, mi, 0); }
static BOOL WINAPI GetMonitorInfoA(HANDLE m, void *mi) { return mon_info(m, mi, 1); }
static HANDLE WINAPI MonitorFromRect(const RECT *r, DWORD f) { return f || (r && r->left < GetSystemMetrics(0) && r->top < GetSystemMetrics(1) && r->right > 0 && r->bottom > 0) ? MON : NULL; }        /* flags: MONITOR_DEFAULTTONULL 0 */
static HANDLE WINAPI MonitorFromPoint(POINT p, DWORD f) { const RECT r = { p.x, p.y, p.x + 1, p.y + 1 }; return MonitorFromRect(&r, f); }
static HANDLE WINAPI MonitorFromWindow(HWND h, DWORD f) { RECT r; if (!SYS(NtGetRect, h, 1, &r)) return f ? MON : NULL; return MonitorFromRect(&r, f); }
typedef BOOL (WINAPI *MONPROC)(HANDLE, HDC, RECT *, LPARAM);
static BOOL WINAPI EnumDisplayMonitors(HDC dc, const RECT *clip, MONPROC fn, LPARAM lp)
{
    RECT r = { 0, 0, GetSystemMetrics(0), GetSystemMetrics(1) };
    if (!fn) { set_err(87); return FALSE; }
    if (clip && !dc) {
        if (clip->left > r.left) r.left = clip->left;
        if (clip->top > r.top) r.top = clip->top;
        if (clip->right < r.right) r.right = clip->right;
        if (clip->bottom < r.bottom) r.bottom = clip->bottom;
        if (r.left >= r.right || r.top >= r.bottom) return TRUE;
        r.left = r.top = 0; r.right = GetSystemMetrics(0); r.bottom = GetSystemMetrics(1);
    }
    return fn(MON, dc, &r, lp);
}
static LONG WINAPI dc_none(void) { return 50; }            /* GetDisplayConfigBufferSizes, QueryDisplayConfig...: ERROR_NOT_SUPPORTED */

/* ==== SystemParametersInfo ======================================================================================== */
static void ui_font(LOGFONTW *f, int weight)
{
    memset(f, 0, sizeof *f);
    f->lfHeight = -12; f->lfWeight = weight; f->lfCharSet = 1; f->lfQuality = 5; a2w("Segoe UI", f->lfFaceName, 32);
}
static u32 *put_font(u32 *o, int ansi)
{
    LOGFONTW w;
    ui_font(&w, 400);
    if (!ansi) { memcpy(o, &w, sizeof w); return o + sizeof w / 4; }
    LOGFONTA a;
    memcpy(&a, &w, 28);
    memset(a.lfFaceName, 0, 32); strcpy(a.lfFaceName, "Segoe UI");
    memcpy(o, &a, sizeof a);
    return o + sizeof a / 4;
}
static BOOL spi(UINT act, UINT p1, void *pv, UINT ini, int ansi)
{
    static int dbl = 500, wheel = 3;
    switch (act) {
    case 0x30: return pv && (BOOL)SYS(NtMetrics, 1, 0, pv);                         /* SPI_GETWORKAREA */
    case 0x2F: { BOOL r = (BOOL)spi_set_work_area(pv); deliver_sent(); return r; }  /* SPI_SETWORKAREA (the shell; shellapi.c) */
    case 0x29: {                                                                    /* SPI_GETNONCLIENTMETRICS */
        u32 *o = pv;
        const u32 full = ansi ? 344 : 504;
        if (!o || (o[0] != full && o[0] != full - 4)) { set_err(87); return FALSE; }
        const u32 size = o[0];
        *++o = 1; *++o = 17; *++o = 17; *++o = 46; *++o = CAPTION_H - 1;
        o = put_font(o + 1, ansi);
        *o++ = 22; *o++ = 22;
        o = put_font(o, ansi);
        *o++ = 19; *o++ = MENUBAR_H;
        o = put_font(o, ansi); o = put_font(o, ansi); o = put_font(o, ansi);         /* menu, status bar, message box */
        if (size == full) *o = 0;
        return TRUE;
    }
    case 0x1F: { if (!pv || p1 < (ansi ? sizeof(LOGFONTA) : sizeof(LOGFONTW))) { set_err(87); return FALSE; } put_font(pv, ansi); return TRUE; }        /* SPI_GETICONTITLELOGFONT */
    case 0x2D: { u32 *o = pv; if (!o) return FALSE; o[1] = 75; o[2] = 75; o[3] = 1; put_font(o + 4, ansi); return TRUE; }                          /* SPI_GETICONMETRICS */
    case 0x68: case 0x6C: if (pv) *(UINT *)pv = (UINT)wheel; return pv != NULL;      /* SPI_GETWHEELSCROLLLINES, SPI_GETWHEELSCROLLCHARS */
    case 0x69: wheel = (int)p1; return TRUE;
    case 0x20: dbl = (int)p1; (void)dbl; return TRUE;                               /* SPI_SETDOUBLECLICKTIME */
    case 0x62: case 0x64: if (pv) *(UINT *)pv = 4; return pv != NULL;                /* SPI_GETMOUSEHOVERWIDTH, HEIGHT */
    case 0x66: if (pv) *(UINT *)pv = 400; return pv != NULL;                         /* SPI_GETMOUSEHOVERTIME */
    case 0x6A: if (pv) *(UINT *)pv = 400; return pv != NULL;                         /* SPI_GETMENUSHOWDELAY */
    case 0x0A: case 0x16: if (pv) *(UINT *)pv = act == 0x0A ? 31 : 1; return pv != NULL;                /* SPI_GETKEYBOARDSPEED, SPI_GETKEYBOARDDELAY */
    case 0x70: if (pv) *(UINT *)pv = 10; return pv != NULL;                          /* SPI_GETMOUSESPEED */
    case 0x03: if (pv) { int *m = pv; m[0] = 6; m[1] = 10; m[2] = 1; } return pv != NULL;                /* SPI_GETMOUSE */
    case 0x4A: case 0x1012: case 0x1022: case 0x4B: case 0x26: if (pv) *(UINT *)pv = act == 0x4B ? 0 : 1; return pv != NULL;            /* font smoothing, hot tracking, flat menus, SPI_GETDRAGFULLWINDOWS */
    case 0x200A: if (pv) *(UINT *)pv = 1; return pv != NULL;                         /* SPI_GETFONTSMOOTHINGTYPE: standard (no ClearType) */
    case 0x2004: case 0x2006: if (pv) *(UINT *)pv = 1; return pv != NULL;            /* SPI_GETCARETWIDTH.. */
    case 0x2000: if (pv) *(UINT *)pv = 0; return pv != NULL;                         /* SPI_GETFOREGROUNDLOCKTIMEOUT */
    case 0x100A: case 0x1002: case 0x1004: case 0x1006: case 0x1008: case 0x100E: case 0x1010: case 0x1014: case 0x1016: case 0x1018: case 0x1024: case 0x103E: case 0x1042: case 0x1043:
    case 0x46: case 0x5E: case 0x10: case 0x72: case 0x1000: if (pv) *(UINT *)pv = act == 0x100A; return pv != NULL;                       /* effects are off; SPI_GETKEYBOARDCUES on; no screen reader, no screen saver */
    case 0x48: if (pv) { u32 *a = pv; a[1] = 0; } return pv != NULL;                 /* SPI_GETANIMATION */
    case 0x42: if (pv) { u32 *a = pv; const u32 n = a[0]; memset(a, 0, n < 16 ? n : 16); a[0] = n; } return pv != NULL;                    /* SPI_GETHIGHCONTRAST: off */
    case 0x32: case 0x34: case 0x3A: case 0x38: case 0x3C: if (pv) { u32 *a = pv; a[1] = 0; } return pv != NULL;                          /* filter keys, toggle keys, sticky keys, mouse keys... */
    case 0x73: { if (!pv) return FALSE; memset(pv, 0, ansi ? 1 : 2); return TRUE; }  /* SPI_GETDESKWALLPAPER */
    }
    (void)ini;
    set_err(87);
    return FALSE;
}
static BOOL WINAPI SystemParametersInfoW(UINT a, UINT p, void *v, UINT i) { return spi(a, p, v, i, 0); }
static BOOL WINAPI SystemParametersInfoA(UINT a, UINT p, void *v, UINT i) { return spi(a, p, v, i, 1); }
static BOOL WINAPI SystemParametersInfoForDpi(UINT a, UINT p, void *v, UINT i, UINT dpi)
{
    BOOL r = spi(a, p, v, i, 0);
    if (r && dpi && dpi != 96 && a == 0x29) for (int k = 0; k < 5; k++) { static const int at[5] = { 24, 124, 224, 316, 408 }; LONG *h = (LONG *)((u8 *)v + at[k]); *h = -(LONG)((UINT)-*h * dpi / 96); }
    return r;
}

/* ==== layered windows ============================================================================================= */
typedef struct { DWORD cb; HDC dst; const POINT *pt; const SIZE *sz; HDC src; const POINT *spt; COLORREF key; const void *bf; DWORD fl; const RECT *dirty; } ULWINFO;
static BOOL ulw(HWND h, const POINT *pt, const SIZE *sz, HDC src, const POINT *spt, COLORREF key, const void *bf, DWORD fl)
{
    ulw_args a = { h, src, pt, spt, sz, key, bf ? *(const u32 *)bf : 0x01FF0000u, fl, NULL };
    if (!SYS(NtUserMisc, UM_ULW, &a)) { set_err(87); return FALSE; }
    deliver_sent();
    return TRUE;
}
static BOOL WINAPI UpdateLayeredWindow(HWND h, HDC dst, const POINT *pt, const SIZE *sz, HDC src, const POINT *spt, COLORREF key, const void *bf, DWORD fl) { (void)dst; return ulw(h, pt, sz, src, spt, key, bf, fl); }
static BOOL WINAPI UpdateLayeredWindowIndirect(HWND h, const ULWINFO *u) { if (!u || u->cb < sizeof *u - 8) { set_err(87); return FALSE; } return ulw(h, u->pt, u->sz, u->src, u->spt, u->key, u->bf, u->fl & 7); }

/* ==== the pointer ================================================================================================== */
static BOOL WINAPI ClipCursor(const RECT *r) { return (BOOL)SYS(NtUserMisc, UM_CLIPCURSOR, 0, r); }
static BOOL WINAPI GetClipCursor(RECT *r) { return r && (BOOL)SYS(NtUserMisc, UM_CLIPCURSOR, 1, r); }
typedef struct { DWORD cb, flags; HCURSOR c; POINT pt; } CURSORINFO_;
static BOOL WINAPI GetCursorInfo(CURSORINFO_ *ci)
{
    W(GetCursor, HCURSOR (WINAPI *)(void));
    if (!ci || ci->cb != sizeof *ci) { set_err(87); return FALSE; }
    ci->flags = (DWORD)SYS(NtUserMisc, UM_CURSORINFO, &ci->pt) & 1;
    ci->c = GetCursor_();
    return TRUE;
}
static HCURSOR WINAPI CreateCursor(HINSTANCE in, int hx, int hy, int w, int h, const u8 *and_, const u8 *xor_)
{
    (void)in;
    if (w <= 0 || h <= 0 || w > 256 || h > 256 || !and_ || !xor_) { set_err(87); return NULL; }
    const int row = (w + 15) / 16 * 2;
    const size_t n = 4 + 40 + (size_t)w * (size_t)h * 4;
    u8 *d = proc_alloc(n);
    if (!d) return NULL;
    memset(d, 0, n);
    ((u16 *)d)[0] = (u16)hx; ((u16 *)d)[1] = (u16)hy;
    BITMAPINFOHEADER *bh = (BITMAPINFOHEADER *)(d + 4);
    bh->biSize = 40; bh->biWidth = w; bh->biHeight = 2 * h; bh->biPlanes = 1; bh->biBitCount = 32;
    u32 *px = (u32 *)(d + 44);
    int any = 0;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        const int a = and_[y * row + x / 8] >> (7 - x % 8) & 1, o = xor_[y * row + x / 8] >> (7 - x % 8) & 1;
        px[(h - 1 - y) * w + x] = a ? o ? 0xFF000000u : 0 : o ? 0xFFFFFFFFu : 0xFF000000u;          /* "invert the screen" is drawn black */
        any |= !a || o;
    }
    if (!any) px[0] = 0x01000000u;                         /* nothing to see (a hidden pointer): keep the decoder on the alpha channel */
    W(CreateIconFromResourceEx, HICON (WINAPI *)(const u8 *, DWORD, BOOL, DWORD, int, int, UINT));
    HCURSOR r = CreateIconFromResourceEx_(d, (DWORD)n, FALSE, 0x30000, 0, 0, 0);
    proc_free(d);
    return r;
}

/* ==== mouse tracking: WM_MOUSELEAVE comes by itself; WM_MOUSEHOVER by a timer ======================================= */
typedef struct { DWORD cb, flags; HWND h; DWORD hover; } TME_;
static struct { HWND h; POINT p; } hov;
static void WINAPI hover_tick(HWND h, UINT m, UINT_PTR id, DWORD t)
{
    (void)m; (void)t;
    POINT p;
    SYS(NtCursor, 1, 0, &p);
    if (hov.h != h) { SYS(NtTimer, 1, h, id); return; }
    if (p.x - hov.p.x > 2 || hov.p.x - p.x > 2 || p.y - hov.p.y > 2 || hov.p.y - p.y > 2) { hov.p = p; return; }
    SYS(NtTimer, 1, h, id);
    hov.h = NULL;
    if ((HWND)SYS(NtQuery, Q_FROMPOINT, 0, KA((u32)p.x) | KA((u32)p.y) << 32) != h) return;
    SYS(NtMapPoints, 0, h, &p, 1);
    PostMessageW(h, 0x2A1, 0, (LPARAM)((u32)(u16)p.x | (u32)(u16)p.y << 16));
}
static BOOL WINAPI TrackMouseEvent(TME_ *t)
{
    if (!t || t->cb != sizeof *t) { set_err(87); return FALSE; }
    if (t->flags & 0x40000000) { t->flags = hov.h ? 1 : 0; t->h = hov.h; return TRUE; }                    /* TME_QUERY */
    if (!IsWindow(t->h)) { set_err(1400); return FALSE; }
    if (t->flags & 1) {                                    /* TME_HOVER */
        if (t->flags & 0x80000000u) { if (hov.h == t->h) hov.h = NULL; }
        else { hov.h = t->h; SYS(NtCursor, 1, 0, &hov.p); SYS(NtTimer, 0, t->h, 0xFFF0, t->hover && t->hover != 0xFFFFFFFF ? t->hover : 400, hover_tick); }
    }
    return TRUE;
}
static int WINAPI GetMouseMovePointsEx(UINT cb, void *in, void *out, int n, DWORD res) { (void)cb; (void)in; (void)out; (void)n; (void)res; set_err(1171); return -1; }        /* ERROR_POINT_NOT_FOUND: no history */
static void WINAPI mouse_event(DWORD f, DWORD x, DWORD y, DWORD data, ULONG_PTR extra)
{
    W(SendInput, UINT (WINAPI *)(UINT, void *, int));
    struct { u32 type; PAD64(pad) s32 dx, dy; u32 data, flags, time; PAD64(pad2) uptr extra; } in = { .dx = (s32)x, .dy = (s32)y, .data = data, .flags = f, .extra = extra };
    SendInput_(1, &in, sizeof in);
}

/* ==== DeferWindowPos ================================================================================================ */
typedef struct { u32 magic; int n, cap; struct { HWND h, after; int x, y, cx, cy; UINT fl; } *e; } dwp;
static HANDLE WINAPI BeginDeferWindowPos(int n)
{
    dwp *d = proc_alloc(sizeof *d);
    if (!d || n < 0) { proc_free(d); set_err(87); return NULL; }
    d->magic = 0x50574444; d->n = 0; d->cap = n > 8 ? n : 8;
    d->e = proc_alloc((size_t)d->cap * sizeof *d->e);
    if (!d->e) { proc_free(d); set_err(8); return NULL; }
    return (void *)d;
}
static HANDLE WINAPI DeferWindowPos(HANDLE hd, HWND h, HWND after, int x, int y, int cx, int cy, UINT fl)
{
    dwp *d = (void *)hd;
    if (!d || d->magic != 0x50574444) { set_err(1405); return NULL; }              /* ERROR_INVALID_DWP_HANDLE */
    if (!IsWindow(h)) { set_err(1400); return NULL; }
    if (d->n == d->cap) { void *p = proc_realloc(d->e, (size_t)(d->cap *= 2) * sizeof *d->e); if (!p) { set_err(8); return NULL; } d->e = p; }
    d->e[d->n].h = h; d->e[d->n].after = after; d->e[d->n].x = x; d->e[d->n].y = y; d->e[d->n].cx = cx; d->e[d->n].cy = cy; d->e[d->n++].fl = fl;
    return (void *)d;
}
static BOOL WINAPI EndDeferWindowPos(HANDLE hd)
{
    dwp *d = (void *)hd;
    if (!d || d->magic != 0x50574444) { set_err(1405); return FALSE; }
    W(SetWindowPos, BOOL (WINAPI *)(HWND, HWND, int, int, int, int, UINT));
    BOOL ok = TRUE;
    for (int i = 0; i < d->n; i++) ok &= SetWindowPos_(d->e[i].h, d->e[i].after, d->e[i].x, d->e[i].y, d->e[i].cx, d->e[i].cy, d->e[i].fl);
    d->magic = 0;
    proc_free(d->e); proc_free(d);
    return ok;
}

/* ==== windows ======================================================================================================= */
static HWND WINAPI FindWindowExW(HWND par, HWND after, const wchar *cls, const wchar *title)
{
    HWND k[256];
    const int n = list_windows(par, k, 256);
    int i = 0;
    if (after) { while (i < n && k[i] != after) i++; if (i == n) return NULL; i++; }
    W(GetClassNameW, int (WINAPI *)(HWND, wchar *, int));
    for (; i < n; i++) {
        wchar c[64], t[256];
        if (cls && IS_INTRES(cls)) { if ((SYS(NtClassLong, k[i], KA((s64)-32), 0, 0) & 0xFFFF) != ((ULONG_PTR)cls & 0xFFFF)) continue; }
        else if (cls && (!GetClassNameW_(k[i], c, 64) || wicmp(c, cls))) continue;
        if (title) { t[0] = 0; SYS(NtText, 0, k[i], t, 256); if (wicmp(t, title)) continue; }
        return k[i];
    }
    return NULL;
}
static HWND WINAPI FindWindowExA(HWND p, HWND a, const char *c, const char *t)
{
    wchar *wc = c && !IS_INTRES(c) ? a2w_dup(c) : (wchar *)c, *wt = a2w_dup(t);
    HWND r = FindWindowExW(p, a, wc, wt);
    if (c && !IS_INTRES(c)) proc_free(wc);
    proc_free(wt);
    return r;
}
static HWND WINAPI ChildWindowFromPointEx(HWND h, POINT p, UINT fl)        /* CWP_SKIPINVISIBLE 1, SKIPDISABLED 2, SKIPTRANSPARENT 4 */
{
    RECT r;
    if (!GetClientRect(h, &r) || p.x < 0 || p.y < 0 || p.x >= r.right || p.y >= r.bottom) return NULL;
    for (HWND c = (HWND)SYS(NtQuery, Q_GETWINDOW, h, 5); c; c = (HWND)SYS(NtQuery, Q_GETWINDOW, c, 2)) {
        const LONG s = style_of(c);
        if (((fl & 1) && !(s & WS_VISIBLE)) || ((fl & 2) && (s & WS_DISABLED)) || ((fl & 4) && (exstyle_of(c) & WS_EX_TRANSPARENT))) continue;
        SYS(NtGetRect, c, 1, &r); SYS(NtMapPoints, 0, h, &r, 2);
        if (p.x >= r.left && p.y >= r.top && p.x < r.right && p.y < r.bottom) return c;
    }
    return h;
}
static HWND WINAPI RealChildWindowFromPoint(HWND h, POINT p) { return ChildWindowFromPointEx(h, p, 5); }
static UINT WINAPI RealGetWindowClassW(HWND h, wchar *b, UINT n) { W(GetClassNameW, int (WINAPI *)(HWND, wchar *, int)); return (UINT)GetClassNameW_(h, b, (int)n); }
static BOOL WINAPI AnimateWindow(HWND h, DWORD ms, DWORD fl) { (void)ms; if (!IsWindow(h)) { set_err(1400); return FALSE; } ShowWindow(h, fl & 0x10000 ? SW_HIDE : fl & 0x20000 ? SW_SHOW : SW_SHOWNA); return TRUE; }        /* at once: AW_HIDE, AW_ACTIVATE */
typedef struct { UINT cb; HWND h; DWORD fl; UINT n; DWORD ms; } FLASH_;
static BOOL WINAPI FlashWindowEx(const FLASH_ *f) { return f && (BOOL)SYS(NtUserMisc, UM_FLASH, f->h, f->fl != 0); }
static BOOL WINAPI FlashWindow(HWND h, BOOL inv) { return (BOOL)SYS(NtUserMisc, UM_FLASH, h, inv != 0); }
static BOOL WINAPI AttachThreadInput(DWORD a, DWORD b, BOOL on) { (void)on; if (a == b || !a || !b) { set_err(87); return FALSE; } return TRUE; }        /* focus, activation and capture are the same for all threads already */
static DWORD WINAPI GetGuiResources(HANDLE p, DWORD f) { (void)p; (void)f; return 0; }
static BOOL WINAPI yes(void) { return TRUE; }
static BOOL WINAPI no(void) { set_err(50); return FALSE; }
static LRESULT WINAPI zero(void) { return 0; }
static HANDLE WINAPI token(void) { return (HANDLE)0xD371; }                /* RegisterDeviceNotification, RegisterPowerSettingNotification: accepted; devices and power are announced to every window anyway */
static UINT_PTR WINAPI SetCoalescableTimer(HWND h, UINT_PTR id, UINT ms, TIMERPROC p, DWORD tol) { (void)tol; return (UINT_PTR)SYS(NtTimer, 0, h, id, ms, p); }
static BOOL WINAPI no_pointer(void) { set_err(87); return FALSE; }         /* there are no touch or pen pointers */
static UINT WINAPI DdeInitializeW(DWORD *inst, void *cb, DWORD cmd, DWORD r) { (void)cb; (void)cmd; (void)r; if (inst) *inst = 0; return 0x400F; }       /* DMLERR_SYS_ERROR: DDE is not there */
static BOOL WINAPI SetCaretBlinkTime(UINT ms) { (void)ms; return TRUE; }
static LONG WINAPI TabbedTextOutW(HDC dc, int x, int y, const wchar *s, int n, int nt, const int *t, int org)
{
    typedef BOOL (WINAPI *to_fn)(HDC, int, int, const wchar *, int);
    typedef BOOL (WINAPI *te_fn)(HDC, const wchar *, int, SIZE *);
    static to_fn to; static te_fn te;
    if (!to) { to = (to_fn)find_export(find_dll("gdi32.dll"), "TextOutW"); te = (te_fn)find_export(find_dll("gdi32.dll"), "GetTextExtentPoint32W"); }
    SIZE sz = { 0, 0 }, m;
    te(dc, (const wchar *)L"x", 1, &m);
    const int x0 = x, def = m.cx * 8;
    for (int i = 0; i < n; ) {
        int k = i;
        while (k < n && s[k] != '\t') k++;
        if (k > i) { to(dc, x, y, s + i, k - i); te(dc, s + i, k - i, &sz); x += sz.cx; }
        if (k < n) {
            int stop = 0, j = 0;
            for (; j < nt && t; j++) if (org + t[j] > x) { stop = org + t[j]; break; }
            if (!stop) { const int step = nt == 1 && t && t[0] > 0 ? t[0] : def; stop = org + ((x - org) / step + 1) * step; }
            x = stop; k++;
        }
        i = k;
    }
    return (LONG)((u32)(u16)(x - x0) | (u32)(u16)m.cy << 16);
}
/* DrawState: text and icons, enabled or grayed */
static BOOL WINAPI DrawStateW(HDC dc, HBRUSH br, void *fn, LPARAM ld, WPARAM wd, int x, int y, int cx, int cy, UINT fl)
{
    (void)br; (void)fn;
    const UINT type = fl & 15, dis = fl & 0x20;
    if (type == 1 || type == 2) {                          /* DST_TEXT, DST_PREFIXTEXT */
        RECT r = { x, y, x + (cx ? cx : 32000), y + (cy ? cy : 32000) };
        const COLORREF old = dis ? SetTextColor(dc, px2cref(0x8F8277)) : 0;
        const int m = SetBkMode(dc, 1);
        DrawTextW(dc, (const wchar *)ld, wd ? (int)wd : -1, &r, 0x20 | 0x100 | (type == 1 ? 0x800 : 0));
        SetBkMode(dc, m);
        if (dis) SetTextColor(dc, old);
        return TRUE;
    }
    if (type == 3) return uicon_draw(dc, x, y, (HICON)ld, cx, cy);
    set_err(50);
    return FALSE;
}

#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
/* Multiple document windows: the class MDICLIENT does not exist yet (CreateWindow of it fails); programs that only fall back on these get the plain window. */
static LRESULT WINAPI DefFrameProcW(HWND h, HWND client, UINT msg, WPARAM wp, LPARAM lp) { (void)client; return DefWindowProcW(h, msg, wp, lp); }
static BOOL WINAPI GetMenuBarInfo(HWND h, LONG obj, LONG item, void *info)              /* OBJID_MENU: item 0 is the whole bar */
{
    struct { DWORD size; RECT bar; HMENU menu; HWND popup; DWORD flags; } *m = info;
    if (!m || m->size < 48) { set_err(87); return FALSE; }
    RECT r, a;
    memset(&m->bar, 0, sizeof m->bar); m->popup = NULL; m->flags = 0;
    if (obj != -3 || !SYS(NtMenuBar, h, MB_ITEMRECT, item > 0 ? item - 1 : 0, 0, &r)) { m->menu = NULL; return obj == -3; }
    if (item <= 0) for (int i = 1; SYS(NtMenuBar, h, MB_ITEMRECT, i, 0, &a); i++) if (a.right > r.right) r.right = a.right;
    m->bar = r; m->menu = menu_bar_handle(h);
    return TRUE;
}
static const export_t winmore[] = {
    E(DefFrameProcW), S("DefFrameProcA", DefFrameProcW), S("DefMDIChildProcW", DefWindowProcW), S("DefMDIChildProcA", DefWindowProcW), E(GetMenuBarInfo),
    E(CallMsgFilterW), S("CallMsgFilterA", CallMsgFilterW),
    E(IsValidDpiAwarenessContext), E(AreDpiAwarenessContextsEqual), E(SetProcessDpiAwarenessContext), E(SetProcessDPIAware), E(IsProcessDPIAware), E(GetThreadDpiAwarenessContext), E(SetThreadDpiAwarenessContext),
    E(GetWindowDpiAwarenessContext), E(GetAwarenessFromDpiAwarenessContext), E(GetDpiForWindow), E(GetDpiForSystem), E(GetSystemDpiForProcess), S("EnableNonClientDpiScaling", dpi_yes), S("SetDialogDpiChangeBehavior", dpi_yes),
    S("LogicalToPhysicalPointForPerMonitorDPI", dpi_yes), S("PhysicalToLogicalPointForPerMonitorDPI", dpi_yes), E(GetSystemMetricsForDpi), E(AdjustWindowRectExForDpi),
    E(GetMonitorInfoW), E(GetMonitorInfoA), E(MonitorFromRect), E(MonitorFromPoint), E(MonitorFromWindow), E(EnumDisplayMonitors),
    S("GetDisplayConfigBufferSizes", dc_none), S("QueryDisplayConfig", dc_none), S("DisplayConfigGetDeviceInfo", dc_none), S("SetDisplayConfig", dc_none),
    E(SystemParametersInfoW), E(SystemParametersInfoA), E(SystemParametersInfoForDpi), E(UpdateLayeredWindow), E(UpdateLayeredWindowIndirect),
    E(ClipCursor), E(GetClipCursor), E(GetCursorInfo), E(CreateCursor), E(TrackMouseEvent), E(GetMouseMovePointsEx), E(mouse_event),
    E(BeginDeferWindowPos), E(DeferWindowPos), E(EndDeferWindowPos), E(FindWindowExW), E(FindWindowExA), E(ChildWindowFromPointEx), E(RealChildWindowFromPoint), E(RealGetWindowClassW), E(AnimateWindow),
    E(FlashWindowEx), E(FlashWindow), E(AttachThreadInput), E(GetGuiResources), E(SetCaretBlinkTime), E(TabbedTextOutW), E(DrawStateW), E(SetCoalescableTimer),
    S("RegisterDeviceNotificationW", token), S("RegisterDeviceNotificationA", token), S("UnregisterDeviceNotification", yes), S("RegisterPowerSettingNotification", token), S("UnregisterPowerSettingNotification", yes),
    S("RegisterSuspendResumeNotification", token), S("UnregisterSuspendResumeNotification", yes),
    S("GetMessageExtraInfo", zero), S("SetMessageExtraInfo", zero), S("NotifyWinEvent", zero), S("GetProcessDefaultLayout", no), S("SetProcessDefaultLayout", no),
    S("RegisterTouchWindow", dpi_yes), S("UnregisterTouchWindow", dpi_yes), S("IsTouchWindow", zero), S("GetTouchInputInfo", no_pointer), S("CloseTouchInputHandle", yes),
    S("SetGestureConfig", dpi_yes), S("GetGestureInfo", no_pointer), S("CloseGestureInfoHandle", yes), S("GetPointerType", no_pointer), S("GetPointerInfo", no_pointer), S("GetPointerInfoHistory", no_pointer),
    S("GetPointerFrameInfo", no_pointer), S("GetPointerTouchInfo", no_pointer), S("GetPointerFrameTouchInfo", no_pointer), S("GetPointerFrameTouchInfoHistory", no_pointer), S("GetPointerPenInfo", no_pointer),
    S("GetPointerPenInfoHistory", no_pointer), S("GetPointerDeviceRects", no_pointer), S("GetPointerDevices", no_pointer), S("SkipPointerFrameMessages", no_pointer), S("EnableMouseInPointer", no_pointer), S("IsMouseInPointerEnabled", zero),
    S("SetDisplayAutoRotationPreferences", yes), S("ShutdownBlockReasonCreate", dpi_yes), S("ShutdownBlockReasonDestroy", dpi_yes),
    S("WinHelpW", no), S("WinHelpA", no), E(DdeInitializeW), S("DdeInitializeA", DdeInitializeW), S("DdeUninitialize", zero), S("DdeConnect", zero), S("DdeDisconnect", zero), S("DdeCreateStringHandleW", zero),
    S("DdeFreeStringHandle", zero), S("DdeQueryStringW", zero), S("DdeCreateDataHandle", zero), S("DdeFreeDataHandle", zero), S("DdeGetData", zero), S("DdeClientTransaction", zero), S("DdePostAdvise", zero),
    S("DdeNameService", zero), S("DdeGetLastError", dc_none), S("TranslateMDISysAccel", zero),
    { NULL, NULL }
};
USER_DLL(winmore, "user32.dll", winmore);
static const export_t shcore_dpi[] = { E(SetProcessDpiAwareness), E(GetProcessDpiAwareness), E(GetDpiForMonitor), E(GetScaleFactorForMonitor), { NULL, NULL } };
USER_DLL(shcore_dpi, "shcore.dll", shcore_dpi);
