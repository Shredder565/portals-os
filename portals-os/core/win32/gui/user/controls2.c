/*
 * controls2.c - more built-in window classes of user32, in user mode:
 *
 *   ListBox    single, multiple (LBS_MULTIPLESEL) and extended (LBS_EXTENDEDSEL)
 *              selection, sorted lists, item data, owner-drawn items
 *              (WM_MEASUREITEM / WM_DRAWITEM, fixed height), the LB_*
 *              messages, LBN_* notifications, keyboard (arrows, Home/End,
 *              PgUp/PgDn, Space, first letter), wheel, a vertical scroll bar.
 *   ComboBox   CBS_SIMPLE (edit + list), CBS_DROPDOWN (edit + drop-down
 *              list), CBS_DROPDOWNLIST (drop-down list only), the CB_*
 *              messages, CBN_* notifications. The drop-down list is a popup
 *              "ComboLBox" window driven by a small modal loop like menus.
 *   ScrollBar  the SCROLLBAR control (SBS_HORZ / SBS_VERT), SBM_* messages,
 *              WM_HSCROLL / WM_VSCROLL to the parent.
 *   Standard scroll bars of any window (WS_VSCROLL / WS_HSCROLL):
 *              SetScrollInfo, GetScrollInfo, SetScrollPos, SetScrollRange,
 *              ShowScrollBar, EnableScrollBar... The kernel keeps their
 *              state and draws them in the non-client area (kernel/wm.c);
 *              a click there comes as WM_NCLBUTTONDOWN(HTVSCROLL/HTHSCROLL)
 *              and DefWindowProc runs the tracking loop here (arrows and
 *              page areas repeat while held, the thumb sends SB_THUMBTRACK).
 * All in the Windows 11 look of the Portals brown theme.
 */
#include "u.h"

void *ctl_state(HWND h, size_t size);                       /* controls.c */

#define WM_DRAWITEM 0x002B
#define WM_MEASUREITEM 0x002C
#define WM_DELETEITEM 0x002D
#define WM_VKEYTOITEM 0x002E
#define WM_CHARTOITEM 0x002F
#define WM_CTLCOLORLISTBOX 0x0134
#define WM_CTLCOLORSCROLLBAR 0x0137
#define SB_LINEUP 0
#define SB_LINEDOWN 1
#define SB_PAGEUP 2
#define SB_PAGEDOWN 3
#define SB_THUMBPOSITION 4
#define SB_THUMBTRACK 5
#define SB_TOP 6
#define SB_BOTTOM 7
#define SB_ENDSCROLL 8
#define SIF_RANGE 1
#define SIF_PAGE 2
#define SIF_POS 4
#define SIF_DISABLENOSCROLL 8
#define SIF_TRACKPOS 0x10
#define SIF_ALL 0x17
#define SB_HORZ 0
#define SB_VERT 1
#define SB_CTL 2
#define SB_BOTH 3
#define VK_F4_ 0x73
typedef struct { UINT cbSize, fMask; int nMin, nMax; UINT nPage; int nPos, nTrackPos; } SCROLLINFO;
typedef struct { UINT CtlType, CtlID, itemID, itemAction, itemState; HWND hwndItem; HDC hDC; RECT rcItem; ULONG_PTR itemData; } DRAWITEMSTRUCT;
typedef struct { UINT CtlType, CtlID, itemID, itemWidth, itemHeight; ULONG_PTR itemData; } MEASUREITEMSTRUCT;

static int info(HWND h, wnd_info *i) { return h && (int)SYS(NtWndInfo, h, i); }
static LONG GetWindowLongW_(HWND h);
static void SetWindowPos_(HWND h, int x, int y, int cx, int cy)
{
    SYS(NtSetWindowPos, h, 0, KA((u32)x) | KA((u32)y) << 32, KA((u32)cx) | KA((u32)cy) << 32, 4 | 0x10);
    deliver_sent();
}
static void inval(HWND h) { InvalidateRect(h, NULL, TRUE); }
static void cursor_pos(POINT *p) { SYS(NtCursor, 1, 0, p); }
static void to_screen(HWND h, POINT *p) { SYS(NtMapPoints, h, 0, p, 1); }
static int key_down(int vk) { return (SYS(NtKeyState, 0, vk) & 0x8000) != 0; }
static int button_down(void) { return (SYS(NtKeyState, 1, VK_LBUTTON) & 0x8000) != 0; }
static void notify_parent(HWND h, int code)
{
    wnd_info i;
    if (!info(h, &i) || !i.parent) return;
    send_msg(i.parent, WM_COMMAND, ((WPARAM)(u16)code << 16) | (u16)i.id, (LPARAM)h);
}
static wchar *wdup_(const wchar *s)
{
    int n = wlen(s);
    wchar *d = proc_alloc((size_t)n * 2 + 2);
    if (d) { memcpy(d, s ? s : (const wchar *)L"", (size_t)n * 2); d[n] = 0; }
    return d;
}
/* the background brush colour a control's parent asks for (WM_CTLCOLORxxx) */
static u32 parent_bg(HWND h, HDC dc, UINT msg, u32 def)
{
    wnd_info i;
    if (!info(h, &i) || !i.parent) return def;
    HBRUSH b = (HBRUSH)send_msg(i.parent, msg, (WPARAM)dc, (LPARAM)h);
    LOGBRUSH lb;
    if (b && (ULONG_PTR)b > 31 && GetObjectW(b, sizeof lb, &lb) && lb.lbStyle != 1 && b != GetSysColorBrush(15)) return cref2px(lb.lbColor);
    return def;
}

/* ===================================================================== */
/* ==== scroll bars: state, API ======================================== */
/* ===================================================================== */
typedef struct { int sb[6]; int focused; } sbctl_t;             /* a SCROLLBAR control */
static LRESULT WINAPI ScrollBarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT WINAPI ScrollBarProc_(HWND h, UINT msg, WPARAM wp, LPARAM lp);          /* PAINTABLE: the ones that are registered */
static LRESULT WINAPI ListBoxProc_(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT WINAPI ComboBoxProc_(HWND h, UINT msg, WPARAM wp, LPARAM lp);
/* one of our controls: by its procedure (the class may be a program's copy of ours), or by its class (the procedure may be a program's subclass) */
static int is_kind(HWND h, const wnd_info *i, WNDPROC p, const wchar *cls, const wchar *cls2)
{
    wchar n[64];
    if (i->proc == p) return 1;
    n[0] = 0;
    SYS(NtClassLong, h, -0x100, 0, n);
    return !wicmp(n, cls) || (cls2 && !wicmp(n, cls2));
}

static int is_sbctl(HWND h)
{
    wnd_info i;
    return info(h, &i) && is_kind(h, &i, ScrollBarProc_, (const wchar *)L"ScrollBar", NULL);
}
static void sb_read(HWND h, int bar, int *sb)
{
    memset(sb, 0, 6 * sizeof(int));
    if (bar == SB_CTL) { sbctl_t *c = ctl_state(h, sizeof(sbctl_t)); if (c) memcpy(sb, c->sb, sizeof c->sb); return; }
    SYS(NtScrollBar, h, bar, SBO_GET, sb);
}
static void sb_write(HWND h, int bar, const int *sb)
{
    if (bar == SB_CTL) {
        sbctl_t *c = ctl_state(h, sizeof(sbctl_t));
        if (c && memcmp(c->sb, sb, sizeof c->sb)) { memcpy(c->sb, sb, sizeof c->sb); InvalidateRect(h, NULL, FALSE); }
        return;
    }
    SYS(NtScrollBar, h, bar, SBO_SET, sb);
}
static int sb_maxpos(const int *sb) { int m = sb[SBI_MAX] - (sb[SBI_PAGE] > 0 ? sb[SBI_PAGE] - 1 : 0); return m < sb[SBI_MIN] ? sb[SBI_MIN] : m; }
static void sb_clamp(int *sb)
{
    long long range = (long long)sb[SBI_MAX] - sb[SBI_MIN] + 1;
    if (sb[SBI_PAGE] < 0) sb[SBI_PAGE] = 0;
    if (range > 0 && sb[SBI_PAGE] > range) sb[SBI_PAGE] = (int)range;
    if (sb[SBI_POS] > sb_maxpos(sb)) sb[SBI_POS] = sb_maxpos(sb);
    if (sb[SBI_POS] < sb[SBI_MIN]) sb[SBI_POS] = sb[SBI_MIN];
}
static int sb_needed(const int *sb) { return sb[SBI_PAGE] > 0 ? (long long)sb[SBI_MAX] - sb[SBI_MIN] + 1 > sb[SBI_PAGE] : sb[SBI_MAX] > sb[SBI_MIN]; }

/* show or hide a standard scroll bar: the style bit, then WM_SIZE for the new client area */
static int sb_size_depth;
static void sb_show(HWND h, int bar, int show)
{
    wnd_info i;
    if (!info(h, &i)) return;
    UINT bits = bar == SB_BOTH ? (WS_VSCROLL | WS_HSCROLL) : bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL;
    UINT st = show ? (i.style | bits) : (i.style & ~bits);
    if (st == i.style) return;
    SYS(NtSetLong, h, KA((s64)-16), st, 4, 1);
    deliver_sent();
    if (sb_size_depth < 4 && info(h, &i)) {
        sb_size_depth++;
        send_msg(h, WM_SIZE, 0, ((LPARAM)(u16)i.client_cy << 16) | (u16)i.client_cx);
        sb_size_depth--;
    }
}

int WINAPI SetScrollInfo(HWND h, int bar, const void *p, BOOL redraw)
{
    (void)redraw;
    const SCROLLINFO *si = p;
    if (!si || !IsWindow(h)) return 0;
    if (bar == SB_CTL && !is_sbctl(h)) return 0;
    int sb[6];
    sb_read(h, bar, sb);
    if (si->fMask & SIF_RANGE) { sb[SBI_MIN] = si->nMin; sb[SBI_MAX] = si->nMax; }
    if (si->fMask & SIF_PAGE) sb[SBI_PAGE] = (int)si->nPage;
    if (si->fMask & SIF_POS) sb[SBI_POS] = si->nPos;
    sb_clamp(sb);
    sb_write(h, bar, sb);
    if (bar != SB_CTL && (si->fMask & (SIF_RANGE | SIF_PAGE))) {
        int need = sb_needed(sb);
        sb_show(h, bar, need || (si->fMask & SIF_DISABLENOSCROLL));     /* not needed: hidden, or shown disabled */
    }
    return sb[SBI_POS];
}
BOOL WINAPI GetScrollInfo(HWND h, int bar, void *p)
{
    SCROLLINFO *si = p;
    if (!si || !IsWindow(h)) return FALSE;
    int sb[6];
    sb_read(h, bar, sb);
    if (si->fMask & SIF_RANGE) { si->nMin = sb[SBI_MIN]; si->nMax = sb[SBI_MAX]; }
    if (si->fMask & SIF_PAGE) si->nPage = (UINT)sb[SBI_PAGE];
    if (si->fMask & SIF_POS) si->nPos = sb[SBI_POS];
    if (si->fMask & SIF_TRACKPOS) si->nTrackPos = (sb[SBI_FLAGS] & SBF_TRACKING) ? sb[SBI_TRACK] : sb[SBI_POS];
    return TRUE;
}
static int WINAPI SetScrollPos(HWND h, int bar, int pos, BOOL redraw)
{
    int sb[6];
    sb_read(h, bar, sb);
    int old = sb[SBI_POS];
    SCROLLINFO si = { sizeof si, SIF_POS, 0, 0, 0, pos, 0 };
    SetScrollInfo(h, bar, &si, redraw);
    return old;
}
static int WINAPI GetScrollPos(HWND h, int bar) { int sb[6]; sb_read(h, bar, sb); return sb[SBI_POS]; }
static BOOL WINAPI SetScrollRange(HWND h, int bar, int mn, int mx, BOOL redraw)
{
    SCROLLINFO si = { sizeof si, SIF_RANGE, mn, mx, 0, 0, 0 };
    SetScrollInfo(h, bar, &si, redraw);
    return TRUE;
}
static BOOL WINAPI GetScrollRange(HWND h, int bar, int *mn, int *mx)
{
    int sb[6];
    sb_read(h, bar, sb);
    if (mn) *mn = sb[SBI_MIN];
    if (mx) *mx = sb[SBI_MAX];
    return TRUE;
}
static BOOL WINAPI ShowScrollBar(HWND h, int bar, BOOL show)
{
    if (bar == SB_CTL) return ShowWindow(h, show ? SW_SHOW : SW_HIDE), TRUE;
    sb_show(h, bar, show != 0);
    return TRUE;
}
static BOOL WINAPI EnableScrollBar(HWND h, UINT bar, UINT arrows)
{
    for (int b = 0; b < 3; b++) {
        if (!(bar == SB_BOTH ? b < 2 : (int)bar == b)) continue;
        int sb[6];
        sb_read(h, b, sb);
        sb[SBI_FLAGS] = (sb[SBI_FLAGS] & ~3) | (int)(arrows & 3);
        sb_write(h, b, sb);
    }
    return TRUE;
}
typedef struct { DWORD cbSize; RECT rcScrollBar; int dxyLineButton, xyThumbTop, xyThumbBottom, reserved; DWORD rgstate[6]; } SCROLLBARINFO;

/* the bar's rectangle on the screen */
static int sb_screen_rect(HWND h, int bar, RECT *r)
{
    wnd_info i;
    if (!info(h, &i)) return 0;
    RECT wr;
    SYS(NtGetRect, h, 1, &wr);
    if (bar == SB_CTL) { *r = wr; return 1; }
    int l, t, rr, b;
    nc_metrics(i.style, i.exstyle, (i.style & WS_CHILD) != 0, &l, &t, &rr, &b);
    if (!(i.style & WS_CHILD)) {
        POINT o = { 0, 0 };
        SYS(NtMapPoints, h, 0, &o, 1);
        t = o.y - wr.top;                                      /* includes a menu bar */
    }
    if (bar == SB_VERT) {
        if (!(i.style & WS_VSCROLL)) return 0;
        r->left = wr.right - rr; r->right = r->left + SB_SIZE; r->top = wr.top + t; r->bottom = wr.bottom - b;
    } else {
        if (!(i.style & WS_HSCROLL)) return 0;
        r->top = wr.bottom - b; r->bottom = r->top + SB_SIZE; r->left = wr.left + l; r->right = wr.right - rr;
    }
    return r->right > r->left && r->bottom > r->top;
}
static BOOL WINAPI GetScrollBarInfo(HWND h, LONG obj, void *p)
{
    SCROLLBARINFO *s = p;
    if (!s) return FALSE;
    int bar = obj == (LONG)0xFFFFFFFB ? SB_VERT : obj == (LONG)0xFFFFFFFA ? SB_HORZ : SB_CTL;   /* OBJID_VSCROLL / HSCROLL / CLIENT */
    memset(&s->rcScrollBar, 0, sizeof *s - sizeof s->cbSize);
    if (!sb_screen_rect(h, bar, &s->rcScrollBar)) { s->rgstate[0] = 0x8000; return TRUE; }   /* STATE_SYSTEM_INVISIBLE */
    int sb[6], a, t0, t1;
    sb_read(h, bar, sb);
    int vert = bar == SB_VERT || (bar == SB_CTL && (GetWindowLongW_(h) & 1));
    int len = vert ? s->rcScrollBar.bottom - s->rcScrollBar.top : s->rcScrollBar.right - s->rcScrollBar.left;
    sb_layout(len, vert ? s->rcScrollBar.right - s->rcScrollBar.left : s->rcScrollBar.bottom - s->rcScrollBar.top, sb, &a, &t0, &t1);
    s->dxyLineButton = a; s->xyThumbTop = t0; s->xyThumbBottom = t1;
    return TRUE;
}

/* ---- the tracking loop (mouse held on a scroll bar) ------------------ */
static void sb_send(HWND h, int bar, int vert, int code, int pos)
{
    UINT msg = vert ? WM_VSCROLL : WM_HSCROLL;
    WPARAM wp = (WPARAM)(u16)code | ((WPARAM)(u16)pos << 16);
    if (bar == SB_CTL) { HWND p = GetParent(h); if (p) send_msg(p, msg, wp, (LPARAM)h); }
    else send_msg(h, msg, wp, 0);
}
static void sb_track(HWND h, int bar, POINT start)
{
    RECT r;
    if (!sb_screen_rect(h, bar, &r)) return;
    wnd_info wi;
    if (!info(h, &wi)) return;
    int vert = bar == SB_VERT || (bar == SB_CTL && (wi.style & 1));
    int len = vert ? r.bottom - r.top : r.right - r.left, thick = vert ? r.right - r.left : r.bottom - r.top;
    int sb[6], a, t0, t1;
    sb_read(h, bar, sb);
    sb_layout(len, thick, sb, &a, &t0, &t1);
    int p = vert ? start.y - r.top : start.x - r.left;
    int part = p < a ? SBP_LINEUP : p >= len - a ? SBP_LINEDOWN : t1 == t0 ? SBP_NONE :
               p < t0 ? SBP_PAGEUP : p < t1 ? SBP_THUMB : SBP_PAGEDOWN;
    if (part == SBP_NONE) return;
    if ((part == SBP_LINEUP && (sb[SBI_FLAGS] & SBF_DISABLE_LU)) || (part == SBP_LINEDOWN && (sb[SBI_FLAGS] & SBF_DISABLE_RD))) return;
    if (t1 == t0) return;                                        /* nothing to scroll */
    HWND old_cap = (HWND)SYS(NtFocus, FOC_GETCAPTURE, 0);
    SetCapture(h);
    sb[SBI_FLAGS] = (sb[SBI_FLAGS] & ~0xF0) | (part << SBF_PRESSED_SHIFT);
    int grab = p - t0;
    if (part == SBP_THUMB) { sb[SBI_FLAGS] |= SBF_TRACKING; sb[SBI_TRACK] = sb[SBI_POS]; }
    sb_write(h, bar, sb);
    static const int codes[] = { 0, SB_LINEUP, SB_PAGEUP, 0, SB_PAGEDOWN, SB_LINEDOWN };
    if (part != SBP_THUMB) sb_send(h, bar, vert, codes[part], 0);
    u64 next = tick_ms() + 400;
    int last_track = sb[SBI_POS];
    for (;;) {
        MSG m;
        u64 r2 = SYS(NtGetMessage, &m, 0, 0, 0, GMF_REMOVE | GMF_WAIT, 30);
        if (r2 == GM_QUIT) { SYS(NtPostMessage, 0, WM_QUIT, 0, 0, 2); break; }
        if (r2 == GM_SENT) { send_msg(m.hwnd, m.message, m.wParam, m.lParam); continue; }
        if (r2 == GM_MSG) {
            if (m.message == WM_LBUTTONUP || m.message == WM_CAPTURECHANGED) break;
            if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) break;
            if (m.message != WM_MOUSEMOVE && !(m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) &&
                m.message != WM_KEYDOWN && m.message != WM_KEYUP && m.message != WM_CHAR) { TranslateMessage(&m); DispatchMessageW(&m); }
        }
        if (!IsWindow(h) || !button_down()) break;
        POINT c;
        cursor_pos(&c);
        int q = vert ? c.y - r.top : c.x - r.left;
        sb_read(h, bar, sb);
        if (part == SBP_THUMB) {
            int track = len - 2 * a, th = t1 - t0, mp = sb_maxpos(sb);
            int off = q - grab - a;
            int pos = track - th > 0 ? sb[SBI_MIN] + (int)((long long)off * (mp - sb[SBI_MIN]) / (track - th)) : sb[SBI_MIN];
            if (pos < sb[SBI_MIN]) pos = sb[SBI_MIN];
            if (pos > mp) pos = mp;
            if (pos != last_track) {
                last_track = pos;
                sb[SBI_TRACK] = pos;
                sb_write(h, bar, sb);
                sb_send(h, bar, vert, SB_THUMBTRACK, pos);
            }
            continue;
        }
        if (tick_ms() < next) continue;
        next = tick_ms() + 60;
        int a2, u0, u1;
        sb_layout(len, thick, sb, &a2, &u0, &u1);
        int now = q < a2 ? SBP_LINEUP : q >= len - a2 ? SBP_LINEDOWN : q < u0 ? SBP_PAGEUP : q < u1 ? SBP_THUMB : SBP_PAGEDOWN;
        int in_cross = vert ? (c.x >= r.left - 40 && c.x < r.right + 40) : (c.y >= r.top - 40 && c.y < r.bottom + 40);
        if (now == part && in_cross) sb_send(h, bar, vert, codes[part], 0);
    }
    sb_read(h, bar, sb);
    if (part == SBP_THUMB) {
        sb_send(h, bar, vert, SB_THUMBPOSITION, last_track);
        sb_read(h, bar, sb);
    }
    sb[SBI_FLAGS] &= ~(0xF0 | SBF_TRACKING);
    sb_write(h, bar, sb);
    sb_send(h, bar, vert, SB_ENDSCROLL, 0);
    if ((HWND)SYS(NtFocus, FOC_GETCAPTURE, 0) == h) { if (old_cap && IsWindow(old_cap)) SetCapture(old_cap); else ReleaseCapture(); }
}

void sb_nc_click(HWND h, int ht, LPARAM lp)
{
    POINT p = { (short)(lp & 0xFFFF), (short)(lp >> 16) };
    sb_track(h, ht == HTVSCROLL ? SB_VERT : SB_HORZ, p);
}

/* ---- the SCROLLBAR control ------------------------------------------- */
#define SBM_SETPOS 0xE0
#define SBM_GETPOS 0xE1
#define SBM_SETRANGE 0xE2
#define SBM_GETRANGE 0xE3
#define SBM_ENABLE_ARROWS 0xE4
#define SBM_SETRANGEREDRAW 0xE6
#define SBM_SETSCROLLINFO 0xE9
#define SBM_GETSCROLLINFO 0xEA
#define SBM_GETSCROLLBARINFO 0xEB

static LONG GetWindowLongW_(HWND h) { wnd_info i; return info(h, &i) ? (LONG)i.style : 0; }

static void sbctl_paint(HWND h, sbctl_t *c, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, vert = wi->style & 1;
    int len = vert ? H : W, thick = vert ? W : H, a, t0, t1;
    sb_layout(len, thick, c->sb, &a, &t0, &t1);
    int pressed = (c->sb[SBI_FLAGS] >> SBF_PRESSED_SHIFT) & 0xF, en = !(wi->style & WS_DISABLED);
    pd_fill(dc, 0, 0, W, H, 0xF9F6F3);
    pd_frame(dc, 0, 0, W, H, 0xEAE2DA);
    for (int k = 0; k < 2; k++) {
        int dis = !en || (c->sb[SBI_FLAGS] & (k ? SBF_DISABLE_RD : SBF_DISABLE_LU)) || t1 == t0;
        u32 col = dis ? 0xCFC5BB : pressed == (k ? SBP_LINEDOWN : SBP_LINEUP) ? 0x4E3A2C : 0x8F8277;
        int cx = vert ? thick / 2 : (k ? len - a / 2 - 1 : a / 2), cy = vert ? (k ? len - a / 2 - 1 : a / 2) : thick / 2;
        for (int i = 0; i < 4; i++) {
            if (vert) { int y = k ? cy + 2 - i : cy - 2 + i; pd_fill(dc, cx - i, y, cx + i + 1, y + 1, col); }
            else { int x = k ? cx + 2 - i : cx - 2 + i; pd_fill(dc, x, cy - i, x + 1, cy + i + 1, col); }
        }
    }
    if (t1 > t0 && en) {
        u32 col = pressed == SBP_THUMB ? 0x6B5D52 : (c->focused ? 0x8F8277 : 0xA89C90);
        int m = thick > 12 ? 4 : 2;
        if (vert) pd_round(dc, PD_FILL_ROUND, m, t0 + 1, W - m, t1 - 1, 4, col);
        else pd_round(dc, PD_FILL_ROUND, t0 + 1, m, t1 - 1, H - m, 4, col);
    }
    EndPaint(h, &ps);
}

static LRESULT WINAPI ScrollBarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    sbctl_t *c = ctl_state(h, sizeof(sbctl_t));
    wnd_info wi;
    if (!c || !info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    int vert = wi.style & 1;
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: sbctl_paint(h, c, &wi); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        if (wi.style & WS_TABSTOP) SetFocus(h);
        POINT p = { (short)(lp & 0xFFFF), (short)(lp >> 16) };
        to_screen(h, &p);
        sb_track(h, SB_CTL, p);
        return 0;
    }
    case WM_KEYDOWN: {
        int code = -1;
        switch (wp) {
        case VK_UP: case VK_LEFT: code = SB_LINEUP; break;
        case VK_DOWN: case VK_RIGHT: code = SB_LINEDOWN; break;
        case VK_PRIOR: code = SB_PAGEUP; break;
        case VK_NEXT: code = SB_PAGEDOWN; break;
        case VK_HOME: code = SB_TOP; break;
        case VK_END: code = SB_BOTTOM; break;
        }
        if (code >= 0) { sb_send(h, SB_CTL, vert, code, 0); sb_send(h, SB_CTL, vert, SB_ENDSCROLL, 0); }
        return 0;
    }
    case WM_SETFOCUS: c->focused = 1; inval(h); return 0;
    case WM_KILLFOCUS: c->focused = 0; inval(h); return 0;
    case WM_ENABLE: inval(h); return 0;
    case WM_GETDLGCODE: return 0x1;                              /* DLGC_WANTARROWS */
    case SBM_SETPOS: { int old = c->sb[SBI_POS]; int sb[6]; memcpy(sb, c->sb, sizeof sb); sb[SBI_POS] = (int)wp; sb_clamp(sb); sb_write(h, SB_CTL, sb); return old; }
    case SBM_GETPOS: return c->sb[SBI_POS];
    case SBM_SETRANGE: case SBM_SETRANGEREDRAW: {
        int sb[6]; memcpy(sb, c->sb, sizeof sb); sb[SBI_MIN] = (int)wp; sb[SBI_MAX] = (int)lp; sb_clamp(sb); sb_write(h, SB_CTL, sb);
        return c->sb[SBI_POS];
    }
    case SBM_GETRANGE: if (wp) *(int *)wp = c->sb[SBI_MIN]; if (lp) *(int *)lp = c->sb[SBI_MAX]; return 0;
    case SBM_ENABLE_ARROWS: { int sb[6]; memcpy(sb, c->sb, sizeof sb); sb[SBI_FLAGS] = (sb[SBI_FLAGS] & ~3) | (int)(wp & 3); sb_write(h, SB_CTL, sb); return TRUE; }
    case SBM_SETSCROLLINFO: return SetScrollInfo(h, SB_CTL, (const void *)lp, (BOOL)wp);
    case SBM_GETSCROLLINFO: return GetScrollInfo(h, SB_CTL, (void *)lp);
    case SBM_GETSCROLLBARINFO: return GetScrollBarInfo(h, (LONG)0xFFFFFFFC, (void *)lp);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ===================================================================== */
/* ==== LISTBOX ========================================================= */
/* ===================================================================== */
#define LBS_NOTIFY 0x1
#define LBS_SORT 0x2
#define LBS_NOREDRAW 0x4
#define LBS_MULTIPLESEL 0x8
#define LBS_OWNERDRAWFIXED 0x10
#define LBS_OWNERDRAWVARIABLE 0x20
#define LBS_HASSTRINGS 0x40
#define LBS_USETABSTOPS 0x80
#define LBS_NOINTEGRALHEIGHT 0x100
#define LBS_MULTICOLUMN 0x200
#define LBS_WANTKEYBOARDINPUT 0x400
#define LBS_EXTENDEDSEL 0x800
#define LBS_DISABLENOSCROLL 0x1000
#define LBS_NODATA 0x2000
#define LBS_NOSEL 0x4000
#define LBS_COMBOBOX 0x8000
enum { LB_ADDSTRING = 0x180, LB_INSERTSTRING, LB_DELETESTRING, LB_SELITEMRANGEEX, LB_RESETCONTENT, LB_SETSEL, LB_SETCURSEL,
       LB_GETSEL, LB_GETCURSEL, LB_GETTEXT, LB_GETTEXTLEN, LB_GETCOUNT, LB_SELECTSTRING, LB_DIR, LB_GETTOPINDEX,
       LB_FINDSTRING, LB_GETSELCOUNT, LB_GETSELITEMS, LB_SETTABSTOPS, LB_GETHORIZONTALEXTENT, LB_SETHORIZONTALEXTENT,
       LB_SETCOLUMNWIDTH, LB_ADDFILE, LB_SETTOPINDEX, LB_GETITEMRECT, LB_GETITEMDATA, LB_SETITEMDATA, LB_SELITEMRANGE,
       LB_SETANCHORINDEX, LB_GETANCHORINDEX, LB_SETCARETINDEX, LB_GETCARETINDEX, LB_SETITEMHEIGHT, LB_GETITEMHEIGHT,
       LB_FINDSTRINGEXACT, LB_SETLOCALE = 0x1A5, LB_GETLOCALE, LB_SETCOUNT, LB_INITSTORAGE, LB_ITEMFROMPOINT };
#define LBN_SELCHANGE 1
#define LBN_DBLCLK 2
#define LBN_SELCANCEL 3
#define LBN_SETFOCUS 4
#define LBN_KILLFOCUS 5
#define LB_ERR (-1)
#define ODT_LISTBOX 2
#define ODT_COMBOBOX 3
#define ODA_DRAWENTIRE 1
#define ODS_SELECTED 1
#define ODS_DISABLED 4
#define ODS_FOCUS 0x10
#define ODS_COMBOBOXEDIT 0x1000

typedef struct { wchar *text; ULONG_PTR data; u8 sel; } lbitem;
typedef struct {
    lbitem *it; int n, cap;
    int top, caret, anchor, cur;          /* cur: the selected item (single selection), -1 none */
    int ih;                               /* item height */
    int focused, tracking, hot;
    int want_v;                           /* created with WS_VSCROLL: show it when needed */
    HWND combo;                           /* a ComboLBox: its combo box */
    int ready;
} lb_t;

static int lb_strings(UINT st) { return !(st & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) || (st & LBS_HASSTRINGS); }
static int lb_multi(UINT st) { return (st & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL)) != 0; }
static int lb_vis(lb_t *l, wnd_info *wi) { int v = wi->client_cy / (l->ih > 0 ? l->ih : 16); return v < 1 ? 1 : v; }

/* The height of item i from the owner. LBS_OWNERDRAWVARIABLE: asked for each item as it comes in, never before there is one
 * (Delphi's lists look it up); all items here are as high as the highest. */
static void lb_measure(HWND h, lb_t *l, wnd_info *wi, int i)
{
    MEASUREITEMSTRUCT mi = { ODT_LISTBOX, (UINT)wi->id, (UINT)i, (UINT)wi->client_cx, (UINT)l->ih, l->n > i ? l->it[i].data : 0 };
    if (wi->parent) send_msg(wi->parent, WM_MEASUREITEM, mi.CtlID, (LPARAM)&mi);
    if (IsWindow(h) && mi.itemHeight > 0 && mi.itemHeight < 256 && (l->n <= 1 || (int)mi.itemHeight > l->ih)) l->ih = (int)mi.itemHeight;
}
static void lb_metrics(HWND h, lb_t *l, wnd_info *wi)
{
    HDC dc = GetDC(h);
    int fh = pd_widths(dc)[95];
    ReleaseDC(h, dc);
    l->ih = fh + 4;
    if ((wi->style & LBS_OWNERDRAWFIXED) || (l->combo && (wi->style & LBS_OWNERDRAWVARIABLE))) {
        MEASUREITEMSTRUCT mi = { ODT_LISTBOX, (UINT)wi->id, 0, (UINT)wi->client_cx, (UINT)l->ih, 0 };
        HWND to = wi->parent;
        if (l->combo) { wnd_info ci; if (info(l->combo, &ci)) { mi.CtlType = ODT_COMBOBOX; mi.CtlID = (UINT)ci.id; to = ci.parent; } }
        if (to) send_msg(to, WM_MEASUREITEM, mi.CtlID, (LPARAM)&mi);
        if (mi.itemHeight > 0 && mi.itemHeight < 256) l->ih = (int)mi.itemHeight;
    }
}

static void lb_scrollbar(HWND h, lb_t *l, wnd_info *wi)
{
    if (!l->want_v) return;
    SCROLLINFO si = { sizeof si, SIF_RANGE | SIF_PAGE | SIF_POS | ((wi->style & LBS_DISABLENOSCROLL) ? SIF_DISABLENOSCROLL : 0),
                      0, l->n - 1, (UINT)lb_vis(l, wi), l->top, 0 };
    if (l->n == 0) si.nMax = 0;
    SetScrollInfo(h, SB_VERT, &si, TRUE);
}
static void lb_set_top(HWND h, lb_t *l, wnd_info *wi, int top)
{
    int vis = lb_vis(l, wi), mx = l->n - vis;
    if (top > mx) top = mx;
    if (top < 0) top = 0;
    if (top != l->top) { l->top = top; inval(h); }
    lb_scrollbar(h, l, wi);
}
static void lb_show(HWND h, lb_t *l, wnd_info *wi, int i)
{
    if (i < 0 || i >= l->n) return;
    int vis = lb_vis(l, wi);
    if (i < l->top) lb_set_top(h, l, wi, i);
    else if (i >= l->top + vis) lb_set_top(h, l, wi, i - vis + 1);
}
static void lb_notify(HWND h, lb_t *l, wnd_info *wi, int code)
{
    if (l->combo) { send_msg(l->combo, WM_COMMAND, ((WPARAM)(u16)code << 16) | 1000, (LPARAM)h); return; }
    if (wi->style & LBS_NOTIFY) notify_parent(h, code);
}

static int lb_insert(HWND h, lb_t *l, wnd_info *wi, int idx, const wchar *t, ULONG_PTR data)
{
    int strs = lb_strings(wi->style);
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        lbitem *ni = proc_alloc((size_t)nc * sizeof *ni);
        if (!ni) return -2;                                       /* LB_ERRSPACE */
        if (l->it) { memcpy(ni, l->it, (size_t)l->n * sizeof *ni); proc_free(l->it); }
        l->it = ni; l->cap = nc;
    }
    if (idx == -2) {                                              /* sorted */
        idx = 0;
        while (idx < l->n && wicmp(l->it[idx].text ? l->it[idx].text : (const wchar *)L"", t) <= 0) idx++;
    }
    if (idx < 0 || idx > l->n) idx = l->n;
    memmove(&l->it[idx + 1], &l->it[idx], (size_t)(l->n - idx) * sizeof *l->it);
    l->it[idx].text = strs ? wdup_(t) : NULL;
    l->it[idx].data = strs ? 0 : (ULONG_PTR)t;
    if (!strs) l->it[idx].data = data;
    l->it[idx].sel = 0;
    l->n++;
    if (l->cur >= idx) l->cur++;
    if (l->caret >= idx && l->n > 1) l->caret++;
    if ((wi->style & LBS_OWNERDRAWVARIABLE) && !l->combo) { lb_measure(h, l, wi, idx); if (!IsWindow(h)) return idx; }
    lb_scrollbar(h, l, wi);
    if (!(wi->style & LBS_NOREDRAW)) inval(h);
    return idx;
}
static void lb_delete(HWND h, lb_t *l, wnd_info *wi, int i)
{
    proc_free(l->it[i].text);
    memmove(&l->it[i], &l->it[i + 1], (size_t)(l->n - i - 1) * sizeof *l->it);
    l->n--;
    if (l->cur == i) l->cur = -1; else if (l->cur > i) l->cur--;
    if (l->caret >= l->n) l->caret = l->n ? l->n - 1 : 0;
    if (l->top > 0 && l->top >= l->n) l->top = l->n - 1;
    lb_set_top(h, l, wi, l->top);
    inval(h);
}
static void lb_reset(HWND h, lb_t *l, wnd_info *wi)
{
    for (int i = 0; i < l->n; i++) proc_free(l->it[i].text);
    l->n = 0; l->top = 0; l->cur = -1; l->caret = 0; l->anchor = 0;
    lb_scrollbar(h, l, wi);
    inval(h);
}
static int lb_find(lb_t *l, int start, const wchar *t, int exact, UINT st)
{
    if (!l->n) return LB_ERR;
    int strs = lb_strings(st), n = wlen(t);
    for (int k = 1; k <= l->n; k++) {
        int i = (start + k) % l->n;
        if (start < 0) i = k - 1;
        if (!strs) { if (l->it[i].data == (ULONG_PTR)t) return i; continue; }
        const wchar *s = l->it[i].text ? l->it[i].text : (const wchar *)L"";
        if (exact) { if (!wicmp(s, t)) return i; }
        else {
            int j = 0;
            while (j < n && s[j] && (s[j] | 32) == (t[j] | 32)) j++;
            if (j == n) return i;
        }
    }
    return LB_ERR;
}
static int lb_selected(lb_t *l, UINT st, int i) { return lb_multi(st) ? l->it[i].sel : i == l->cur; }

static void lb_draw_item(HWND h, lb_t *l, wnd_info *wi, HDC dc, int i, int y, u32 bg)
{
    int W = wi->client_cx;
    int sel = lb_selected(l, wi->style, i), en = !(wi->style & WS_DISABLED);
    if (wi->style & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) {
        DRAWITEMSTRUCT di;
        memset(&di, 0, sizeof di);
        di.CtlType = ODT_LISTBOX; di.CtlID = (UINT)wi->id; di.itemID = (UINT)i; di.itemAction = ODA_DRAWENTIRE;
        di.itemState = (sel ? ODS_SELECTED : 0) | (en ? 0 : ODS_DISABLED) | (l->focused && i == l->caret ? ODS_FOCUS : 0);
        di.hwndItem = h; di.hDC = dc; di.rcItem.left = 0; di.rcItem.top = y; di.rcItem.right = W; di.rcItem.bottom = y + l->ih;
        di.itemData = l->it[i].data;
        HWND to = wi->parent;
        if (l->combo) { wnd_info ci; if (info(l->combo, &ci)) { di.CtlType = ODT_COMBOBOX; di.CtlID = (UINT)ci.id; di.hwndItem = l->combo; to = ci.parent; } }
        if (to) send_msg(to, WM_DRAWITEM, di.CtlID, (LPARAM)&di);
        return;
    }
    u32 fill = bg;
    if (sel) fill = (l->focused || l->combo) ? 0xF8DCC4 : 0xEDE6DF;
    else if (i == l->hot) fill = 0xF5F0EB;
    if (fill != bg) pd_round(dc, PD_FILL_ROUND, 3, y + 1, W - 3, y + l->ih - 1, 4, fill);
    if (sel && (l->focused || l->combo)) pd_round(dc, PD_FILL_ROUND, 3, y + 4, 6, y + l->ih - 4, 1, TH_ACCENT);
    if (l->focused && i == l->caret && lb_multi(wi->style)) pd_round(dc, PD_FRAME_ROUND, 2, y, W - 2, y + l->ih, 4, TH_ACCENT);
    const wchar *t = l->it[i].text ? l->it[i].text : (const wchar *)L"";
    wchar buf[512];
    int n = 0;
    for (; t[n] && n < 511; n++) buf[n] = t[n] == '\t' ? ' ' : t[n];
    HDC d2 = dc;
    int fh = pd_widths(d2)[95];
    pd_text(dc, 10, y + (l->ih - fh) / 2, en ? TH_CTRL_TEXT : 0xA89C90, buf, n);
}

static void lb_paint(HWND h, lb_t *l, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    if (wi->exstyle & 0x2000) SYS(NtDCAttr, dc, DA_TEXTALIGN, 0x100);              /* WS_EX_RTLREADING: TA_RTLREADING */
    int W = wi->client_cx, H = wi->client_cy;
    u32 bg = (wi->style & WS_DISABLED) ? 0xF8F5F2 : 0xFFFFFF;
    if (!l->combo) bg = parent_bg(h, dc, WM_CTLCOLORLISTBOX, bg);
    pd_fill(dc, 0, 0, W, H, bg);
    for (int i = l->top, y = 0; i < l->n && y < H; i++, y += l->ih) lb_draw_item(h, l, wi, dc, i, y, bg);
    EndPaint(h, &ps);
}

static int lb_hit(lb_t *l, wnd_info *wi, int y)
{
    (void)wi;
    if (y < 0) return l->top - 1;
    int i = l->top + y / l->ih;
    return i;
}

static void lb_select_single(HWND h, lb_t *l, wnd_info *wi, int i, int notify)
{
    if (i < 0 || i >= l->n || (wi->style & LBS_NOSEL)) return;
    int changed = l->cur != i;
    l->cur = i; l->caret = i;
    lb_show(h, l, wi, i);
    if (changed) { inval(h); if (notify) lb_notify(h, l, wi, LBN_SELCHANGE); }
}
static void lb_select_range(lb_t *l, int a, int b, int on)
{
    if (a > b) { int t = a; a = b; b = t; }
    for (int i = a; i <= b && i < l->n; i++) if (i >= 0) l->it[i].sel = (u8)on;
}

/* a click or a drag to item i (mouse) */
static void lb_click(HWND h, lb_t *l, wnd_info *wi, int i, int down)
{
    if (i < 0) i = 0;
    if (i >= l->n) i = l->n - 1;
    if (i < 0) return;
    UINT st = wi->style;
    if (!lb_multi(st)) { lb_select_single(h, l, wi, i, 1); return; }
    if (st & LBS_MULTIPLESEL) {
        if (!down) { l->caret = i; inval(h); return; }
        l->it[i].sel ^= 1; l->caret = i; l->anchor = i;
    } else {                                                      /* extended */
        int ctrl = key_down(VK_CONTROL), shift = key_down(VK_SHIFT);
        if (down && ctrl && !shift) { l->it[i].sel ^= 1; l->anchor = i; }
        else if (shift || !down) { if (!ctrl) lb_select_range(l, 0, l->n - 1, 0); lb_select_range(l, l->anchor, i, 1); }
        else { lb_select_range(l, 0, l->n - 1, 0); l->it[i].sel = 1; l->anchor = i; }
        l->caret = i;
    }
    lb_show(h, l, wi, i);
    inval(h);
    lb_notify(h, l, wi, LBN_SELCHANGE);
}

static void lb_key(HWND h, lb_t *l, wnd_info *wi, UINT vk)
{
    int vis = lb_vis(l, wi), i = lb_multi(wi->style) ? l->caret : (l->cur < 0 ? l->top - 1 : l->cur);
    switch (vk) {
    case VK_UP: i--; break;
    case VK_DOWN: i++; break;
    case VK_PRIOR: i -= vis - 1; break;
    case VK_NEXT: i += vis - 1; break;
    case VK_HOME: i = 0; break;
    case VK_END: i = l->n - 1; break;
    case VK_SPACE:
        if ((wi->style & LBS_MULTIPLESEL) && l->caret < l->n) { l->it[l->caret].sel ^= 1; inval(h); lb_notify(h, l, wi, LBN_SELCHANGE); }
        return;
    default: return;
    }
    if (i < 0) i = 0;
    if (i >= l->n) i = l->n - 1;
    if (i < 0) return;
    if (!lb_multi(wi->style)) { lb_select_single(h, l, wi, i, 1); return; }
    if ((wi->style & LBS_EXTENDEDSEL) && !key_down(VK_CONTROL)) {
        lb_select_range(l, 0, l->n - 1, 0);
        if (key_down(VK_SHIFT)) lb_select_range(l, l->anchor, i, 1); else { l->it[i].sel = 1; l->anchor = i; }
        lb_notify(h, l, wi, LBN_SELCHANGE);
    }
    l->caret = i;
    lb_show(h, l, wi, i);
    inval(h);
}

static LRESULT WINAPI ListBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    lb_t *l = ctl_state(h, sizeof(lb_t));
    wnd_info wi;
    if (!l || !info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!l->ready) { l->ready = 1; l->cur = -1; l->hot = -1; lb_metrics(h, l, &wi); }
    UINT st = wi.style;
    switch (msg) {
    case WM_NCCREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        if (cs && (cs->style & WS_VSCROLL)) l->want_v = 1;
        if (cs && cs->lpCreateParams && (cs->style & WS_POPUP)) l->combo = (HWND)cs->lpCreateParams;   /* ComboLBox */
        return DefWindowProcW(h, msg, wp, lp);
    }
    case WM_CREATE: lb_metrics(h, l, &wi); if (l->want_v && !(st & LBS_DISABLENOSCROLL)) sb_show(h, SB_VERT, 0); lb_scrollbar(h, l, &wi); return 0;
    case WM_NCDESTROY: for (int i = 0; i < l->n; i++) proc_free(l->it[i].text); proc_free(l->it); l->it = NULL; l->n = 0; return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: lb_paint(h, l, &wi); return 0;
    case WM_SIZE: lb_set_top(h, l, &wi, l->top); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); lb_metrics(h, l, &wi); lb_scrollbar(h, l, &wi); if (lp) inval(h); return 0;
    case WM_SETFOCUS: l->focused = 1; inval(h); lb_notify(h, l, &wi, LBN_SETFOCUS); return 0;
    case WM_KILLFOCUS: l->focused = 0; inval(h); lb_notify(h, l, &wi, LBN_KILLFOCUS); return 0;
    case WM_ENABLE: inval(h); return 0;
    case WM_GETDLGCODE: return 0x1 | 0x80;                     /* DLGC_WANTARROWS | DLGC_WANTCHARS */
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        if (GetFocus() != h && !l->combo) SetFocus(h);
        int i = lb_hit(l, &wi, (short)(lp >> 16));
        if (i >= l->n) { if (msg == WM_LBUTTONDBLCLK) return 0; i = l->n - 1; }
        if (msg == WM_LBUTTONDBLCLK) { lb_notify(h, l, &wi, LBN_DBLCLK); return 0; }
        lb_click(h, l, &wi, i, 1);
        l->tracking = 1;
        SetCapture(h);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int y = (short)(lp >> 16), x = (short)(lp & 0xFFFF);
        int i = lb_hit(l, &wi, y);
        if (l->tracking && (wp & MK_LBUTTON)) {
            if (y < 0) { i = l->top - 1; }
            else if (y >= wi.client_cy) { i = l->top + lb_vis(l, &wi); }
            if (!(st & LBS_MULTIPLESEL) && i >= 0 && i < l->n && (i != (lb_multi(st) ? l->caret : l->cur))) lb_click(h, l, &wi, i, 0);
            return 0;
        }
        int hot = (x >= 0 && x < wi.client_cx && y >= 0 && y < wi.client_cy && i < l->n) ? i : -1;
        if (hot != l->hot) { l->hot = hot; inval(h); }
        return 0;
    }
    case WM_MOUSELEAVE: if (l->hot != -1) { l->hot = -1; inval(h); } return 0;
    case WM_LBUTTONUP: if (l->tracking) { l->tracking = 0; ReleaseCapture(); } return 0;
    case WM_CAPTURECHANGED: l->tracking = 0; return 0;
    case WM_MOUSEWHEEL: { int d = (short)(wp >> 16) / 40; lb_set_top(h, l, &wi, l->top - d); return 0; }
    case WM_VSCROLL: {
        int vis = lb_vis(l, &wi), t = l->top;
        switch (wp & 0xFFFF) {
        case SB_LINEUP: t--; break;
        case SB_LINEDOWN: t++; break;
        case SB_PAGEUP: t -= vis; break;
        case SB_PAGEDOWN: t += vis; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: t = (int)(short)(wp >> 16); break;
        case SB_TOP: t = 0; break;
        case SB_BOTTOM: t = l->n; break;
        }
        lb_set_top(h, l, &wi, t);
        return 0;
    }
    case WM_KEYDOWN:
        if ((st & LBS_WANTKEYBOARDINPUT) && wi.parent) {
            LRESULT r = send_msg(wi.parent, WM_VKEYTOITEM, ((WPARAM)(u16)(l->caret) << 16) | (u16)wp, (LPARAM)h);
            if (r == -2) return 0;
        }
        lb_key(h, l, &wi, (UINT)wp);
        return 0;
    case WM_CHAR: {
        wchar c = (wchar)wp;
        if (c <= ' ' || !lb_strings(st)) return 0;
        wchar s[2] = { c, 0 };
        int i = lb_find(l, lb_multi(st) ? l->caret : l->cur, s, 0, st);
        if (i >= 0) { if (lb_multi(st)) { l->caret = i; lb_show(h, l, &wi, i); inval(h); } else lb_select_single(h, l, &wi, i, 1); }
        return 0;
    }
    /* ---- LB_* ---- */
    case LB_ADDSTRING: return lb_insert(h, l, &wi, ((st & LBS_SORT) && lb_strings(st)) ? -2 : -1, (const wchar *)lp, (ULONG_PTR)lp);
    case LB_INSERTSTRING: return lb_insert(h, l, &wi, (int)wp, (const wchar *)lp, (ULONG_PTR)lp);
    case LB_DELETESTRING: if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR; lb_delete(h, l, &wi, (int)wp); return l->n;
    case LB_RESETCONTENT: lb_reset(h, l, &wi); return 0;
    case LB_GETCOUNT: return l->n;
    case LB_GETTEXT:
        if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR;
        if (!lb_strings(st)) { if (lp) *(ULONG_PTR *)lp = l->it[wp].data; return 8; }
        if (lp) { int n = wlen(l->it[wp].text); memcpy((wchar *)lp, l->it[wp].text, (size_t)n * 2 + 2); return n; }
        return LB_ERR;
    case LB_GETTEXTLEN: if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR; return lb_strings(st) ? wlen(l->it[wp].text) : 8;
    case LB_GETITEMDATA: if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR; return (LRESULT)l->it[wp].data;
    case LB_SETITEMDATA: if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR; l->it[wp].data = (ULONG_PTR)lp; return TRUE;
    case LB_GETCURSEL: return lb_multi(st) ? (l->n ? l->caret : LB_ERR) : l->cur;
    case LB_SETCURSEL:
        if (lb_multi(st)) return LB_ERR;
        if ((int)wp < 0 || (int)wp >= l->n) { l->cur = -1; inval(h); return (int)wp == -1 ? 0 : LB_ERR; }
        lb_select_single(h, l, &wi, (int)wp, 0);
        return (LRESULT)wp;
    case LB_GETSEL: if ((int)wp < 0 || (int)wp >= l->n) return LB_ERR; return lb_selected(l, st, (int)wp);
    case LB_SETSEL:
        if (!lb_multi(st)) return LB_ERR;
        if ((int)lp == -1) lb_select_range(l, 0, l->n - 1, wp != 0);
        else if ((int)lp >= 0 && (int)lp < l->n) { l->it[lp].sel = wp != 0; l->caret = (int)lp; }
        else return LB_ERR;
        inval(h);
        return 0;
    case LB_SELITEMRANGE: if (!lb_multi(st)) return LB_ERR; lb_select_range(l, (int)(lp & 0xFFFF), (int)((lp >> 16) & 0xFFFF), wp != 0); inval(h); return 0;
    case LB_SELITEMRANGEEX: if (!lb_multi(st)) return LB_ERR;
        if ((int)lp >= (int)wp) lb_select_range(l, (int)wp, (int)lp, 1); else lb_select_range(l, (int)lp, (int)wp, 0);
        inval(h); return 0;
    case LB_GETSELCOUNT: { if (!lb_multi(st)) return LB_ERR; int c = 0; for (int i = 0; i < l->n; i++) c += l->it[i].sel; return c; }
    case LB_GETSELITEMS: {
        if (!lb_multi(st)) return LB_ERR;
        int c = 0;
        for (int i = 0; i < l->n && c < (int)wp; i++) if (l->it[i].sel) ((int *)lp)[c++] = i;
        return c;
    }
    case LB_GETTOPINDEX: return l->top;
    case LB_SETTOPINDEX: lb_set_top(h, l, &wi, (int)wp); return 0;
    case LB_FINDSTRING: return lb_find(l, (int)wp, (const wchar *)lp, 0, st);
    case LB_FINDSTRINGEXACT: return lb_find(l, (int)wp, (const wchar *)lp, 1, st);
    case LB_SELECTSTRING: {
        int i = lb_find(l, (int)wp, (const wchar *)lp, 0, st);
        if (i < 0 || lb_multi(st)) return i;
        lb_select_single(h, l, &wi, i, 0);
        return i;
    }
    case LB_GETITEMRECT:
        if ((int)wp < 0 || (int)wp >= l->n || !lp) return LB_ERR;
        ((RECT *)lp)->left = 0; ((RECT *)lp)->right = wi.client_cx;
        ((RECT *)lp)->top = ((int)wp - l->top) * l->ih; ((RECT *)lp)->bottom = ((RECT *)lp)->top + l->ih;
        return 1;
    case LB_ITEMFROMPOINT: {
        int y = (short)(lp >> 16), i = l->top + (y < 0 ? 0 : y / l->ih);
        int outside = y < 0 || y >= wi.client_cy || i >= l->n;
        if (i >= l->n) i = l->n ? l->n - 1 : 0;
        return ((LRESULT)outside << 16) | (u16)i;
    }
    case LB_SETITEMHEIGHT: if (lp > 0 && lp < 256) { l->ih = (int)lp; lb_scrollbar(h, l, &wi); inval(h); } return 0;
    case LB_GETITEMHEIGHT: return l->ih;
    case LB_SETCARETINDEX: if ((int)wp >= 0 && (int)wp < l->n) { l->caret = (int)wp; lb_show(h, l, &wi, (int)wp); inval(h); } return 0;
    case LB_GETCARETINDEX: return l->caret;
    case LB_SETANCHORINDEX: l->anchor = (int)wp; return 0;
    case LB_GETANCHORINDEX: return l->anchor;
    case LB_SETCOUNT: return LB_ERR;
    case LB_INITSTORAGE: return (LRESULT)(l->n + (int)wp);
    case LB_SETTABSTOPS: case LB_SETHORIZONTALEXTENT: case LB_SETCOLUMNWIDTH: return TRUE;
    case LB_GETHORIZONTALEXTENT: return 0;
    case LB_SETLOCALE: case LB_GETLOCALE: return 0x409;
    case LB_DIR: case LB_ADDFILE: return LB_ERR;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ===================================================================== */
/* ==== COMBOBOX ======================================================== */
/* ===================================================================== */
#define CBS_SIMPLE 1
#define CBS_DROPDOWN 2
#define CBS_DROPDOWNLIST 3
#define CBS_OWNERDRAWFIXED 0x10
#define CBS_OWNERDRAWVARIABLE 0x20
#define CBS_AUTOHSCROLL 0x40
#define CBS_SORT 0x100
#define CBS_HASSTRINGS 0x200
#define CBS_NOINTEGRALHEIGHT 0x400
#define CBS_DISABLENOSCROLL 0x800
#define CBS_UPPERCASE 0x2000
#define CBS_LOWERCASE 0x4000
enum { CB_GETEDITSEL = 0x140, CB_LIMITTEXT, CB_SETEDITSEL, CB_ADDSTRING, CB_DELETESTRING, CB_DIR, CB_GETCOUNT, CB_GETCURSEL,
       CB_GETLBTEXT, CB_GETLBTEXTLEN, CB_INSERTSTRING, CB_RESETCONTENT, CB_FINDSTRING, CB_SELECTSTRING, CB_SETCURSEL,
       CB_SHOWDROPDOWN, CB_GETITEMDATA, CB_SETITEMDATA, CB_GETDROPPEDCONTROLRECT, CB_SETITEMHEIGHT, CB_GETITEMHEIGHT,
       CB_SETEXTENDEDUI, CB_GETEXTENDEDUI, CB_GETDROPPEDSTATE, CB_FINDSTRINGEXACT, CB_SETLOCALE, CB_GETLOCALE,
       CB_GETTOPINDEX, CB_SETTOPINDEX, CB_GETHORIZONTALEXTENT, CB_SETHORIZONTALEXTENT, CB_GETDROPPEDWIDTH,
       CB_SETDROPPEDWIDTH, CB_INITSTORAGE, CB_GETCOMBOBOXINFO = 0x164 };
#define CB_SETMINVISIBLE 0x1701
#define CB_GETMINVISIBLE 0x1702
#define CBN_SELCHANGE 1
#define CBN_DBLCLK 2
#define CBN_SETFOCUS 3
#define CBN_KILLFOCUS 4
#define CBN_EDITCHANGE 5
#define CBN_EDITUPDATE 6
#define CBN_DROPDOWN 7
#define CBN_CLOSEUP 8
#define CBN_SELENDOK 9
#define CBN_SELENDCANCEL 10
#define CB_ERR (-1)
#define EN_CHANGE 0x300
#define EN_UPDATE 0x400

typedef struct {
    HWND edit, list;                      /* child EDIT (simple, dropdown); list: child (simple) or popup ComboLBox */
    int field_h, drop_h, drop_w;          /* the field's height, the dropped list's height (template cy) */
    int dropped, focused, hot, pressed, ready, minvis, extui, setting;
    WNDPROC edit_proc;                    /* the subclassed edit's own procedure */
} cb_t;

static int cb_type(UINT st) { return st & 3; }

static void cb_edit_from_list(HWND h, cb_t *c)
{
    if (!c->edit) return;
    int i = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
    wchar buf[512];
    buf[0] = 0;
    if (i >= 0 && send_msg(c->list, LB_GETTEXTLEN, (WPARAM)i, 0) < 511) send_msg(c->list, LB_GETTEXT, (WPARAM)i, (LPARAM)buf);
    c->setting = 1;
    send_msg(c->edit, WM_SETTEXT, 0, (LPARAM)buf);
    c->setting = 0;
    send_msg(c->edit, 0x00B1, 0, -1);                                 /* EM_SETSEL all */
    (void)h;
}

/* the width of the arrow's part and the text's inset: programs that measured a box themselves counted on 17 and 3 pixels */
static int cb_arrow(int W) { return W >= 110 ? 34 : 22; }
static int cb_inset(int W) { return W >= 110 ? 11 : 6; }
static void cb_layout(HWND h, cb_t *c, wnd_info *wi)
{
    int W = wi->client_cx;
    if (cb_type(wi->style) == CBS_SIMPLE) {
        if (c->edit) SetWindowPos_(c->edit, 1, 1, W - 2, c->field_h - 2);
        if (c->list) SetWindowPos_(c->list, 0, c->field_h + 2, W, wi->client_cy - c->field_h - 2);
    } else if (c->edit) SetWindowPos_(c->edit, W >= 110 ? 6 : 3, 3, W - cb_arrow(W) - (W >= 110 ? 6 : 3), c->field_h - 6);
    (void)h;
}

static void cb_paint(HWND h, cb_t *c, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    if (wi->exstyle & 0x2000) SYS(NtDCAttr, dc, DA_TEXTALIGN, 0x100);              /* WS_EX_RTLREADING: TA_RTLREADING */
    int W = wi->client_cx, H = c->field_h, type = cb_type(wi->style), en = !(wi->style & WS_DISABLED);
    u32 bg = parent_bg(h, dc, WM_CTLCOLORSTATIC, TH_FACE);
    pd_fill(dc, 0, 0, W, wi->client_cy, bg);
    if (type == CBS_SIMPLE) {
        pd_round(dc, PD_FILL_ROUND, 0, 0, W, H, 4, c->focused ? TH_ACCENT : TH_CTRL_BORDER);
        pd_round(dc, PD_FILL_ROUND, 1, 1, W - 1, H - 1, 3, 0xFFFFFF);
        EndPaint(h, &ps);
        return;
    }
    u32 fill = !en ? 0xF3F0ED : c->pressed || c->dropped ? 0xF0EBE6 : c->hot ? 0xF7F3EF : 0xFDFCFB;
    pd_round(dc, PD_FILL_ROUND, 0, 0, W, H, 5, en ? TH_CTRL_BORDER : 0xE0D8D0);
    pd_round(dc, PD_FILL_ROUND, 1, 1, W - 1, H - 1, 4, type == CBS_DROPDOWN ? 0xFFFFFF : fill);
    if (type == CBS_DROPDOWN) pd_round(dc, PD_FILL_ROUND, W - cb_arrow(W), 2, W - 2, H - 2, 3, fill);
    if (en && (c->focused || c->dropped)) pd_fill(dc, 3, H - 2, W - 3, H, TH_ACCENT);
    else if (en) pd_fill(dc, 4, H - 1, W - 4, H, 0xB9AB9C);
    /* the chevron */
    float cx = W - cb_arrow(W) / 2.0f - 0.5f, cy = H / 2.0f;
    u32 ch = en ? 0x5A4A3E : 0xB8ACA0;
    for (int k = 0; k < 2; k++) {
        pd_line(dc, cx - 4.5f, cy - 2.0f + k * 0.6f, cx, cy + 2.5f + k * 0.6f, ch);
        pd_line(dc, cx, cy + 2.5f + k * 0.6f, cx + 4.5f, cy - 2.0f + k * 0.6f, ch);
    }
    if (type == CBS_DROPDOWNLIST) {
        int i = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
        if (wi->style & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) {
            DRAWITEMSTRUCT di;
            memset(&di, 0, sizeof di);
            di.CtlType = ODT_COMBOBOX; di.CtlID = (UINT)wi->id; di.itemID = (UINT)i; di.itemAction = ODA_DRAWENTIRE;
            di.itemState = ODS_COMBOBOXEDIT | (c->focused && !c->dropped ? ODS_SELECTED | ODS_FOCUS : 0) | (en ? 0 : ODS_DISABLED);
            di.hwndItem = h; di.hDC = dc; di.rcItem.left = 4; di.rcItem.top = 3; di.rcItem.right = W - cb_arrow(W); di.rcItem.bottom = H - 3;
            di.itemData = i >= 0 ? (ULONG_PTR)send_msg(c->list, LB_GETITEMDATA, (WPARAM)i, 0) : 0;
            if (wi->parent) send_msg(wi->parent, WM_DRAWITEM, di.CtlID, (LPARAM)&di);
        } else if (i >= 0) {
            wchar buf[512];
            buf[0] = 0;
            if (send_msg(c->list, LB_GETTEXTLEN, (WPARAM)i, 0) < 511) send_msg(c->list, LB_GETTEXT, (WPARAM)i, (LPARAM)buf);
            int fh = pd_widths(dc)[95];
            RECT clip = { 2, 2, W - cb_arrow(W) - 2, H - 2 };
            SYS(NtClip, dc, 1, 0, 0, &clip);
            pd_text(dc, cb_inset(W), (H - fh) / 2, en ? TH_CTRL_TEXT : 0xA89C90, buf, wlen(buf));
            SYS(NtClip, dc, 0, 0);
        }
    }
    EndPaint(h, &ps);
}

static void cb_notify(HWND h, int code) { notify_parent(h, code); }

/* the drop-down: show the popup list under the field and run a small modal loop */
static void cb_close(HWND h, cb_t *c, int ok);
static void cb_drop(HWND h, cb_t *c)
{
    wnd_info wi;
    if (c->dropped || !info(h, &wi) || cb_type(wi.style) == CBS_SIMPLE || !c->list) return;
    cb_notify(h, CBN_DROPDOWN);
    RECT wr, wa;
    SYS(NtGetRect, h, 1, &wr);
    SYS(NtMetrics, 1, 0, &wa);
    lb_t *l = ctl_state(c->list, sizeof(lb_t));
    int n = (int)send_msg(c->list, LB_GETCOUNT, 0, 0), ih = l && l->ih ? l->ih : 20;
    int want = c->drop_h - c->field_h;
    int minvis = c->minvis > 0 ? c->minvis : 30;
    if (want < ih * (n < minvis ? n : minvis) && n) want = ih * (n < minvis ? n : minvis);
    if (want > ih * (n ? n : 1)) want = ih * (n ? n : 1);
    if (want < ih) want = ih;
    if (want > ih * 30) want = ih * 30;
    int lw = c->drop_w > wr.right - wr.left ? c->drop_w : wr.right - wr.left;
    int x = wr.left, y = wr.top + c->field_h + 2, hgt = want + 2;
    if (y + hgt > wa.bottom && wr.top - hgt - 2 >= wa.top) y = wr.top - hgt - 2;
    if (x + lw > wa.right) x = wa.right - lw;
    if (x < 0) x = 0;
    SetWindowPos_(c->list, x, y, lw, hgt);
    lb_t *ll = ctl_state(c->list, sizeof(lb_t));
    if (ll) { wnd_info li; info(c->list, &li); ll->hot = -1; lb_show(c->list, ll, &li, ll->cur < 0 ? 0 : ll->cur); lb_scrollbar(c->list, ll, &li); }
    SYS(NtShowWindow, c->list, SW_SHOWNA);
    deliver_sent();
    c->dropped = 1;
    inval(h);
    int init_sel = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
    gui_log("[gui] combobox dropped: %d items at %d,%d size %dx%d item height %d\n", n, x, y, lw, hgt, ih);

    /* the loop: the combo box keeps the mouse */
    SetCapture(h);
    int done = 0, ok = 0;
    while (!done && IsWindow(h) && IsWindow(c->list)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { SYS(NtPostMessage, 0, WM_QUIT, m.wParam, 0, 2); break; }
        if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST && m.message != WM_MOUSEWHEEL) {
            POINT p = { (short)(m.lParam & 0xFFFF), (short)(m.lParam >> 16) };
            to_screen(m.hwnd, &p);
            RECT lr;
            SYS(NtGetRect, c->list, 1, &lr);
            int in = p.x >= lr.left && p.x < lr.right && p.y >= lr.top && p.y < lr.bottom;
            POINT lp = p;
            SYS(NtMapPoints, 0, c->list, &lp, 1);
            wnd_info li;
            info(c->list, &li);
            int on_sb = in && lp.x >= li.client_cx;
            if (m.message == WM_MOUSEMOVE) {
                if (in && !on_sb && ll) {
                    int i = ll->top + lp.y / ll->ih;
                    if (i >= 0 && i < ll->n && i != ll->cur) { ll->cur = i; ll->caret = i; InvalidateRect(c->list, NULL, FALSE); }
                }
            } else if (m.message == WM_LBUTTONDOWN || m.message == WM_LBUTTONDBLCLK) {
                if (on_sb) {
                    sb_nc_click(c->list, HTVSCROLL, (LPARAM)(((u32)(u16)p.y << 16) | (u16)p.x));
                    SetCapture(h);
                } else if (!in) {
                    int on_field = p.x >= wr.left && p.x < wr.right && p.y >= wr.top && p.y < wr.top + c->field_h;
                    done = 1; ok = 0;
                    (void)on_field;
                }
            } else if (m.message == WM_LBUTTONUP) {
                if (in && !on_sb) { done = 1; ok = 1; }
            }
            continue;
        }
        if (m.message == WM_MOUSEWHEEL) { send_msg(c->list, WM_MOUSEWHEEL, m.wParam, m.lParam); continue; }
        if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
            UINT vk = (UINT)m.wParam;
            if (vk == VK_ESCAPE) { done = 1; ok = 0; }
            else if (vk == VK_RETURN || vk == VK_F4_ || (m.message == WM_SYSKEYDOWN && (vk == VK_UP || vk == VK_DOWN))) { done = 1; ok = 1; }
            else if (vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END) {
                if (ll) { wnd_info li; info(c->list, &li); lb_key(c->list, ll, &li, vk); }
            }
            continue;
        }
        if (m.message == WM_CHAR || m.message == WM_KEYUP || m.message == WM_SYSKEYUP || m.message == WM_SYSCHAR) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if ((HWND)SYS(NtFocus, FOC_GETCAPTURE, 0) == h) ReleaseCapture();
    if (!IsWindow(h)) return;
    if (!ok && ll && (int)send_msg(c->list, LB_GETCURSEL, 0, 0) != init_sel) { ll->cur = init_sel; ll->caret = init_sel < 0 ? 0 : init_sel; }
    cb_close(h, c, ok && (int)send_msg(c->list, LB_GETCURSEL, 0, 0) != init_sel ? 2 : ok);
}
static void cb_close(HWND h, cb_t *c, int ok)
{
    if (!c->dropped) return;
    c->dropped = 0;
    SYS(NtShowWindow, c->list, SW_HIDE);
    deliver_sent();
    inval(h);
    int i = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
    char t[120] = "";
    if (i >= 0) { wchar w[120]; w[0] = 0; if (send_msg(c->list, LB_GETTEXTLEN, (WPARAM)i, 0) < 119) send_msg(c->list, LB_GETTEXT, (WPARAM)i, (LPARAM)w); w2a(w, t, sizeof t); }
    gui_log("[gui] combobox closed: %s, selection %d [%s]\n", ok ? "chosen" : "cancelled", i, t);
    if (ok) {
        cb_notify(h, CBN_SELENDOK);
        if (ok == 2) { cb_edit_from_list(h, c); cb_notify(h, CBN_SELCHANGE); }
    } else cb_notify(h, CBN_SELENDCANCEL);
    cb_notify(h, CBN_CLOSEUP);
}

/* the edit inside a CBS_DROPDOWN combo box: arrows and F4 belong to the combo box */
static LRESULT WINAPI ComboEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    HWND combo = GetParent(h);
    cb_t *c = ctl_state(combo, 0);
    WNDPROC base = c && c->edit_proc ? c->edit_proc : DefWindowProcW;
    if (c && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && (wp == VK_UP || wp == VK_DOWN || wp == VK_F4_ || wp == VK_PRIOR || wp == VK_NEXT)) {
        send_msg(combo, msg, wp, lp);
        return 0;
    }
    if (c && msg == WM_SETFOCUS) { c->focused = 1; inval(combo); cb_notify(combo, CBN_SETFOCUS); }
    if (c && msg == WM_KILLFOCUS) { c->focused = 0; inval(combo); cb_notify(combo, CBN_KILLFOCUS); }
    return base(h, msg, wp, lp);
}

static LRESULT WINAPI ComboBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    cb_t *c = ctl_state(h, sizeof(cb_t));
    wnd_info wi;
    if (!c || !info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    UINT st = wi.style;
    int type = cb_type(st);
    switch (msg) {
    case WM_NCCREATE:                                                /* WS_VSCROLL / WS_HSCROLL belong to the list, not the field */
        if (wi.style & (WS_VSCROLL | WS_HSCROLL)) SYS(NtSetLong, h, KA((s64)-16), wi.style & ~(WS_VSCROLL | WS_HSCROLL), 4, 1);
        return DefWindowProcW(h, msg, wp, lp);
    case WM_CREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        HDC dc = GetDC(h);
        int fh = pd_widths(dc)[95];
        ReleaseDC(h, dc);
        c->field_h = fh + 12;
        c->drop_h = cs ? cs->cy : 150;
        UINT lst = WS_VSCROLL | LBS_NOTIFY | ((st & CBS_SORT) ? LBS_SORT : 0) | ((st & CBS_HASSTRINGS) ? LBS_HASSTRINGS : 0) |
                   ((st & CBS_OWNERDRAWFIXED) ? LBS_OWNERDRAWFIXED : 0) | ((st & CBS_OWNERDRAWVARIABLE) ? LBS_OWNERDRAWVARIABLE : 0) |
                   ((st & CBS_DISABLENOSCROLL) ? LBS_DISABLENOSCROLL : 0) | LBS_COMBOBOX;
        if (type == CBS_SIMPLE) {
            c->list = CreateWindowExW(0, (const wchar *)L"ListBox", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER | lst, 0, c->field_h + 2,
                                      wi.client_cx, wi.client_cy - c->field_h - 2, h, (HMENU)1000, NULL, NULL);
            lb_t *l = ctl_state(c->list, sizeof(lb_t));
            if (l) l->combo = h;
        } else {
            HWND top = (HWND)SYS(NtQuery, Q_GETANCESTOR, h);
            c->list = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, (const wchar *)L"ComboLBox", NULL, WS_POPUP | WS_BORDER | lst,
                                      0, 0, 100, 100, top, NULL, NULL, (void *)h);
            /* the field is one line high; the template's height is the dropped list's */
            SYS(NtSetWindowPos, h, 0, 0, KA((u32)wi.cx) | KA((u32)c->field_h) << 32, 2 | 4 | 0x10);
            deliver_sent();
        }
        if (type != CBS_DROPDOWNLIST) {
            UINT est = WS_CHILD | WS_VISIBLE | ((st & CBS_AUTOHSCROLL) ? 0x80 : 0) | ((st & CBS_UPPERCASE) ? 8 : 0) | ((st & CBS_LOWERCASE) ? 0x10 : 0);
            c->edit = CreateWindowExW(0, (const wchar *)L"EDIT", cs && cs->lpszName && !IS_INTRES(cs->lpszName) ? cs->lpszName : NULL, est,
                                      6, 3, 50, 20, h, (HMENU)1001, NULL, NULL);
            if (c->edit) {
                c->edit_proc = (WNDPROC)SYS(NtGetLong, c->edit, KA((s64)-4), 8);
                SYS(NtSetLong, c->edit, KA((s64)-4), KA(ComboEditProc), 8, 1);
            }
        }
        HFONT f = (HFONT)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_FONT), 8);
        if (f) { if (c->edit) send_msg(c->edit, WM_SETFONT, (WPARAM)f, 0); if (c->list) send_msg(c->list, WM_SETFONT, (WPARAM)f, 0); }
        info(h, &wi);
        cb_layout(h, c, &wi);
        c->ready = 1;
        return 0;
    }
    case WM_DESTROY:
        if (c->list && type != CBS_SIMPLE && IsWindow(c->list)) DestroyWindow(c->list);
        c->list = NULL;
        return 0;
    case WM_SIZE:
        if (c->ready && type != CBS_SIMPLE && wi.cy != c->field_h) {    /* a new height is the dropped list's; the field stays one line */
            c->drop_h = wi.cy;
            SYS(NtSetWindowPos, h, 0, 0, KA((u32)wi.cx) | KA((u32)c->field_h) << 32, 2 | 4 | 0x10);
            deliver_sent();
            return 0;
        }
        if (c->ready) cb_layout(h, c, &wi);
        return 0;
    case WM_SETFONT:
        DefWindowProcW(h, msg, wp, lp);
        if (c->edit) send_msg(c->edit, WM_SETFONT, wp, lp);
        if (c->list) send_msg(c->list, WM_SETFONT, wp, lp);
        inval(h);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: cb_paint(h, c, &wi); return 0;
    case WM_ENABLE: if (c->edit) EnableWindow(c->edit, (BOOL)wp); inval(h); return 0;
    case WM_SETFOCUS:
        if (c->edit) { SetFocus(c->edit); return 0; }
        c->focused = 1; inval(h); cb_notify(h, CBN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        if (c->edit) return 0;
        c->focused = 0; inval(h); cb_notify(h, CBN_KILLFOCUS);
        return 0;
    case WM_GETDLGCODE: return 0x1 | 0x80;
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        int in = x >= 0 && y >= 0 && x < wi.client_cx && y < c->field_h;
        if (in != c->hot) { c->hot = in; inval(h); }
        return 0;
    }
    case WM_MOUSELEAVE: if (c->hot) { c->hot = 0; inval(h); } return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        if (type == CBS_SIMPLE) return 0;
        int x = (short)(lp & 0xFFFF);
        if (type == CBS_DROPDOWN && x < wi.client_cx - cb_arrow(wi.client_cx)) return 0;
        if (GetFocus() != h && !(c->edit && GetFocus() == c->edit)) SetFocus(c->edit ? c->edit : h);
        if (c->dropped) return 0;
        cb_drop(h, c);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (type == CBS_DROPDOWNLIST && !c->dropped && (GetFocus() == h)) send_msg(h, WM_KEYDOWN, (short)(wp >> 16) > 0 ? VK_UP : VK_DOWN, 0);
        return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        UINT vk = (UINT)wp;
        if (vk == VK_F4_ || (msg == WM_SYSKEYDOWN && (vk == VK_DOWN || vk == VK_UP))) { if (type != CBS_SIMPLE) cb_drop(h, c); return 0; }
        if (msg == WM_SYSKEYDOWN) return DefWindowProcW(h, msg, wp, lp);
        if (vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END) {
            lb_t *l = ctl_state(c->list, sizeof(lb_t));
            int before = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
            if (l) { wnd_info li; info(c->list, &li); lb_key(c->list, l, &li, vk); }
            if ((int)send_msg(c->list, LB_GETCURSEL, 0, 0) != before) { cb_edit_from_list(h, c); inval(h); cb_notify(h, CBN_SELCHANGE); }
        }
        return 0;
    }
    case WM_CHAR:
        if (type == CBS_DROPDOWNLIST && wp > ' ') {
            wchar s[2] = { (wchar)wp, 0 };
            int cur = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
            int i = (int)send_msg(c->list, LB_FINDSTRING, (WPARAM)cur, (LPARAM)s);
            if (i >= 0 && i != cur) { send_msg(c->list, LB_SETCURSEL, (WPARAM)i, 0); inval(h); cb_notify(h, CBN_SELCHANGE); }
        }
        return 0;
    case WM_COMMAND: {
        HWND from = (HWND)lp;
        int code = (int)(wp >> 16);
        if (from == c->edit && c->edit) {
            if (code == EN_CHANGE && !c->setting) cb_notify(h, CBN_EDITCHANGE);
            else if (code == EN_UPDATE) cb_notify(h, CBN_EDITUPDATE);
        } else if (from == c->list) {
            if (code == LBN_SELCHANGE && type == CBS_SIMPLE) { cb_edit_from_list(h, c); cb_notify(h, CBN_SELCHANGE); }
            else if (code == LBN_DBLCLK) cb_notify(h, CBN_DBLCLK);
        }
        return 0;
    }
    case WM_SETTEXT:
        if (c->edit) return send_msg(c->edit, WM_SETTEXT, wp, lp);
        { int i = (int)send_msg(c->list, LB_FINDSTRINGEXACT, (WPARAM)-1, lp); if (i >= 0) { send_msg(c->list, LB_SETCURSEL, (WPARAM)i, 0); inval(h); } return i >= 0; }
    case WM_GETTEXT: case WM_GETTEXTLENGTH: {
        if (c->edit) return send_msg(c->edit, msg, wp, lp);
        int i = (int)send_msg(c->list, LB_GETCURSEL, 0, 0);
        if (i < 0) { if (msg == WM_GETTEXT && wp && lp) ((wchar *)lp)[0] = 0; return 0; }
        int n = (int)send_msg(c->list, LB_GETTEXTLEN, (WPARAM)i, 0);
        if (msg == WM_GETTEXTLENGTH) return n;
        wchar *b = proc_alloc((size_t)n * 2 + 2);
        if (!b) return 0;
        send_msg(c->list, LB_GETTEXT, (WPARAM)i, (LPARAM)b);
        int k = n < (int)wp - 1 ? n : (int)wp - 1;
        if (k < 0) k = 0;
        if (wp && lp) { memcpy((wchar *)lp, b, (size_t)k * 2); ((wchar *)lp)[k] = 0; }
        proc_free(b);
        return k;
    }
    /* ---- CB_* -> the list ---- */
    case CB_ADDSTRING: return send_msg(c->list, LB_ADDSTRING, wp, lp);
    case CB_INSERTSTRING: return send_msg(c->list, LB_INSERTSTRING, wp, lp);
    case CB_DELETESTRING: return send_msg(c->list, LB_DELETESTRING, wp, lp);
    case CB_RESETCONTENT: send_msg(c->list, LB_RESETCONTENT, 0, 0); if (c->edit) send_msg(c->edit, WM_SETTEXT, 0, (LPARAM)L""); inval(h); return 0;
    case CB_GETCOUNT: return send_msg(c->list, LB_GETCOUNT, 0, 0);
    case CB_GETCURSEL: return send_msg(c->list, LB_GETCURSEL, 0, 0);
    case CB_SETCURSEL: { LRESULT r = send_msg(c->list, LB_SETCURSEL, wp, 0); if ((int)wp == -1 && c->edit) send_msg(c->edit, WM_SETTEXT, 0, (LPARAM)L""); else cb_edit_from_list(h, c); inval(h); return r; }
    case CB_GETLBTEXT: return send_msg(c->list, LB_GETTEXT, wp, lp);
    case CB_GETLBTEXTLEN: return send_msg(c->list, LB_GETTEXTLEN, wp, lp);
    case CB_FINDSTRING: return send_msg(c->list, LB_FINDSTRING, wp, lp);
    case CB_FINDSTRINGEXACT: return send_msg(c->list, LB_FINDSTRINGEXACT, wp, lp);
    case CB_SELECTSTRING: { LRESULT r = send_msg(c->list, LB_SELECTSTRING, wp, lp); if (r >= 0) cb_edit_from_list(h, c); inval(h); return r; }
    case CB_GETITEMDATA: return send_msg(c->list, LB_GETITEMDATA, wp, 0);
    case CB_SETITEMDATA: return send_msg(c->list, LB_SETITEMDATA, wp, lp);
    case CB_SETITEMHEIGHT: if ((int)wp == -1) { c->field_h = (int)lp + 6; return 0; } return send_msg(c->list, LB_SETITEMHEIGHT, 0, lp);
    case CB_GETITEMHEIGHT: if ((int)wp == -1) return c->field_h - 6; return send_msg(c->list, LB_GETITEMHEIGHT, 0, 0);
    case CB_GETTOPINDEX: return send_msg(c->list, LB_GETTOPINDEX, 0, 0);
    case CB_SETTOPINDEX: return send_msg(c->list, LB_SETTOPINDEX, wp, 0);
    case CB_SHOWDROPDOWN: if (wp) cb_drop(h, c); else cb_close(h, c, 0); return TRUE;
    case CB_GETDROPPEDSTATE: return c->dropped;
    case CB_GETDROPPEDCONTROLRECT: if (lp) { SYS(NtGetRect, h, 1, (RECT *)lp); ((RECT *)lp)->bottom = ((RECT *)lp)->top + c->drop_h; } return TRUE;
    case CB_SETEXTENDEDUI: c->extui = wp != 0; return 0;
    case CB_GETEXTENDEDUI: return c->extui;
    case CB_LIMITTEXT: if (c->edit) send_msg(c->edit, 0x00C5, wp, 0); return TRUE;
    case CB_GETEDITSEL: return c->edit ? send_msg(c->edit, 0x00B0, wp, lp) : CB_ERR;
    case CB_SETEDITSEL: if (!c->edit) return CB_ERR; send_msg(c->edit, 0x00B1, (WPARAM)(s64)(short)(lp & 0xFFFF), (LPARAM)(s64)(short)(lp >> 16)); return TRUE;
    case CB_GETDROPPEDWIDTH: return c->drop_w > wi.cx ? c->drop_w : wi.cx;
    case CB_SETDROPPEDWIDTH: c->drop_w = (int)wp; return c->drop_w;
    case CB_SETMINVISIBLE: c->minvis = (int)wp; return TRUE;
    case CB_GETMINVISIBLE: return c->minvis > 0 ? c->minvis : 30;
    case CB_SETLOCALE: case CB_GETLOCALE: return 0x409;
    case CB_INITSTORAGE: return send_msg(c->list, LB_INITSTORAGE, wp, lp);
    case CB_SETHORIZONTALEXTENT: case CB_GETHORIZONTALEXTENT: return 0;
    case CB_DIR: return CB_ERR;
    case CB_GETCOMBOBOXINFO: {
        struct { DWORD cbSize; RECT rcItem, rcButton; DWORD stateButton; HWND hwndCombo, hwndItem, hwndList; } *ci = (void *)lp;
        if (!ci) return FALSE;
        ci->rcItem.left = 4; ci->rcItem.top = 3; ci->rcItem.right = wi.client_cx - cb_arrow(wi.client_cx); ci->rcItem.bottom = c->field_h - 3;
        ci->rcButton.left = wi.client_cx - cb_arrow(wi.client_cx); ci->rcButton.top = 2; ci->rcButton.right = wi.client_cx - 2; ci->rcButton.bottom = c->field_h - 2;
        ci->stateButton = c->dropped ? 8 : 0; ci->hwndCombo = h; ci->hwndItem = c->edit ? c->edit : h; ci->hwndList = c->list;
        return TRUE;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static BOOL WINAPI GetComboBoxInfo(HWND h, void *ci) { return (BOOL)send_msg(h, CB_GETCOMBOBOXINFO, 0, (LPARAM)ci); }
static int WINAPI GetListBoxInfo(HWND h) { lb_t *l = ctl_state(h, 0); wnd_info wi; return (l && info(h, &wi)) ? lb_vis(l, &wi) : 0; }

/* SendMessageA with list box / combo box strings: convert UTF-8 <-> UTF-16 */
int ctl_ansi_message(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT *r)
{
    int lbm = msg >= LB_ADDSTRING && msg <= LB_ITEMFROMPOINT, cbm = msg >= CB_GETEDITSEL && msg <= CB_INITSTORAGE;
    if (!lbm && !cbm) return 0;
    wnd_info wi;
    if (!info(h, &wi)) return 0;
    int is_lb = lbm && is_kind(h, &wi, ListBoxProc_, (const wchar *)L"ListBox", (const wchar *)L"ComboLBox"), is_cb = cbm && is_kind(h, &wi, ComboBoxProc_, (const wchar *)L"ComboBox", NULL);
    if (!(lbm && is_lb) && !(cbm && is_cb)) return 0;
    UINT st = wi.style;
    int strs = is_lb ? lb_strings(st) : (!(st & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) || (st & CBS_HASSTRINGS));
    if (!strs) return 0;
    switch (msg) {
    case LB_ADDSTRING: case LB_INSERTSTRING: case LB_FINDSTRING: case LB_FINDSTRINGEXACT: case LB_SELECTSTRING:
    case CB_ADDSTRING: case CB_INSERTSTRING: case CB_FINDSTRING: case CB_FINDSTRINGEXACT: case CB_SELECTSTRING: {
        wchar *w = a2w_dup(lp ? (const char *)lp : "");
        *r = send_msg(h, msg, wp, (LPARAM)w);
        proc_free(w);
        return 1;
    }
    case LB_GETTEXT: case CB_GETLBTEXT: {
        int n = (int)send_msg(h, msg == LB_GETTEXT ? LB_GETTEXTLEN : CB_GETLBTEXTLEN, wp, 0);
        if (n < 0) { *r = n; return 1; }
        wchar *w = proc_alloc((size_t)n * 2 + 2);
        if (!w) { *r = -1; return 1; }
        send_msg(h, msg, wp, (LPARAM)w);
        w[n] = 0;
        char *a = w2a_dup(w);
        int k = a ? (int)strlen(a) : 0;
        if (lp && a) memcpy((char *)lp, a, (size_t)k + 1);
        proc_free(a); proc_free(w);
        *r = k;
        return 1;
    }
    case LB_GETTEXTLEN: case CB_GETLBTEXTLEN: {
        int n = (int)send_msg(h, msg, wp, 0);
        if (n < 0) { *r = n; return 1; }
        wchar *w = proc_alloc((size_t)n * 2 + 2);
        if (!w) { *r = n; return 1; }
        send_msg(h, msg == LB_GETTEXTLEN ? LB_GETTEXT : CB_GETLBTEXT, wp, (LPARAM)w);
        w[n] = 0;
        char *a = w2a_dup(w);
        *r = a ? (LRESULT)strlen(a) : n;
        proc_free(a); proc_free(w);
        return 1;
    }
    }
    return 0;
}

PAINTABLE(ListBoxProc)
PAINTABLE(ComboBoxProc)
PAINTABLE(ScrollBarProc)
/* ==== registration ===================================================== */
void ctl2_register_classes(void)
{
    static const struct { const wchar *name; WNDPROC proc; UINT style; u32 cursor; } c[] = {
        { (const wchar *)L"ListBox", ListBoxProc_, CS_DBLCLKS, 32512 },
        { (const wchar *)L"ComboLBox", ListBoxProc_, CS_DBLCLKS, 32512 },
        { (const wchar *)L"ComboBox", ComboBoxProc_, CS_DBLCLKS, 32512 },
        { (const wchar *)L"ScrollBar", ScrollBarProc_, CS_DBLCLKS, 32512 },
    };
    for (int i = 0; i < 4; i++) {
        WNDCLASSEX_ wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc; wc.style = c[i].style; wc.lpfnWndProc = c[i].proc;
        wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | c[i].cursor); wc.lpszClassName = c[i].name;
        SYS(NtRegisterClass, &wc, 1);
    }
}

static int WINAPI DlgDirListW(HWND h, wchar *path, int lb, int st, UINT type) { (void)h; (void)path; (void)lb; (void)st; (void)type; return 0; }
#define E(n) { #n, (void *)n }
static const export_t controls2_exports[] = {
    E(EnableScrollBar), E(GetComboBoxInfo), E(GetListBoxInfo), E(GetScrollBarInfo), E(GetScrollInfo), E(GetScrollPos),
    E(GetScrollRange), E(SetScrollInfo), E(SetScrollPos), E(SetScrollRange), E(ShowScrollBar), E(DlgDirListW),
    { NULL, NULL }
};
USER_DLL(user32_controls2, "user32.dll", controls2_exports);
