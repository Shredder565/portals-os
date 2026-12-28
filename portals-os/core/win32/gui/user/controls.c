/*
 * controls.c - the built-in window classes and MessageBox, in user mode.
 *
 *   BUTTON  push (and default push) buttons, check boxes, radio buttons
 *           (automatic or not, 3-state), group boxes; Windows 11 look in the
 *           Portals colours (rounded, accent-filled default button).
 *   STATIC  text (left/centre/right, word wrap, vertical centre), simple
 *           rectangles and frames, etched lines, an icon.
 *   EDIT    single-line and multi-line text: caret, selection with the mouse
 *           and Shift+arrows, Home/End, Delete/Backspace, Ctrl+A/C/X/V and
 *           Shift+Del/Ins, Ctrl+Ins (the system clipboard, clipbrd.c), the
 *           right-click menu (Cut/Copy/Paste/Delete/Select all), Unicode with
 *           surrogate pairs (one caret step), password, read-only, number
 *           and upper/lower case styles, EN_CHANGE/EN_SETFOCUS/EN_KILLFOCUS.
 *   MessageBox  our own dialog: icon, wrapped text, the standard buttons,
 *           modal (its owner is disabled while it is open).
 * They are registered in every process that creates a window (classes are
 * per process). Programs can subclass them as on Windows.
 */
#include "u.h"

#define BN_CLICKED 0
#define EN_SETFOCUS 0x100
#define EN_KILLFOCUS 0x200
#define EN_CHANGE 0x300
#define EN_MAXTEXT 0x501
#define BM_GETCHECK 0xF0
#define BM_SETCHECK 0xF1
#define BM_GETSTATE 0xF2
#define BM_SETSTATE 0xF3
#define BM_SETSTYLE 0xF4
#define BM_CLICK 0xF5
#define WM_DRAWITEM 0x002B

/* ---- per-control state, found by window handle -------------------------- */
typedef struct ctlnode { struct ctlnode *next; HWND h; void *p; } ctlnode;
static ctlnode *ctls[256];
static volatile LONG ctl_lock;
#define CTL_LOCK() while (__atomic_exchange_n(&ctl_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause")
#define CTL_UNLOCK() __atomic_store_n(&ctl_lock, 0, __ATOMIC_RELEASE)
#define CTL_BUCKET(h) (&ctls[((ULONG_PTR)(h) ^ (ULONG_PTR)(h) >> 8) & 255])

static void *ctl_find(HWND h) { void *p = NULL; CTL_LOCK(); for (ctlnode *n = *CTL_BUCKET(h); n; n = n->next) if (n->h == h) { p = n->p; break; } CTL_UNLOCK(); return p; }
static void *ctl_get(HWND h, size_t size)
{
    void *p = ctl_find(h);
    if (p || !size) return p;
    ctlnode *n = proc_alloc(sizeof *n);
    p = n ? proc_alloc(size) : NULL;
    if (!p) { proc_free(n); return NULL; }
    memset(p, 0, size);
    n->h = h; n->p = p;                                      /* only the window's own thread makes its state */
    CTL_LOCK(); n->next = *CTL_BUCKET(h); *CTL_BUCKET(h) = n; CTL_UNLOCK();
    return p;
}
void *ctl_state(HWND h, size_t size) { return ctl_get(h, size); }   /* for controls2.c and comctl32 */
void ctl_forget(HWND h)
{
    ctlnode *n = NULL;
    CTL_LOCK();
    for (ctlnode **q = CTL_BUCKET(h); *q; q = &(*q)->next) if ((*q)->h == h) { n = *q; *q = n->next; break; }
    CTL_UNLOCK();
    if (n) { proc_free(n->p); proc_free(n); }
}

static int info(HWND h, wnd_info *i) { return (int)SYS(NtWndInfo, h, i); }
static void notify(HWND h, int code)
{
    wnd_info i;
    if (!info(h, &i) || !i.parent) return;
    send_msg(i.parent, WM_COMMAND, ((WPARAM)(u16)code << 16) | (u16)i.id, (LPARAM)h);
}
static void inval(HWND h) { InvalidateRect(h, NULL, TRUE); }

/* The parent's background for a control (WM_CTLCOLORxxx); also sets the text colour in *text. */
static HBRUSH ctl_brush(HWND h, HDC dc, UINT msg)
{
    wnd_info i;
    HBRUSH b = NULL;
    if (info(h, &i) && i.parent) b = (HBRUSH)send_msg(i.parent, msg, (WPARAM)dc, (LPARAM)h);
    if (!b) b = GetSysColorBrush(15);
    if ((ULONG_PTR)b <= 31) b = GetSysColorBrush((int)(ULONG_PTR)b - 1);
    return b;
}
static u32 ctl_bg(HWND h, HDC dc, UINT msg, u32 *text)
{
    LOGBRUSH lb;
    u32 c = TH_FACE;
    if (GetObjectW(ctl_brush(h, dc, msg), sizeof lb, &lb)) c = lb.lbStyle == 1 ? cref2px(GetBkColor(dc)) : cref2px(lb.lbColor);
    if (text) *text = cref2px(GetTextColor(dc));
    return c;
}
/* fills with that brush itself: it may be hatched, a pattern, or none at all (the parent shows) */
void ctl_fill(HWND h, HDC dc, UINT msg, int l, int t, int r, int b)
{
    const RECT q = { l, t, r, b };
    FillRect(dc, &q, ctl_brush(h, dc, msg));
}

static int text_of(HWND h, wchar *buf, int n) { buf[0] = 0; return (int)SYS(NtText, 0, h, buf, n); }

/* ==== BUTTON ============================================================= */
typedef struct { int check, hot, pressed, captured, drop, shield, quiet; HANDLE img; UINT imgtype; struct { void *il; RECT m; UINT align; } il; RECT margin; wchar *note; } btn_t;
enum { BS_PUSHBUTTON, BS_DEFPUSHBUTTON, BS_CHECKBOX, BS_AUTOCHECKBOX, BS_RADIOBUTTON, BS_3STATE, BS_AUTO3STATE,
       BS_GROUPBOX, BS_USERBUTTON, BS_AUTORADIOBUTTON, BS_PUSHBOX, BS_OWNERDRAW, BS_SPLITBUTTON, BS_DEFSPLITBUTTON, BS_COMMANDLINK, BS_DEFCOMMANDLINK };
#define BS_LEFTTEXT 0x20
#define BS_ICON 0x40
#define BS_BITMAP 0x80
#define BS_PUSHLIKE 0x1000
#define BS_MULTILINE 0x2000
#define BS_NOTIFY 0x4000
static int btn_ispush(UINT style) { const UINT t = style & 0xF; return t == BS_PUSHBUTTON || t == BS_DEFPUSHBUTTON || t == BS_USERBUTTON || t >= BS_PUSHBOX || ((style & BS_PUSHLIKE) && t != BS_GROUPBOX); }
static int btn_isdef(UINT style) { const UINT t = style & 0xF; return t == BS_DEFPUSHBUTTON || t == BS_DEFSPLITBUTTON || t == BS_DEFCOMMANDLINK; }

/* the picture of a button (BM_SETIMAGE or BCM_SETIMAGELIST) */
static int btn_pic(btn_t *b, int *w, int *h)
{
    *w = *h = 0;
    if (b->il.il) { BOOL (WINAPI *gs)(void *, int *, int *) = (void *)find_export(find_dll("comctl32.dll"), "ImageList_GetIconSize"); return gs && gs(b->il.il, w, h); }
    BITMAP bm;
    if (!b->img) return 0;
    if (b->imgtype == 0) { if (!GetObjectW((HGDIOBJ)b->img, sizeof bm, &bm)) return 0; *w = bm.bmWidth; *h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight; return 1; }
    return uicon_size((HICON)b->img, w, h);
}
static void btn_drawpic(btn_t *b, HDC dc, int x, int y, int w, int h, int en, u32 bg)
{
    if (b->il.il) {
        BOOL (WINAPI *dr)(void *, int, HDC, int, int, UINT) = (void *)find_export(find_dll("comctl32.dll"), "ImageList_Draw"); int (WINAPI *cnt)(void *) = (void *)find_export(find_dll("comctl32.dll"), "ImageList_GetImageCount");
        const int n = cnt ? cnt(b->il.il) : 0, want = !en ? 3 : b->pressed ? 2 : b->hot ? 1 : 0;       /* PBS_NORMAL, HOT, PRESSED, DISABLED, ... */
        if (dr) dr(b->il.il, n > want ? want : 0, dc, x, y, 1);
    } else if (b->imgtype == 0) {
        HDC mem = (HDC)SYS(NtCreateCompatibleDC, dc);
        HGDIOBJ old = SelectObject(mem, (HGDIOBJ)b->img);
        blt_args a = { .dst = dc, .x = x, .y = y, .w = w, .h = h, .src = mem, .sw = w, .sh = h, .rop = 0x00CC0020 };
        SYS(NtBlt, &a);
        SelectObject(mem, old);
        SYS(NtDeleteDC, mem);
    } else uicon_draw(dc, x, y, (HICON)b->img, w, h);
    if (!en) for (int j = 0; j < h; j++) for (int i = j & 1; i < w; i += 2) pd_fill(dc, x + i, y + j, x + i + 1, y + j + 1, bg);
}
static void btn_text(HDC dc, const wchar *t, RECT r, UINT style, u32 c, UINT def)      /* def: DT_ alignment without BS_ bits */
{
    const UINT ha = style & 0x300, va = style & 0xC00;
    UINT f = ha == 0x100 ? 0 : ha == 0x200 ? 2 : ha == 0x300 ? 1 : def & 3;
    SetBkMode(dc, 1);
    SetTextColor(dc, px2cref(c));
    if (style & BS_MULTILINE) {
        RECT q = { 0, 0, r.right - r.left, 0 };
        DrawTextW(dc, t, -1, &q, f | 0x10 | 0x400);
        const int y = va == 0x400 ? r.top : va == 0x800 ? r.bottom - q.bottom : r.top + (r.bottom - r.top - q.bottom) / 2;
        r.top = y;
        DrawTextW(dc, t, -1, &r, f | 0x10);
    } else DrawTextW(dc, t, -1, &r, f | 0x20 | (va == 0x400 ? 0 : va == 0x800 ? 8 : 4));
}
static void btn_mark(HDC dc, const btn_t *b, int radio, int en, int bx, int by, int bs)
{
    const u32 acc = b->pressed ? TH_ACCENT_DARK : TH_ACCENT, inside = b->pressed ? 0xE6DED6 : b->hot ? 0xF3EEE9 : 0xFDFCFB, line = en ? 0x8F8277 : 0xC8BCB0;
    const float k = (float)bs / 18;
    if (radio) {
        const float cx = bx + bs / 2.0f, cy = by + bs / 2.0f;
        pd_circle(dc, cx, cy, bs / 2.0f, b->check ? en ? acc : 0xC8BCB0 : line);
        if (b->check) pd_circle(dc, cx, cy, (b->hot ? 5.0f : 4.0f) * k, 0xFFFFFF); else pd_circle(dc, cx, cy, bs / 2.0f - 1, inside);
    } else if (b->check) {
        pd_round(dc, PD_FILL_ROUND, bx, by, bx + bs, by + bs, 4, en ? acc : 0xC8BCB0);
        if (b->check == 1)
            for (int i = 0; i < 2; i++) {
                pd_line(dc, bx + 4.5f * k, by + 9.0f * k + i * 0.7f, bx + 7.5f * k, by + 12.5f * k + i * 0.7f, 0xFFFFFF);
                pd_line(dc, bx + 7.5f * k, by + 12.5f * k + i * 0.7f, bx + 13.5f * k, by + 5.0f * k + i * 0.7f, 0xFFFFFF);
            }
        else pd_fill(dc, bx + bs / 4 + 1, by + bs / 2 - 1, bx + bs - bs / 4 - 1, by + bs / 2 + 1, 0xFFFFFF);
    } else {
        pd_round(dc, PD_FILL_ROUND, bx, by, bx + bs, by + bs, 4, line);
        pd_round(dc, PD_FILL_ROUND, bx + 1, by + 1, bx + bs - 1, by + bs - 1, 3, inside);
    }
}
static LRESULT btn_custom(HWND h, HDC dc, const wnd_info *wi, const btn_t *b, DWORD stage)      /* NM_CUSTOMDRAW, as version 6 of the controls sends it */
{
    struct { HWND from; UINT_PTR id; UINT code; DWORD stage; HDC dc; RECT rc; ULONG_PTR item; UINT state; LPARAM lp; } n;
    memset(&n, 0, sizeof n);
    n.from = h; n.id = wi->id; n.code = (UINT)-12; n.stage = stage; n.dc = dc; n.rc.right = wi->client_cx; n.rc.bottom = wi->client_cy;
    n.state = (b->pressed ? 1u : 0) | (wi->style & WS_DISABLED ? 4u : 0) | (b->check ? 8u : 0) | (GetFocus() == h ? 0x10u : 0) | (btn_isdef(wi->style) ? 0x20u : 0) | (b->hot ? 0x40u : 0);
    return wi->parent ? send_msg(wi->parent, 0x4E, wi->id, (LPARAM)&n) : 0;
}

static void btn_paint(HWND h, btn_t *b, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    const UINT st = wi->style;
    const int type = st & 0xF, en = !(st & WS_DISABLED), W = wi->client_cx, H = wi->client_cy, push = btn_ispush(st), focus = GetFocus() == h;
    u32 txt = TH_CTRL_TEXT;
    if (type == BS_OWNERDRAW) {
        struct { UINT type, id, item, action, state; HWND w; HDC dc; RECT r; ULONG_PTR data; } di = { 4, (UINT)wi->id, 0, 1, (b->pressed ? 1u : 0) | (en ? 0 : 4u) | (focus ? 0x10u : 0), h, dc, { 0, 0, W, H }, 0 };
        ctl_bg(h, dc, WM_CTLCOLORBTN, NULL);
        if (wi->parent) send_msg(wi->parent, WM_DRAWITEM, wi->id, (LPARAM)&di);
        EndPaint(h, &ps);
        return;
    }
    if (wi->exstyle & 0x2000) SYS(NtDCAttr, dc, DA_TEXTALIGN, 0x100);              /* WS_EX_RTLREADING: TA_RTLREADING */
    u32 bg = ctl_bg(h, dc, push ? WM_CTLCOLORBTN : WM_CTLCOLORSTATIC, push ? NULL : &txt);
    if (type != BS_GROUPBOX) ctl_fill(h, dc, push ? WM_CTLCOLORBTN : WM_CTLCOLORSTATIC, 0, 0, W, H);   /* a group box leaves its inside alone (the controls in it show), like Windows */
    const LRESULT cd = btn_custom(h, dc, wi, b, 1);
    if (cd & 4) { EndPaint(h, &ps); return; }                 /* CDRF_SKIPDEFAULT */
    if (cd & 2 && !push) txt = cref2px(GetTextColor(dc));     /* CDRF_NEWFONT: font and colours in the DC may have changed */
    wchar t[512];
    const int len = text_of(h, t, 512), th = pd_widths(dc)[95];
    RECT m = { 0, 0, 0, 0 };
    if (len) DrawTextW(dc, t, -1, &m, 0x20 | 0x400);
    const int tw = m.right;
    int iw, ih;
    const int pic = type != BS_GROUPBOX && btn_pic(b, &iw, &ih), only = pic && !b->il.il && (st & (BS_ICON | BS_BITMAP));
    if (push) {
        const int def = btn_isdef(st) && type != BS_DEFCOMMANDLINK, on = b->check && !btn_isdef(st) && type != BS_PUSHBUTTON, link = type >= BS_COMMANDLINK, flat = (st & 0x8000) != 0;
        u32 fill = def || on ? (b->pressed ? 0xA44E0E : b->hot ? 0xD26A1C : 0xC45F15) : (b->pressed ? 0xECE6E0 : b->hot ? 0xF5F1ED : 0xFDFCFB), border = def || on ? 0xA9500F : TH_CTRL_BORDER;
        txt = def || on ? 0xFFFFFF : TH_CTRL_TEXT;
        if (!en) { fill = 0xF3F0ED; border = 0xE0D8D0; txt = 0xA89C90; }
        if (cd & 2 && en) txt = cref2px(GetTextColor(dc));
        if (!(link || flat) || b->hot || b->pressed) { pd_round(dc, PD_FILL_ROUND, 0, 0, W, H, 5, border); pd_round(dc, PD_FILL_ROUND, 1, 1, W - 1, H - 1, 4, fill); }
        else fill = bg;
        if (!def && !on && en && !link && !flat) pd_fill(dc, 4, H - 1, W - 4, H, 0xB9AB9C);
        if (focus && !def) pd_round(dc, PD_FRAME_ROUND, 2, 2, W - 2, H - 2, 3, TH_ACCENT);
        const int dn = b->pressed ? 1 : 0, split = type == BS_SPLITBUTTON || type == BS_DEFSPLITBUTTON ? 18 : 0;
        RECT r = { 3 + b->margin.left, 1 + b->margin.top + dn, W - 3 - split - b->margin.right, H - 1 - b->margin.bottom + dn };
        if (split) { pd_fill(dc, W - split, 5, W - split + 1, H - 5, def ? 0xE0A070 : TH_CTRL_BORDER); pd_line(dc, W - 13.f, H / 2.f - 1, W - 9.f, H / 2.f + 3, txt); pd_line(dc, W - 9.f, H / 2.f + 3, W - 5.f, H / 2.f - 1, txt); }
        if (link) {                                           /* an arrow, the text, a note below it */
            const float ay = 14 + th / 2.f; const u32 c = en ? TH_ACCENT_DARK : txt;
            if (!pic) { pd_line(dc, 12, ay, 26, ay, c); pd_line(dc, 20, ay - 6, 26, ay, c); pd_line(dc, 20, ay + 6, 26, ay, c); } else btn_drawpic(b, dc, 10, 10, iw, ih, en, fill);
            RECT q = { 36, 14, W - 8, 14 + th + 4 };
            btn_text(dc, t, q, 0x100, en ? 0x7A3C0C : txt, 0);
            if (b->note) { RECT nr = { 36, 14 + th + 6, W - 8, H - 4 }; SetTextColor(dc, px2cref(en ? 0x5A4A3E : txt)); DrawTextW(dc, b->note, -1, &nr, 0x10 | 0x800); }
        } else if (only || (pic && !len)) btn_drawpic(b, dc, r.left + (r.right - r.left - iw) / 2, r.top + (r.bottom - r.top - ih) / 2, iw, ih, en, fill);
        else if (pic) {                                       /* picture and text; BCM_SETIMAGELIST says where (0 left, 1 right, 2 top, 3 bottom, 4 centre) */
            const UINT al = b->il.il ? b->il.align : 0;
            const RECT mg = b->il.m; const int bw = iw + mg.left + mg.right, bh = ih + mg.top + mg.bottom, gap = 5;
            if (al >= 2 && al < 4) {
                const int y = r.top + (r.bottom - r.top - bh - th) / 2, x = r.left + (r.right - r.left - iw) / 2;
                btn_drawpic(b, dc, x, al == 2 ? y + mg.top : y + th + mg.top, iw, ih, en, fill);
                RECT q = { r.left, al == 2 ? y + bh : y, r.right, (al == 2 ? y + bh : y) + th + 2 }; btn_text(dc, t, q, st & ~0xC00u, txt, 1);
            } else if (b->il.il) {                            /* at the button's edge, the text in what is left */
                btn_drawpic(b, dc, al == 1 ? r.right - bw + mg.left : r.left + mg.left, r.top + (r.bottom - r.top - bh) / 2 + mg.top, iw, ih, en, fill);
                if (al == 1) r.right -= bw; else if (al == 0) r.left += bw;
                btn_text(dc, t, r, st, txt, 1);
            } else { const int x = r.left + (r.right - r.left - iw - gap - tw) / 2; btn_drawpic(b, dc, x, r.top + (r.bottom - r.top - ih) / 2, iw, ih, en, fill); r.left = x + iw + gap; btn_text(dc, t, r, st, txt, 0); }
        } else btn_text(dc, t, r, st, txt, 1);
    } else if (type == BS_GROUPBOX) {
        const UINT ha = st & 0x300;
        const int x = ha == 0x200 ? W - 12 - tw : ha == 0x300 ? (W - tw) / 2 : 12;
        pd_round(dc, PD_FRAME_ROUND, 0, th / 2, W, H, 6, TH_CTRL_BORDER);
        if (len) ctl_fill(h, dc, WM_CTLCOLORSTATIC, x - 4, 0, x + tw + 4, th);
        RECT r = { x, 0, W, th + 2 };
        btn_text(dc, t, r, 0x500, en ? txt : 0xA89C90, 0);
    } else {
        /* Room for the look of Windows 11's own programs (18 pixels, a gap of 8) if the text then fits; programs that measured
         * a button themselves counted on 13 pixels and a gap of 4. */
        const int radio = type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON, roomy = only || st & BS_MULTILINE ? W > 60 : tw + 27 <= W, bs = roomy && H >= 18 ? 18 : 14, gap = roomy ? 8 : 4, lt = (st & BS_LEFTTEXT) != 0;
        const UINT va = st & 0xC00; const int by = va == 0x400 ? (th - bs) / 2 > 0 ? (th - bs) / 2 : 0 : va == 0x800 ? H - bs : (H - bs) / 2, bx = lt ? W - bs - 1 : roomy ? 1 : 0;
        btn_mark(dc, b, radio, en, bx, by, bs);
        RECT r = { lt ? 0 : bx + bs + gap, 0, lt ? bx - gap : W, H };
        if (pic) { btn_drawpic(b, dc, r.left, (H - ih) / 2, iw, ih, en, bg); r.left += iw + 5; }
        if (!only) btn_text(dc, t, r, st, en ? txt : 0xA89C90, 0);
        if (focus) pd_fill(dc, r.left, (H + th) / 2, r.left + (tw < r.right - r.left ? tw : r.right - r.left), (H + th) / 2 + 1, TH_ACCENT);
    }
    if (cd & 0x10) btn_custom(h, dc, wi, b, 2);               /* CDRF_NOTIFYPOSTPAINT */
    EndPaint(h, &ps);
}

static void btn_click(HWND h, btn_t *b, wnd_info *wi)
{
    int type = wi->style & 0xF;
    if (type == BS_AUTOCHECKBOX) b->check = !b->check;
    else if (type == BS_AUTO3STATE) b->check = (b->check + 1) % 3;
    else if (type == BS_AUTORADIOBUTTON && wi->parent) {
        /* the other automatic radio buttons of the group: from the WS_GROUP before to the one after */
        HWND kids[512];
        const int n = list_windows(wi->parent, kids, 512);
        int me = -1, a = 0, z = n;
        wnd_info ki;
        for (int i = 0; i < n; i++) if (kids[i] == h) me = i;
        for (int i = me; i >= 0; i--) if (info(kids[i], &ki) && ki.style & WS_GROUP) { a = i; break; }
        for (int i = me + 1; i > 0 && i < n; i++) if (info(kids[i], &ki) && ki.style & WS_GROUP) { z = i; break; }
        for (int i = a; i < z; i++) {
            if (kids[i] == h || !info(kids[i], &ki) || (ki.style & 0xF) != BS_AUTORADIOBUTTON) continue;
            btn_t *o = ctl_get(kids[i], 0);
            if (o && o->check) { o->check = 0; inval(kids[i]); }
        }
        b->check = 1;
    }
    inval(h);
    notify(h, BN_CLICKED);
}

static LRESULT WINAPI ButtonProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    btn_t *b = ctl_get(h, sizeof(btn_t));
    wnd_info wi;
    if (!b || !info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    const int type = wi.style & 0xF, push = btn_ispush(wi.style);
    switch (msg) {
    case WM_NCDESTROY: proc_free(b->note); b->note = NULL; break;
    case WM_NCHITTEST: if (type == BS_GROUPBOX) return -1; break;       /* HTTRANSPARENT: what lies in the group gets the mouse */
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: btn_paint(h, b, &wi); return 0;
    case WM_LBUTTONDBLCLK: if (wi.style & BS_NOTIFY || type == BS_OWNERDRAW || type == BS_RADIOBUTTON) notify(h, 5);       /* BN_DBLCLK */  /* fall through */
    case WM_LBUTTONDOWN:
        if (type == BS_GROUPBOX) return 0;
        { const int q = b->quiet; b->quiet = 1; SetFocus(h); if (!(b = ctl_get(h, 0))) return 0; b->quiet = q; }
        if ((type == BS_SPLITBUTTON || type == BS_DEFSPLITBUTTON) && (short)(lp & 0xFFFF) >= wi.client_cx - 18) {
            struct { HWND from; UINT_PTR id; UINT code; RECT r; } n = { h, wi.id, (UINT)-1248, { 0, 0, wi.client_cx, wi.client_cy } };          /* BCN_DROPDOWN */
            b->pressed = 1; inval(h);
            if (wi.parent) send_msg(wi.parent, 0x4E, wi.id, (LPARAM)&n);
            if ((b = ctl_get(h, 0))) { b->pressed = 0; inval(h); }
            return 0;
        }
        b->pressed = 1; b->captured = 1;
        SetCapture(h);
        inval(h);
        return 0;
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        int in = x >= 0 && y >= 0 && x < wi.cx && y < wi.cy;
        if (b->captured && in != b->pressed) { b->pressed = in; inval(h); }
        if (!b->hot && in) { b->hot = 1; inval(h); }
        if (b->hot && !in && !b->captured) { b->hot = 0; inval(h); }
        return 0;
    }
    case WM_MOUSELEAVE: if (b->hot) { b->hot = 0; inval(h); } return 0;
    case WM_LBUTTONUP:
        if (b->captured) {
            int fire = b->pressed;
            b->captured = 0; b->pressed = 0;
            ReleaseCapture();
            inval(h);
            if (fire) btn_click(h, b, &wi);
        }
        return 0;
    case WM_CAPTURECHANGED: if (b->captured) { b->captured = 0; b->pressed = 0; inval(h); } return 0;
    case WM_KEYDOWN:
        if (wp == VK_SPACE) { b->pressed = 1; inval(h); }
        else if (wp == VK_RETURN && push) btn_click(h, b, &wi);
        return 0;
    case WM_KEYUP:
        if (wp == VK_SPACE && b->pressed) { b->pressed = 0; btn_click(h, b, &wi); }
        return 0;
    case WM_CHAR: return 0;
    case WM_SETFOCUS: case WM_KILLFOCUS: if (msg == WM_KILLFOCUS && b->pressed && !b->captured) b->pressed = 0; inval(h); if (wi.style & BS_NOTIFY) notify(h, msg == WM_SETFOCUS ? 6 : 7);
        /* a radio button says "clicked" when it gets the focus other than by the mouse; Delphi's dialogs (Inno Setup) choose it by that */
        if (msg == WM_SETFOCUS && (type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON) && IsWindow(h) && (b = ctl_get(h, 0)) && !b->quiet) notify(h, BN_CLICKED);
        return 0;
    case 0x00F8: b->quiet = wp != 0; return 0;                               /* BM_SETDONTCLICK: not so */
    case WM_ENABLE: inval(h); return 0;
    case BM_GETCHECK: return b->check;
    case BM_SETCHECK: if (b->check != (int)wp) { b->check = (int)wp; inval(h); } return 0;
    case BM_GETSTATE: return b->check | (b->pressed ? 4 : 0) | (GetFocus() == h ? 8 : 0) | (b->hot ? 0x200 : 0);
    case BM_SETSTATE: b->pressed = wp != 0; inval(h); return 0;
    case BM_SETSTYLE: SYS(NtSetLong, h, KA((s64)-16), (wi.style & ~0xFFFFu) | (UINT)(wp & 0xFFFF), 4, 1); if (lp) inval(h); return 0;
    case BM_CLICK: btn_click(h, b, &wi); return 0;
    case 0xF6: return b->imgtype == wp ? (LRESULT)b->img : 0;                     /* BM_GETIMAGE */
    case 0xF7: { const HANDLE o = b->img; b->img = (HANDLE)lp; b->imgtype = (UINT)wp; inval(h); return (LRESULT)o; }
    case 0x1601: {                                            /* BCM_GETIDEALSIZE */
        SIZE *s = (SIZE *)lp; if (!s) return FALSE;
        wchar t[512]; HDC dc = GetDC(h); RECT m = { 0, 0, 0, 0 };
        if (text_of(h, t, 512)) DrawTextW(dc, t, -1, &m, 0x20 | 0x400);
        const int th = pd_widths(dc)[95]; int iw, ih; ReleaseDC(h, dc);
        const int pic = btn_pic(b, &iw, &ih);
        if (pic) { iw += b->il.m.left + b->il.m.right; ih += b->il.m.top + b->il.m.bottom; }
        if (push) { s->cx = m.right + (m.right ? 24 : 12) + iw + (pic && m.right ? 5 : 0) + b->margin.left + b->margin.right + (type == BS_SPLITBUTTON || type == BS_DEFSPLITBUTTON ? 18 : 0); s->cy = (ih > th ? ih : th) + 10 + b->margin.top + b->margin.bottom; if (type >= BS_COMMANDLINK) { s->cx = m.right + 50; s->cy = th + 28 + (b->note ? th + 6 : 0); } }
        else { s->cx = m.right + 28 + iw; s->cy = th + 4 > 18 ? th + 4 : 18; }
        return TRUE;
    }
    case 0x1602: if (!lp) return FALSE; memcpy(&b->il, (void *)lp, 28); inval(h); return TRUE;
    case 0x1603: if (!lp) return FALSE; memcpy((void *)lp, &b->il, 28); return TRUE;
    case 0x1604: if (!lp) return FALSE; b->margin = *(RECT *)lp; inval(h); return TRUE;
    case 0x1605: if (!lp) return FALSE; *(RECT *)lp = b->margin; return TRUE;
    case 0x1606: b->pressed = wp != 0; inval(h); return TRUE;
    case 0x1609: { const int n = wlen((const wchar *)lp); proc_free(b->note); b->note = proc_alloc((size_t)n * 2 + 2); if (b->note) { memcpy(b->note, (void *)lp, (size_t)n * 2); b->note[n] = 0; } inval(h); return TRUE; }
    case 0x160A: { DWORD *n = (DWORD *)wp; if (!n || !lp || !b->note) return FALSE; wcpy((wchar *)lp, b->note, (int)*n); *n = (DWORD)wlen(b->note) + 1; return TRUE; }
    case 0x160B: return wlen(b->note);
    case 0x160C: b->shield = (int)lp; return 1;               /* BCM_SETSHIELD: noted, not drawn */
    case WM_GETDLGCODE: return btn_isdef(wi.style) ? 0x10 : push ? 0x20 : type == BS_GROUPBOX ? 0x100 : type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON ? 0x40 | 0x2000 : 0x2000;      /* DLGC_BUTTON, RADIOBUTTON, STATIC */
    case WM_SETTEXT: { LRESULT r = DefWindowProcW(h, msg, wp, lp); inval(h); return r; }
    case WM_SETFONT: { LRESULT r = DefWindowProcW(h, msg, wp, lp); inval(h); return r; }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== STATIC ============================================================= */
static LRESULT WINAPI StaticProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        wnd_info wi;
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (!dc || !info(h, &wi)) { EndPaint(h, &ps); return 0; }
        int type = wi.style & 0x1F, W = wi.client_cx, H = wi.client_cy;
        if (wi.exstyle & 0x2000) SYS(NtDCAttr, dc, DA_TEXTALIGN, 0x100);           /* WS_EX_RTLREADING */
        if ((wi.exstyle & 0x1000) && type == 0) type = 2;                          /* WS_EX_RIGHT */
        u32 txt;
        if (type == 4 || type == 5 || type == 6) pd_fill(dc, 0, 0, W, H, type == 4 ? 0x231A13 : type == 5 ? 0xA0948A : 0xFFFFFF);
        else if (type == 7 || type == 8 || type == 9) pd_frame(dc, 0, 0, W, H, type == 7 ? 0x231A13 : type == 8 ? 0xA0948A : 0xFFFFFF);
        else if (type >= 0x10 && type <= 0x12) {                  /* SS_ETCHEDHORZ/VERT/FRAME */
            { ctl_bg(h, dc, WM_CTLCOLORSTATIC, &txt); ctl_fill(h, dc, WM_CTLCOLORSTATIC, 0, 0, W, H); }
            if (type == 0x10) pd_fill(dc, 0, 0, W, 1, TH_CTRL_BORDER);
            else if (type == 0x11) pd_fill(dc, 0, 0, 1, H, TH_CTRL_BORDER);
            else pd_frame(dc, 0, 0, W, H, TH_CTRL_BORDER);
        } else if (type == 3) {                                   /* SS_ICON */
            { ctl_bg(h, dc, WM_CTLCOLORSTATIC, &txt); ctl_fill(h, dc, WM_CTLCOLORSTATIC, 0, 0, W, H); }
            HICON ic = (HICON)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_ICON), 8);
            if (!uicon_draw(dc, 0, 0, ic, 0, 0)) pd_icon(dc, 0, 0, 32, ICON_APP, "A");
        } else if (type == 0xE) {                                 /* SS_BITMAP */
            { ctl_bg(h, dc, WM_CTLCOLORSTATIC, &txt); ctl_fill(h, dc, WM_CTLCOLORSTATIC, 0, 0, W, H); }
            HBITMAP bm = (HBITMAP)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_ICON), 8);
            BITMAP b;
            if (bm && GetObjectW(bm, sizeof b, &b)) {
                HDC mem = (HDC)SYS(NtCreateCompatibleDC, dc);
                HGDIOBJ old = SelectObject(mem, bm);
                blt_args a = { dc, 0, 0, b.bmWidth, b.bmHeight, mem, 0, 0, b.bmWidth, b.bmHeight, 0x00CC0020, 0 };
                SYS(NtBlt, &a);
                SelectObject(mem, old);
                SYS(NtDeleteDC, mem);
            }
        } else {
            { ctl_bg(h, dc, WM_CTLCOLORSTATIC, &txt); ctl_fill(h, dc, WM_CTLCOLORSTATIC, 0, 0, W, H); }
            LOGBRUSH lb;                                         /* with a hollow brush only the text has a background */
            if (!GetObjectW(ctl_brush(h, dc, WM_CTLCOLORSTATIC), sizeof lb, &lb) || lb.lbStyle != 1) SetBkMode(dc, 1);
            SetTextColor(dc, px2cref((wi.style & WS_DISABLED) ? 0xA89C90 : txt));
            wchar t[1024];
            text_of(h, t, 1024);
            RECT rc = { 0, 0, W, H };
            UINT fmt = (type == 1 ? 1 : type == 2 ? 2 : 0) | ((wi.style & 0x80) ? 0x800 : 0);
            if (wi.style & 0x200) fmt |= 0x20 | 4;              /* SS_CENTERIMAGE: one line, vertically centred */
            else if (type == 0xB || type == 0xC) fmt |= 0x20;    /* SS_SIMPLE, SS_LEFTNOWORDWRAP */
            else fmt |= 0x10;                                    /* word wrap */
            if (wi.style & 0xC000) fmt |= 0x8000;               /* SS_ENDELLIPSIS etc. */
            DrawTextW(dc, t, -1, &rc, fmt);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETTEXT: { LRESULT r = DefWindowProcW(h, msg, wp, lp); inval(h); return r; }
    case WM_ENABLE: inval(h); return 0;
    case WM_LBUTTONDOWN: { wnd_info wi; if (info(h, &wi) && (wi.style & 0x100)) notify(h, 0); return 0; }   /* SS_NOTIFY: STN_CLICKED */
    case WM_LBUTTONDBLCLK: { wnd_info wi; if (info(h, &wi) && (wi.style & 0x100)) notify(h, 1); return 0; }
    case 0x0170: case 0x0172: {                                   /* STM_SETICON, STM_SETIMAGE */
        HANDLE img = msg == 0x0170 ? (HANDLE)wp : (HANDLE)lp;
        LRESULT old = (LRESULT)SYS(NtSetLong, h, KA((s64)GWLP_PORTALS_ICON), img, 8, 1);
        wnd_info wi;
        int iw = 32, ih = 32;
        if (info(h, &wi) && !(wi.style & 0x200)) {                /* sized to the image unless SS_CENTERIMAGE */
            BITMAP b;
            if ((wi.style & 0x1F) == 0xE && img && GetObjectW(img, sizeof b, &b)) { iw = b.bmWidth; ih = b.bmHeight; }
            else uicon_size(img, &iw, &ih);
            SYS(NtSetWindowPos, h, 0, 0, KA((u32)iw) | KA((u32)ih) << 32, 2 | 4 | 0x10);
        }
        inval(h);
        return old;
    }
    case 0x0171: case 0x0173: return SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_ICON), 8);       /* STM_GETICON, STM_GETIMAGE */
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== EDIT =============================================================== */
typedef struct {
    wchar *buf; int len, cap;
    int caret, anchor;          /* selection = [min, max) of the two */
    int scrollx, topline;
    int limit, modified, selecting, focused;
    int cw[97];                 /* advances of ' '..'~', height, ascent */
    HWND hwnd;
    struct { u32 cp; int w; } wc[64];    /* advances of other code points (asked from the font when first seen) */
    int *ls, nls, ls_w, wrapw; u32 ls_ver;                /* where the lines begin (ed_starts) */
    int *lay, lay_ls, lay_n, lay_w; u32 ver, lay_ver;     /* the last line laid out (ed_line): left, right edge and level of each unit */
    int trail, side;            /* where directions meet, a place in the text has two on the screen: 1 the caret stands behind the character before it, 0 before the one after it. side: for the next ed_move */
} edit_t;

#define ES_MULTILINE 4
#define ES_UPPERCASE 8
#define ES_LOWERCASE 0x10
#define ES_PASSWORD 0x20
#define ES_NOHIDESEL 0x100
#define ES_READONLY 0x800
#define ES_NUMBER 0x2000

static int ed_selmin(edit_t *e) { return e->caret < e->anchor ? e->caret : e->anchor; }
static int ed_selmax(edit_t *e) { return e->caret > e->anchor ? e->caret : e->anchor; }
static int is_hi(wchar c) { return c >= 0xD800 && c < 0xDC00; }
static int is_lo(wchar c) { return c >= 0xDC00 && c < 0xE000; }

/* the advance of a code point: ASCII from the table, the rest from the font (cached) */
static int cp_wid(edit_t *e, u32 cp)
{
    if (cp == '\t') return e->cw[0] * 4;
    if (cp >= 32 && cp < 127) return e->cw[cp - 32];
    if (cp < 32) return 0;
    int slot = (int)((cp * 2654435761u) >> 26) & 63;
    if (e->wc[slot].cp == cp && e->wc[slot].w > 0) return e->wc[slot].w;
    wchar t[2]; int n = 1, w[2] = { 0, 0 };
    if (cp >= 0x10000) { t[0] = (wchar)(0xD800 + ((cp - 0x10000) >> 10)); t[1] = (wchar)(0xDC00 + ((cp - 0x10000) & 0x3FF)); n = 2; }
    else t[0] = (wchar)cp;
    HDC dc = GetDC(e->hwnd);
    pd_unit_widths(dc, t, n, w);
    ReleaseDC(e->hwnd, dc);
    e->wc[slot].cp = cp; e->wc[slot].w = w[0] > 0 ? w[0] : 1;
    return e->wc[slot].w;
}
/* the advance of the UTF-16 unit at i of the text (a pair counts at its first half) */
static int uwid(edit_t *e, UINT style, int i)
{
    if (style & 0x20) return cp_wid(e, '*');                        /* ES_PASSWORD */
    wchar c = e->buf[i];
    if (is_lo(c) && i > 0 && is_hi(e->buf[i - 1])) return 0;
    if (is_hi(c) && i + 1 < e->len && is_lo(e->buf[i + 1])) return cp_wid(e, 0x10000 + ((u32)(c - 0xD800) << 10) + (e->buf[i + 1] - 0xDC00));
    return cp_wid(e, c);
}

static void ed_metrics(HWND h, edit_t *e)
{
    HDC dc = GetDC(h);
    const int *w = pd_widths(dc);
    memcpy(e->cw, w, sizeof e->cw);
    ReleaseDC(h, dc);
    e->hwnd = h;
    e->ver++;                                   /* another font: lay out again */
    memset(e->wc, 0, sizeof e->wc);
}

static int ed_reserve(edit_t *e, int n)
{
    if (n + 1 <= e->cap) return 1;
    int cap = n + 1 > e->cap * 2 + 64 ? n + 1 : e->cap * 2 + 64;
    wchar *b = proc_alloc((size_t)cap * 2);
    if (!b) return 0;
    if (e->buf) { memcpy(b, e->buf, (size_t)e->len * 2); proc_free(e->buf); }
    e->buf = b; e->cap = cap;
    e->buf[e->len] = 0;
    return 1;
}

/* the lines of a multi-line box: where each begins (0 first). Without ES_AUTOHSCROLL and WS_HSCROLL (wrapw > 0) they also end
 * between words where the box ends, or inside a word that is wider than the box. */
static const int one_line[1];
static const int *ed_starts(edit_t *e)
{
    if (e->ls && e->ls_ver == e->ver && e->ls_w == e->wrapw) return e->ls;
    int n = 1, cap = 64, *l = proc_alloc((size_t)cap * 4), from = 0, brk = 0, x = 0;
    if (!l) { e->nls = 1; return one_line; }
    l[0] = 0;
    for (int i = 0; i < e->len; i++) {
        int at = -1;
        if (e->buf[i] == '\n') at = i + 1;
        else if (e->wrapw > 0 && e->buf[i] != '\r') {
            x += uwid(e, 0, i);
            if (e->buf[i] == ' ' || e->buf[i] == '\t') brk = i + 1;                        /* a space at the end may stick out */
            else if (x > e->wrapw && i > from) { at = brk > from ? brk : i; if (is_lo(e->buf[at]) && at - 1 > from) at--; }
        }
        if (at < 0) continue;
        if (n == cap) { int *q = proc_realloc(l, (size_t)(cap * 2) * 4); if (!q) break; l = q; cap *= 2; }
        l[n++] = at; from = brk = at; x = 0; i = at - 1;
    }
    proc_free(e->ls);
    e->ls = l; e->nls = n; e->ls_ver = e->ver; e->ls_w = e->wrapw;
    return l;
}
static int line_of(edit_t *e, int pos) { const int *l = ed_starts(e); int a = 0, b = e->nls; while (b - a > 1) { const int m = (a + b) / 2; if (l[m] <= pos) a = m; else b = m; } return a; }
static int line_start(edit_t *e, int pos) { const int k = line_of(e, pos); return ed_starts(e)[k]; }
static int line_end(edit_t *e, int pos)                         /* before the line's end characters; a wrapped line's last space does not count */
{
    const int k = line_of(e, pos), *l = ed_starts(e), next = k + 1 < e->nls ? l[k + 1] : e->len;
    while (pos < next && e->buf[pos] != '\n' && e->buf[pos] != '\r') pos++;
    return pos == next && k + 1 < e->nls && pos > l[k] && e->buf[pos - 1] == ' ' ? pos - 1 : pos;
}
static int line_index(edit_t *e, int line) { const int *l = ed_starts(e); return line < 0 ? 0 : line < e->nls ? l[line] : e->len; }
static int line_count(edit_t *e) { ed_starts(e); return e->nls; }

/* A line with right-to-left letters or combining marks (or any line of a WS_EX_RTLREADING box) is
 * laid out as a whole: [0..n) left edges, [n..2n) right edges, [2n..3n) levels. NULL: simple text. */
#define ED_RTL(wi) (((wi)->exstyle & 0x2000) != 0)
static const int *ed_line(edit_t *e, wnd_info *wi, int ls, int le)
{
    const int n = le - ls;
    if (n <= 0 || n > 8192 || (wi->style & ES_PASSWORD)) return NULL;
    if (e->lay && e->lay_ver == e->ver && e->lay_ls == ls && e->lay_n == n) return e->lay;
    if (!ED_RTL(wi) && !w32_text_complex(e->buf + ls, n)) return NULL;
    proc_free(e->lay);
    if (!(e->lay = proc_alloc((size_t)n * 12))) return NULL;
    HDC dc = GetDC(e->hwnd);
    e->lay_w = pd_layout(dc, e->buf + ls, n, ED_RTL(wi) ? TL_RTL : 0, e->lay);
    ReleaseDC(e->hwnd, dc);
    if (e->lay_w < 0) { proc_free(e->lay); e->lay = NULL; return NULL; }
    e->lay_ver = e->ver; e->lay_ls = ls; e->lay_n = n;
    return e->lay;
}
static int text_x(edit_t *e, UINT style, int from, int to);
static int ed_width(edit_t *e, wnd_info *wi, int ls, int le) { return ed_line(e, wi, ls, le) ? e->lay_w : text_x(e, wi->style, ls, le); }
/* the caret at pos of the line [ls, le): the leading edge of the character there or (trail, and at the end) the trailing edge of the one before */
static int ed_x(edit_t *e, wnd_info *wi, int ls, int le, int pos, int trail)
{
    const int *l = ed_line(e, wi, ls, le), n = le - ls, p = pos - ls;
    if (!l) return text_x(e, wi->style, ls, pos);
    if (p < n && (!trail || !p)) return l[2 * n + p] & 1 ? l[n + p] : l[p];
    return l[2 * n + p - 1] & 1 ? l[p - 1] : l[n + p - 1];
}
/* ES_CENTER, ES_RIGHT, WS_EX_RIGHT: where a line that fits begins */
static int ed_off(edit_t *e, wnd_info *wi, int ls, int le)
{
    const int al = wi->style & 3 ? (int)(wi->style & 3) : wi->exstyle & 0x1000 ? 2 : 0;
    if (!al) return 0;
    const int room = wi->client_cx - 8 - ed_width(e, wi, ls, le);
    return room <= 0 ? 0 : al == 1 ? room / 2 : room;
}

static int text_x(edit_t *e, UINT style, int from, int to)
{
    int x = 0;
    for (int i = from; i < to; i++) x += uwid(e, style, i);
    return x;
}

static void ed_caret_xy(edit_t *e, wnd_info *wi, int *x, int *y)
{
    int multi = (wi->style & ES_MULTILINE) != 0, lh = e->cw[95];
    int ls = multi ? line_start(e, e->caret) : 0, le = multi ? line_end(e, ls) : e->len;
    *x = 4 + ed_off(e, wi, ls, le) + ed_x(e, wi, ls, le, e->caret, e->trail) - e->scrollx;
    *y = multi ? 2 + (line_of(e, e->caret) - e->topline) * lh : (wi->client_cy - lh) / 2;
}

static void ed_update_caret(HWND h, edit_t *e, wnd_info *wi)
{
    if (!e->focused) return;
    int cw = wi->client_cx - 8, lh = e->cw[95], multi = (wi->style & ES_MULTILINE) != 0;
    int ls = multi ? line_start(e, e->caret) : 0, le = multi ? line_end(e, ls) : e->len;
    int cx = ed_x(e, wi, ls, le, e->caret, e->trail);
    int ox = e->scrollx, ot = e->topline;
    if (ed_off(e, wi, ls, le) > 0) { cx = 0; e->scrollx = 0; }
    if (e->wrapw) e->scrollx = 0;
    else if (cx - e->scrollx > cw) e->scrollx = cx - cw + cw / 4;
    if (cx < e->scrollx) e->scrollx = cx - cw / 4 > 0 ? cx - cw / 4 : 0;
    if (multi) {
        int ln = line_of(e, e->caret), vis = (wi->client_cy - 4) / lh;
        if (vis < 1) vis = 1;
        if (ln < e->topline) e->topline = ln;
        if (ln >= e->topline + vis) e->topline = ln - vis + 1;
    }
    if (ox != e->scrollx || ot != e->topline) inval(h);
    int x, y;
    ed_caret_xy(e, wi, &x, &y);
    SYS(NtCaret, 4, 0, x, y);
}

static void ed_changed(HWND h, edit_t *e, wnd_info *wi)
{
    e->modified = 1;
    inval(h);
    ed_update_caret(h, e, wi);
    notify(h, EN_CHANGE);
}

/* replace the selection with t[0..n) */
static int ed_replace(HWND h, edit_t *e, wnd_info *wi, const wchar *t, int n, int user)
{
    int a = ed_selmin(e), b = ed_selmax(e);
    wchar *tmp = NULL;
    if (n > 0 && ((user && (wi->style & (ES_UPPERCASE | ES_LOWERCASE | ES_NUMBER))) || !(wi->style & ES_MULTILINE))) {
        tmp = proc_alloc((size_t)n * 2 + 2);
        if (!tmp) return 0;
        int k = 0;
        for (int i = 0; i < n; i++) {
            wchar c = t[i];
            if (!(wi->style & ES_MULTILINE) && (c == '\r' || c == '\n')) continue;
            if (user && (wi->style & ES_NUMBER) && (c < '0' || c > '9')) continue;
            if (user && (wi->style & ES_UPPERCASE) && c >= 'a' && c <= 'z') c = (wchar)(c - 32);
            if (user && (wi->style & ES_LOWERCASE) && c >= 'A' && c <= 'Z') c = (wchar)(c + 32);
            tmp[k++] = c;
        }
        t = tmp; n = k;
    }
    int limit = e->limit > 0 ? e->limit : 0x7FFFFFFE;
    if (e->len - (b - a) + n > limit) { n = limit - (e->len - (b - a)); if (n < 0) n = 0; if (user) notify(h, EN_MAXTEXT); }
    if (!ed_reserve(e, e->len - (b - a) + n)) { proc_free(tmp); return 0; }
    memmove(e->buf + a + n, e->buf + b, (size_t)(e->len - b) * 2);
    if (n) memcpy(e->buf + a, t, (size_t)n * 2);
    e->len += n - (b - a);
    e->buf[e->len] = 0;
    e->caret = e->anchor = a + n;
    e->trail = n > 0;                           /* behind what was typed */
    e->ver++;
    proc_free(tmp);
    return 1;
}

/* is p inside a character: between the halves of a pair, or before a combining mark? */
static int ed_inside(edit_t *e, int p)
{
    static const u16 r[][2] = { { 0x300, 0x36F }, { 0x483, 0x489 }, { 0x591, 0x5BD }, { 0x5BF, 0x5BF }, { 0x5C1, 0x5C2 }, { 0x5C4, 0x5C5 }, { 0x5C7, 0x5C7 }, { 0x610, 0x61A },
        { 0x64B, 0x65F }, { 0x670, 0x670 }, { 0x6D6, 0x6DC }, { 0x6DF, 0x6E4 }, { 0x6E7, 0x6E8 }, { 0x6EA, 0x6ED }, { 0x8D3, 0x8E1 }, { 0x8E3, 0x8FF }, { 0x1AB0, 0x1AFF },
        { 0x1DC0, 0x1DFF }, { 0x20D0, 0x20FF }, { 0xFB1E, 0xFB1E }, { 0xFE00, 0xFE0F }, { 0xFE20, 0xFE2F } };
    if (p <= 0 || p >= e->len) return 0;
    const wchar c = e->buf[p];
    if (c < 0x300) return 0;
    if (is_lo(c)) return is_hi(e->buf[p - 1]);
    if (e->buf[p - 1] == '\n') return 0;
    for (size_t i = 0; i < sizeof r / sizeof *r; i++) if (c >= r[i][0] && c <= r[i][1]) return 1;
    return 0;
}

static int ed_pos_from_xy(edit_t *e, wnd_info *wi, int x, int y)
{
    int lh = e->cw[95], ls = 0, le = e->len;
    if (wi->style & ES_MULTILINE) {
        int ln = y < 2 ? e->topline - 1 : e->topline + (y - 2) / lh;
        if (ln < 0) ln = 0;
        if (ln >= line_count(e)) ln = line_count(e) - 1;
        ls = line_index(e, ln);
        le = line_end(e, ls);
    }
    int tx = x - 4 + e->scrollx - ed_off(e, wi, ls, le), best = ls, px = 0;
    if (ed_line(e, wi, ls, le)) {                                       /* the nearest place the caret can have */
        int bd = 0x7FFFFFFF;
        for (int p = ls; p <= le; p++) {
            if (p > ls && p < le && ed_inside(e, p)) continue;
            for (int t = 0; t < 2; t++) {
                int d = ed_x(e, wi, ls, le, p, t) - tx;
                if (d < 0) d = -d;
                if (d < bd) { bd = d; best = p; e->side = t; }
            }
        }
        return best;
    }
    for (int p = ls; p <= le; p++) {
        if (px <= tx) best = p;
        if (p < le) {
            int w = uwid(e, wi->style, p);
            if (px + w / 2 <= tx) best = p + 1;
            px += w;
        }
    }
    if (best > 0 && best < e->len && is_lo(e->buf[best]) && is_hi(e->buf[best - 1])) best--;    /* never inside a pair */
    return best;
}

/* a multi-line edit with WS_VSCROLL keeps its scroll bar in step (shown disabled when all fits) */
static void ed_sync_scroll(HWND h, edit_t *e, wnd_info *wi)
{
    if (!(wi->style & ES_MULTILINE)) return;
    int lh = e->cw[95] > 0 ? e->cw[95] : 16, vis = (wi->client_cy - 4) / lh;
    if (vis < 1) vis = 1;
    if (wi->style & WS_VSCROLL) {
        struct { UINT cb, mask; int mn, mx; UINT page; int pos, track; } si = { 28, 1 | 2 | 4 | 8, 0, line_count(e) - 1, (UINT)vis, e->topline, 0 };
        SetScrollInfo(h, 1, &si, TRUE);
    }
    if (wi->style & WS_HSCROLL) {
        int maxw = 0;
        for (int p = 0; p < e->len; ) { int le = line_end(e, p), w = ed_width(e, wi, p, le); if (w > maxw) maxw = w; p = le; while (p < e->len && (e->buf[p] == '\r' || e->buf[p] == '\n')) p++; }
        struct { UINT cb, mask; int mn, mx; UINT page; int pos, track; } si = { 28, 1 | 2 | 4 | 8, 0, maxw + 8, (UINT)wi->client_cx, e->scrollx, 0 };
        SetScrollInfo(h, 0, &si, TRUE);
    }
}

int rich_colours(HWND h, u32 *bg, u32 *fg) __attribute__((weak));      /* win32/riched */
void riched_register(WNDPROC edit_proc) __attribute__((weak));
static void ed_paint(HWND h, edit_t *e, wnd_info *wi)
{
    ed_sync_scroll(h, e, wi);
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int lh = e->cw[95], ro = (wi->style & ES_READONLY) || (wi->style & WS_DISABLED), multi = (wi->style & ES_MULTILINE) != 0;
    int W = wi->client_cx, H = wi->client_cy;
    u32 txt = TH_CTRL_TEXT, bg = ro ? 0xF8F5F2 : 0xFFFFFF;
    if (rich_colours && rich_colours(h, &bg, &txt)) ;          /* a rich edit control does not ask its parent */
    else if (wi->parent) {
        HBRUSH b = (HBRUSH)send_msg(wi->parent, ro ? WM_CTLCOLORSTATIC : WM_CTLCOLOREDIT, (WPARAM)dc, (LPARAM)h);
        LOGBRUSH lb;
        if (b && (ULONG_PTR)b > 31 && GetObjectW(b, sizeof lb, &lb) && lb.lbStyle != 1 && !(ro && b == GetSysColorBrush(15))) bg = cref2px(lb.lbColor);
        txt = cref2px(GetTextColor(dc));
    }
    if (wi->style & WS_DISABLED) txt = 0xA89C90;
    pd_fill(dc, 0, 0, W, H, bg);
    RECT clip = { 2, 1, W - 2, H - 1 };
    SYS(NtClip, dc, 1, 0, 0, &clip);
    int smin = ed_selmin(e), smax = ed_selmax(e);
    int show_sel = (e->focused || (wi->style & ES_NOHIDESEL)) && smin != smax;
    int nl = multi ? line_count(e) : 1;
    int y0 = multi ? 2 : (H - lh) / 2;
    int pos = multi ? line_index(e, e->topline) : 0;
    wchar run[256];
    for (int ln = multi ? e->topline : 0; ln < nl; ln++) {
        int y = y0 + (ln - (multi ? e->topline : 0)) * lh;
        if (y > H) break;
        int le = multi ? line_end(e, pos) : e->len;
        int x = 4 + ed_off(e, wi, pos, le) - e->scrollx;
        const int *l = ed_line(e, wi, pos, le);
        if (l) {                                              /* laid out: the line, then its selected parts again in the other colour */
            const int n = le - pos, fl = ED_RTL(wi) ? TL_RTL : 0;
            pd_text_ex(dc, x, y, txt, e->buf + pos, n, fl);
            for (int i = show_sel && smin > pos ? smin - pos : 0; show_sel && i < n && pos + i < smax; ) {
                int a = l[i], b = l[n + i], j = i + 1;
                for (; j < n && pos + j < smax && (l[j] == b || l[n + j] == a); j++) { if (l[j] < a) a = l[j]; if (l[n + j] > b) b = l[n + j]; }
                if (b > a) {
                    RECT part = { x + a, y, x + b, y + lh };
                    pd_fill(dc, x + a, y, x + b, y + lh, e->focused ? TH_ACCENT : 0xD8CCC0);
                    SYS(NtClip, dc, 1, 0, 0, &part);
                    pd_text_ex(dc, x, y, e->focused ? 0xFFFFFF : txt, e->buf + pos, n, fl);
                    SYS(NtClip, dc, 0, 0);
                    SYS(NtClip, dc, 1, 0, 0, &clip);
                }
                i = j;
            }
            x += e->lay_w;
        }
        /* draw runs of characters with the same selection state */
        int i = l ? le : pos;
        while (i < le) {
            int sel = show_sel && i >= smin && i < smax, n = 0, x0 = x;
            while (i < le && n < 255 && (show_sel && i >= smin && i < smax) == sel) {
                wchar c = (wi->style & ES_PASSWORD) ? '*' : e->buf[i];
                if ((wi->style & ES_PASSWORD) && is_lo(e->buf[i]) && i > 0 && is_hi(e->buf[i - 1])) { i++; continue; }
                run[n++] = c == '\t' ? ' ' : c;
                x += uwid(e, wi->style, i);
                i++;
                if (n == 255 && is_hi(c) && i < le) { run[n++] = e->buf[i]; i++; }   /* keep a pair in one run */
            }
            if (x >= 0 && x0 < W) {
                if (sel) pd_fill(dc, x0, y, x, y + lh, e->focused ? TH_ACCENT : 0xD8CCC0);
                pd_text(dc, x0, y, sel && e->focused ? 0xFFFFFF : txt, run, n);
            }
        }
        if (show_sel && multi && le >= smin && le < smax) pd_fill(dc, x, y, x + 4, y + lh, TH_ACCENT);
        pos = le;
        if (pos < e->len && e->buf[pos] == '\r') pos++;
        if (pos < e->len && e->buf[pos] == '\n') pos++;
        if (!multi) break;
    }
    SYS(NtClip, dc, 0, 0);
    if (e->focused && !ro) pd_fill(dc, 0, H - 2, W, H, TH_ACCENT);       /* Windows 11: an accent line under the focused box */
    EndPaint(h, &ps);
}

/* the system clipboard (clipbrd.c): CF_UNICODETEXT, other programs read CF_TEXT too */
static void ed_copy(HWND h, edit_t *e, wnd_info *wi)
{
    int a = ed_selmin(e), b = ed_selmax(e);
    if (a == b || (wi->style & ES_PASSWORD)) return;
    clip_put_text(h, e->buf + a, b - a);
}

static void ed_paste(HWND h, edit_t *e, wnd_info *wi)
{
    int n = 0;
    wchar *t = clip_get_text(h, &n);
    if (!t) return;
    ed_replace(h, e, wi, t, n, 1);
    ed_changed(h, e, wi);
    proc_free(t);
}

static int ed_prev1(edit_t *e, int p)       /* one character back: CR LF and surrogate pairs are one step */
{
    if (p <= 0) return 0;
    if (p >= 2 && e->buf[p - 1] == '\n' && e->buf[p - 2] == '\r') return p - 2;
    if (p >= 2 && is_lo(e->buf[p - 1]) && is_hi(e->buf[p - 2])) return p - 2;
    return p - 1;
}
static int ed_prev(edit_t *e, int p) { do p = ed_prev1(e, p); while (ed_inside(e, p)); return p; }      /* with its combining marks */
static int ed_next1(edit_t *e, int p)
{
    if (p >= e->len) return e->len;
    if (e->buf[p] == '\r' && p + 1 < e->len && e->buf[p + 1] == '\n') return p + 2;
    if (is_hi(e->buf[p]) && p + 1 < e->len && is_lo(e->buf[p + 1])) return p + 2;
    return p + 1;
}
static int ed_next(edit_t *e, int p) { do p = ed_next1(e, p); while (ed_inside(e, p)); return p; }

/* the Left and Right keys move over the character that stands there, whatever its direction */
static int ed_arrow(edit_t *e, wnd_info *wi, int pos, int right)
{
    const int multi = (wi->style & ES_MULTILINE) != 0, ls = multi ? line_start(e, pos) : 0, le = multi ? line_end(e, ls) : e->len, n = le - ls;
    const int *l = ed_line(e, wi, ls, le);
    if (!l) return right ? ed_next(e, pos) : ed_prev(e, pos);
    const int x = ed_x(e, wi, ls, le, pos, e->trail);
    int g = -1;
    for (int i = 0; i < n; i++) {
        if (l[i] >= l[n + i]) continue;
        if (right ? l[i] >= x && (g < 0 || l[i] < l[g]) : l[n + i] <= x && (g < 0 || l[n + i] > l[n + g])) g = i;
    }
    if (g < 0) { e->side = e->trail; return !multi ? pos : right != ED_RTL(wi) ? ed_next(e, le) : ls > 0 ? ed_prev(e, ls) : pos; }      /* the edge of the line */
    e->side = (l[2 * n + g] & 1) != right;                                    /* it stays with the character it went over */
    return e->side ? ed_next(e, ls + g) : ls + g;
}

/* the right-click menu: Undo, Cut, Copy, Paste, Delete, Select all (like Windows' EDIT) */
typedef HMENU (WINAPI *cpm_fn)(void);
typedef BOOL (WINAPI *apm_fn)(HMENU, UINT, UINT_PTR, const wchar *);
typedef BOOL (WINAPI *tpm_fn)(HMENU, UINT, int, int, int, HWND, const RECT *);
typedef BOOL (WINAPI *dm_fn)(HMENU);
typedef BOOL (WINAPI *isclip_fn)(UINT);
static void *u32fn(const char *n) { return find_export(find_dll("user32.dll"), n); }
static void ed_context_menu(HWND h, edit_t *e, wnd_info *wi, int x, int y);

static void ed_move(HWND h, edit_t *e, wnd_info *wi, int pos, int extend)
{
    if (pos < 0) pos = 0;
    if (pos > e->len) pos = e->len;
    int had_sel = e->caret != e->anchor;
    e->caret = pos;
    e->trail = e->side; e->side = 0;
    if (!extend) e->anchor = pos;
    if (had_sel || extend) inval(h);
    ed_update_caret(h, e, wi);
}

static void ed_context_menu(HWND h, edit_t *e, wnd_info *wi, int x, int y)
{
    cpm_fn cpm = (cpm_fn)u32fn("CreatePopupMenu");
    apm_fn apm = (apm_fn)u32fn("AppendMenuW");
    tpm_fn tpm = (tpm_fn)u32fn("TrackPopupMenu");
    dm_fn dm = (dm_fn)u32fn("DestroyMenu");
    isclip_fn avail = (isclip_fn)u32fn("IsClipboardFormatAvailable");
    if (!cpm || !apm || !tpm) return;
    int ro = (wi->style & ES_READONLY) != 0, sel = e->caret != e->anchor, pw = (wi->style & ES_PASSWORD) != 0;
    int can_paste = !ro && avail && avail(CF_UNICODETEXT);
    HMENU m = cpm();
    #define MF_GRAYED_ 1
    #define MF_SEP_ 0x800
    apm(m, MF_GRAYED_, 0x300 + 0x10, (const wchar *)L"&Undo");
    apm(m, MF_SEP_, 0, NULL);
    apm(m, (ro || !sel || pw) ? MF_GRAYED_ : 0, WM_CUT, (const wchar *)L"Cu&t");
    apm(m, (!sel || pw) ? MF_GRAYED_ : 0, WM_COPY, (const wchar *)L"&Copy");
    apm(m, can_paste ? 0 : MF_GRAYED_, WM_PASTE, (const wchar *)L"&Paste");
    apm(m, (ro || !sel) ? MF_GRAYED_ : 0, WM_CLEAR, (const wchar *)L"&Delete");
    apm(m, MF_SEP_, 0, NULL);
    apm(m, e->len ? 0 : MF_GRAYED_, 0x00B1, (const wchar *)L"Select &All");
    gui_log("[gui] edit context menu at %d,%d\n", x, y);
    UINT cmd = (UINT)tpm(m, 0x100 | 0x2, x, y, 0, h, NULL);       /* TPM_RETURNCMD | TPM_RIGHTBUTTON */
    if (dm) dm(m);
    if (cmd == 0x00B1) send_msg(h, 0x00B1, 0, -1);                /* EM_SETSEL(0, -1) */
    else if (cmd) send_msg(h, cmd, 0, 0);                          /* WM_CUT / WM_COPY / WM_PASTE / WM_CLEAR */
}

static LRESULT WINAPI EditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    edit_t *e = ctl_get(h, sizeof(edit_t));
    wnd_info wi;
    if (!e || !info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!e->cw[95]) { ed_reserve(e, 16); ed_metrics(h, e); }
    int shift = (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0, ctrl = (SYS(NtKeyState, 0, VK_CONTROL) & 0x8000) != 0;
    int ro = (wi.style & ES_READONLY) != 0, multi = (wi.style & ES_MULTILINE) != 0;
    const int ww = multi && !(wi.style & (0x80 | WS_HSCROLL)) && wi.client_cx > 24 ? wi.client_cx - 8 : 0;
    if (ww != e->wrapw) { const int top = line_index(e, e->topline); e->wrapw = ww; e->topline = line_of(e, top); if (ww) e->scrollx = 0; }       /* another width: the text at the top stays there */
    switch (msg) {
    case WM_NCCREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        if (cs && cs->lpszName && !IS_INTRES(cs->lpszName)) { ed_replace(h, e, &wi, cs->lpszName, wlen(cs->lpszName), 0); e->caret = e->anchor = 0; }
        return TRUE;
    }
    case WM_NCDESTROY: proc_free(e->buf); proc_free(e->lay); proc_free(e->ls); e->buf = NULL; e->lay = NULL; e->ls = NULL; return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: ed_paint(h, e, &wi); return 0;
    case WM_SETFOCUS:
        e->focused = 1;
        SYS(NtCaret, 0, h, 1, e->cw[95]);
        ed_update_caret(h, e, &wi);
        SYS(NtCaret, 2, h);
        inval(h);
        notify(h, EN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        e->focused = 0;
        SYS(NtCaret, 1, 0);
        e->selecting = 0;
        inval(h);
        notify(h, EN_KILLFOCUS);
        return 0;
    case WM_LBUTTONDOWN:
        if (GetFocus() != h) SetFocus(h);
        ed_move(h, e, &wi, ed_pos_from_xy(e, &wi, (short)(lp & 0xFFFF), (short)(lp >> 16)), shift);
        e->selecting = 1; e->side = 0;
        SetCapture(h);
        inval(h);
        return 0;
    case WM_LBUTTONDBLCLK: {                              /* select a word */
        int a = e->caret, b = e->caret;
        while (a > 0 && e->buf[a - 1] > ' ') a--;
        while (b < e->len && e->buf[b] > ' ') b++;
        e->anchor = a; e->caret = b; e->trail = 1;
        inval(h);
        ed_update_caret(h, e, &wi);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (e->selecting && (wp & MK_LBUTTON)) {
            int pos = ed_pos_from_xy(e, &wi, (short)(lp & 0xFFFF), (short)(lp >> 16));
            if (pos != e->caret || e->side != e->trail) { e->caret = pos; e->trail = e->side; inval(h); ed_update_caret(h, e, &wi); }
        }
        return 0;
    case WM_LBUTTONUP: if (e->selecting) { e->selecting = 0; ReleaseCapture(); } return 0;
    case WM_MOUSEWHEEL:
        if (multi) {
            int d = (short)(wp >> 16) / 40, t = e->topline - d;
            if (t > line_count(e) - 1) t = line_count(e) - 1;
            if (t < 0) t = 0;
            e->topline = t;
            inval(h);
            int x, y;
            ed_caret_xy(e, &wi, &x, &y);
            if (e->focused) SYS(NtCaret, 4, 0, x, y);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    case WM_KEYDOWN: {
        int ext = shift;
        switch (wp) {
        case VK_LEFT: ed_move(h, e, &wi, (!ext && e->caret != e->anchor) ? ed_selmin(e) : ed_arrow(e, &wi, e->caret, 0), ext); return 0;
        case VK_RIGHT: ed_move(h, e, &wi, (!ext && e->caret != e->anchor) ? ed_selmax(e) : ed_arrow(e, &wi, e->caret, 1), ext); return 0;
        case VK_HOME: ed_move(h, e, &wi, (ctrl || !multi) ? 0 : line_start(e, e->caret), ext); return 0;
        case VK_END: {
            int to = (ctrl || !multi) ? e->len : line_end(e, e->caret);
            if (multi && !ctrl && to > e->caret && line_of(e, to) != line_of(e, e->caret)) to--;          /* a word cut in two: the place behind it is on the next line */
            ed_move(h, e, &wi, to, ext);
            return 0; }
        case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT:
            if (multi) {
                int x, y, lh = e->cw[95];
                ed_caret_xy(e, &wi, &x, &y);
                int ln = line_of(e, e->caret) + ((wp == VK_UP) ? -1 : (wp == VK_DOWN) ? 1 : (wp == VK_PRIOR) ? -10 : 10);
                if (ln < 0) ln = 0;
                if (ln >= line_count(e)) ln = line_count(e) - 1;
                if (ln < e->topline) { e->topline = ln; inval(h); }
                int pos = ed_pos_from_xy(e, &wi, x, 2 + (ln - e->topline) * lh);
                ed_move(h, e, &wi, pos, ext);
            }
            return 0;
        case VK_DELETE:
            if (ro) return 0;
            if (e->caret == e->anchor) {
                if (e->caret >= e->len) return 0;
                e->anchor = ed_next(e, e->caret);
            }
            if (shift) ed_copy(h, e, &wi);
            ed_replace(h, e, &wi, NULL, 0, 0);
            ed_changed(h, e, &wi);
            return 0;
        case VK_INSERT:
            if (ctrl) ed_copy(h, e, &wi);
            else if (shift && !ro) ed_paste(h, e, &wi);
            return 0;
        case 0x5D:                                       /* the context menu key / Shift+F10 */
        case 0x79:
            if (wp == 0x79 && !shift) return 0;
            { int x, y; ed_caret_xy(e, &wi, &x, &y); POINT p = { x, y + e->cw[95] }; SYS(NtMapPoints, h, 0, &p, 1); ed_context_menu(h, e, &wi, p.x, p.y); }
            return 0;
        }
        return 0;
    }
    case WM_CHAR: {
        wchar c = (wchar)wp;
        if (c == 1) { e->anchor = 0; e->caret = e->len; inval(h); ed_update_caret(h, e, &wi); return 0; }      /* Ctrl+A */
        if (c == 3) { ed_copy(h, e, &wi); return 0; }                                                               /* Ctrl+C */
        if (ro) return 0;
        if (c == 24) { if (e->caret != e->anchor && !(wi.style & ES_PASSWORD)) { ed_copy(h, e, &wi); ed_replace(h, e, &wi, NULL, 0, 0); ed_changed(h, e, &wi); } return 0; }   /* Ctrl+X */
        if (c == 22) { ed_paste(h, e, &wi); return 0; }                                                             /* Ctrl+V */
        if (c == 8) {
            if (e->caret == e->anchor) {
                if (!e->caret) return 0;
                e->anchor = ed_prev1(e, e->caret);           /* one code point: a mark goes before its base */
            }
            ed_replace(h, e, &wi, NULL, 0, 0);
            ed_changed(h, e, &wi);
            return 0;
        }
        if (c == '\r') {
            if (!multi) return 0;
            ed_replace(h, e, &wi, (const wchar *)L"\r\n", 2, 0);
            ed_changed(h, e, &wi);
            return 0;
        }
        if (c == '\t' && !multi) return 0;
        if (c < 32 && c != '\t') return 0;
        ed_replace(h, e, &wi, &c, 1, 1);
        ed_changed(h, e, &wi);
        return 0;
    }
    case WM_SETTEXT: {
        const wchar *t = lp ? (const wchar *)lp : (const wchar *)L"";
        e->anchor = 0; e->caret = e->len;
        ed_replace(h, e, &wi, t, wlen(t), 0);
        e->caret = e->anchor = 0;
        e->scrollx = 0; e->topline = 0; e->modified = 0;
        inval(h);
        ed_update_caret(h, e, &wi);
        notify(h, EN_CHANGE);
        return TRUE;
    }
    case WM_GETTEXT: {
        int n = (int)wp;
        if (n <= 0 || !lp) return 0;
        int k = n - 1 < e->len ? n - 1 : e->len;
        memcpy((wchar *)lp, e->buf, (size_t)k * 2);
        ((wchar *)lp)[k] = 0;
        return k;
    }
    case WM_GETTEXTLENGTH: return e->len;
    case 0x00B0:                                         /* EM_GETSEL */
        if (wp) *(DWORD *)wp = (DWORD)ed_selmin(e);
        if (lp) *(DWORD *)lp = (DWORD)ed_selmax(e);
        return ((LRESULT)(u16)ed_selmax(e) << 16) | (u16)ed_selmin(e);
    case 0x00B1: {                                       /* EM_SETSEL */
        int a = (int)wp, b = (int)lp;
        if (a < 0) e->anchor = e->caret;
        else {
            if (b < 0 || b > e->len) b = e->len;
            if (a > e->len) a = e->len;
            e->anchor = a; e->caret = b; e->trail = 0;
        }
        inval(h);
        ed_update_caret(h, e, &wi);
        return 0;
    }
    case 0x00C2: {                                       /* EM_REPLACESEL */
        const wchar *t = lp ? (const wchar *)lp : (const wchar *)L"";
        ed_replace(h, e, &wi, t, wlen(t), 0);
        ed_changed(h, e, &wi);
        return 0;
    }
    case 0x00C5: e->limit = (int)wp; return 0;           /* EM_LIMITTEXT */
    case 0x00D5: return e->limit > 0 ? e->limit : 0x7FFFFFFE;   /* EM_GETLIMITTEXT */
    case 0x00BA: return line_count(e);                   /* EM_GETLINECOUNT */
    case 0x00BB: return (int)wp == -1 ? line_start(e, e->caret) : line_index(e, (int)wp);   /* EM_LINEINDEX */
    case 0x00C1: { int ls = (int)wp == -1 ? line_start(e, e->caret) : line_start(e, (int)wp); return line_end(e, ls) - ls; }   /* EM_LINELENGTH */
    case 0x00C9: return line_of(e, (int)wp == -1 ? e->caret : (int)wp);   /* EM_LINEFROMCHAR */
    case 0x00CE: return e->topline;                      /* EM_GETFIRSTVISIBLELINE */
    case 0x00D6: {                                       /* EM_POSFROMCHAR */
        const int p = (int)wp;
        if (p < 0 || p > e->len) return -1;
        const int ls = multi ? line_start(e, p) : 0, le = multi ? line_end(e, ls) : e->len;
        const int x = 4 + ed_off(e, &wi, ls, le) + ed_x(e, &wi, ls, le, p < le ? p : le, 0) - e->scrollx;
        const int y = multi ? 2 + (line_of(e, p) - e->topline) * e->cw[95] : (wi.client_cy - e->cw[95]) / 2;
        return (LRESULT)(u32)((u32)(u16)x | (u32)(u16)y << 16);
    }
    case 0x00D7: { const int p = ed_pos_from_xy(e, &wi, (short)(lp & 0xFFFF), (short)(lp >> 16)); e->side = 0; return (LRESULT)(u32)((u32)(u16)p | (u32)(u16)line_of(e, p) << 16); }   /* EM_CHARFROMPOS */
    case 0x00B8: return e->modified;                     /* EM_GETMODIFY */
    case 0x00B9: e->modified = (int)wp; return 0;        /* EM_SETMODIFY */
    case 0x00B7: ed_update_caret(h, e, &wi); return 0;   /* EM_SCROLLCARET */
    case 0x00CF:                                         /* EM_SETREADONLY */
        SYS(NtSetLong, h, KA((s64)-16), wp ? (wi.style | ES_READONLY) : (wi.style & ~(UINT)ES_READONLY), 4, 1);
        inval(h);
        return TRUE;
    case 0x0301: ed_copy(h, e, &wi); return 0;           /* WM_COPY */
    case 0x0300: if (!ro && e->caret != e->anchor) { ed_copy(h, e, &wi); ed_replace(h, e, &wi, NULL, 0, 0); ed_changed(h, e, &wi); } return 0;   /* WM_CUT */
    case 0x0302: if (!ro) ed_paste(h, e, &wi); return 0;  /* WM_PASTE */
    case WM_CONTEXTMENU: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        if (lp == -1) { int cx, cy; ed_caret_xy(e, &wi, &cx, &cy); POINT p = { cx, cy }; SYS(NtMapPoints, h, 0, &p, 1); x = p.x; y = p.y; }
        if (GetFocus() != h) SetFocus(h);
        ed_context_menu(h, e, &wi, x, y);
        return 0;
    }
    case 0x0303: if (!ro) { ed_replace(h, e, &wi, NULL, 0, 0); ed_changed(h, e, &wi); } return 0;   /* WM_CLEAR */
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); ed_metrics(h, e); inval(h); return 0;
    case WM_GETDLGCODE: {                                     /* arrows, characters, HASSETSEL; all keys for several lines, but the dialog keeps Tab, Esc and (without ES_WANTRETURN) Enter */
        const MSG *m = (const MSG *)lp;
        const int own = m && m->message == WM_KEYDOWN && (m->wParam == VK_TAB || m->wParam == VK_ESCAPE || (m->wParam == VK_RETURN && !(wi.style & 0x1000)));
        return 0x89 | (multi && !own ? 4 : 0);
    }
    case WM_ENABLE: inval(h); return 0;
    case WM_SIZE: ed_update_caret(h, e, &wi); return 0;
    case WM_VSCROLL: case 0x00B5: case 0x00B6: {          /* scroll bar, EM_SCROLL, EM_LINESCROLL */
        if (!multi) return 0;
        int vis = (wi.client_cy - 4) / (e->cw[95] > 0 ? e->cw[95] : 16), t = e->topline;
        if (vis < 1) vis = 1;
        if (msg == 0x00B6) t += (int)lp;
        else switch (wp & 0xFFFF) {
        case 0: t--; break; case 1: t++; break; case 2: t -= vis; break; case 3: t += vis; break;
        case 4: case 5: t = (int)(short)(wp >> 16); break; case 6: t = 0; break; case 7: t = line_count(e); break;
        default: return 0;
        }
        if (t > line_count(e) - vis) t = line_count(e) - vis;
        if (t < 0) t = 0;
        if (t != e->topline) {
            e->topline = t;
            inval(h);
            int x, y;
            ed_caret_xy(e, &wi, &x, &y);
            if (e->focused) SYS(NtCaret, 4, 0, x, y);
        }
        return msg == 0x00B5 ? 0x10000 | (u16)1 : (msg == 0x00B6);
    }
    case WM_HSCROLL: {
        int t = e->scrollx, page = wi.client_cx - 8;
        switch (wp & 0xFFFF) {
        case 0: t -= 16; break; case 1: t += 16; break; case 2: t -= page; break; case 3: t += page; break;
        case 4: case 5: t = (int)(short)(wp >> 16); break; case 6: t = 0; break;
        default: return 0;
        }
        if (t < 0) t = 0;
        if (t != e->scrollx) { e->scrollx = t; inval(h); int x, y; ed_caret_xy(e, &wi, &x, &y); if (e->focused) SYS(NtCaret, 4, 0, x, y); }
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== MessageBox ========================================================= */
typedef struct { int result, done, buttons, icon, cancel_id; wchar *text; RECT text_r; } mbox_t;
static const char *mb_names[] = { "", "OK", "Cancel", "Abort", "Retry", "Ignore", "Yes", "No", "", "", "Try Again", "Continue" };

static LRESULT WINAPI MsgBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    mbox_t *m = (mbox_t *)SYS(NtGetLong, h, KA((s64)-21), 8);         /* GWLP_USERDATA */
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        if (m && dc) {
            int cw = rc.right, ch = rc.bottom;
            pd_fill(dc, 0, 0, cw, ch - 64, 0xFFFFFF);
            pd_fill(dc, 0, ch - 64, cw, ch, TH_FACE);
            pd_fill(dc, 0, ch - 64, cw, ch - 63, 0xE6DED6);
            if (m->icon >= 0) pd_icon(dc, 24, 24, 32, m->icon, NULL);
            SetBkMode(dc, 1);
            SetTextColor(dc, px2cref(TH_CTRL_TEXT));
            RECT r = m->text_r;
            DrawTextW(dc, m->text, -1, &r, 0x10 | 0x800);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND: {
        int id = (int)(wp & 0xFFFF);
        if (!m) return 0;
        if (id == 2 && !m->cancel_id) { if (m->buttons == 0) id = 1; else return 0; }
        if (id == 2) id = m->cancel_id;
        m->result = id; m->done = 1;
        return 0;
    }
    case WM_CLOSE:
        if (m) { if (m->cancel_id) { m->result = m->cancel_id; m->done = 1; } else if (m->buttons == 0) { m->result = 1; m->done = 1; } }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI MessageBoxW(HWND owner, const wchar *text, const wchar *caption, UINT type)
{
    proc_flush_stdout();
    char ta[200], ca[80];
    w2a(text ? text : (const wchar *)L"", ta, sizeof ta);
    w2a(caption ? caption : (const wchar *)L"Error", ca, sizeof ca);
    static const int sets[7][3] = { { 1 }, { 1, 2 }, { 3, 4, 5 }, { 6, 7, 2 }, { 6, 7 }, { 4, 2 }, { 2, 10, 11 } };
    int set = type & 0xF;
    if (set > 6) set = 0;
    ctl_register_classes();
    mbox_t m;
    memset(&m, 0, sizeof m);
    m.buttons = set;
    int ic = (type >> 4) & 0xF;
    m.icon = ic == 1 ? ICON_ERROR : ic == 2 ? ICON_QUESTION : ic == 3 ? ICON_WARN : ic == 4 ? ICON_INFO : -1;
    int n = wlen(text);
    m.text = proc_alloc((size_t)n * 2 + 2);
    if (!m.text) return 0;
    wcpy(m.text, text ? text : (const wchar *)L"", n + 1);
    int nb = 0;
    for (int i = 0; i < 3 && sets[set][i]; i++) { nb++; if (sets[set][i] == 2) m.cancel_id = 2; }
    int defidx = (type >> 8) & 0xF;
    if (defidx >= nb) defidx = 0;

    /* measure the text, at most 480 pixels wide */
    HDC sdc = GetDC(NULL);
    RECT tr = { 0, 0, 480, 0 };
    DrawTextW(sdc, m.text, -1, &tr, 0x10 | 0x400 | 0x800);         /* DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX */
    ReleaseDC(NULL, sdc);
    int tw = tr.right, th = tr.bottom;
    int tx = m.icon >= 0 ? 72 : 24;
    int cw = tx + tw + 28;
    if (cw < nb * 108 + 36) cw = nb * 108 + 36;
    if (cw < 300) cw = 300;
    int body = th + 48 > (m.icon >= 0 ? 80 : 0) ? th + 48 : 80;
    int ch = body + 64;
    m.text_r.left = tx; m.text_r.top = (m.icon >= 0 && th < 32) ? 24 + (32 - th) / 2 : 24;
    m.text_r.right = tx + tw + 8; m.text_r.bottom = m.text_r.top + th + 8;
    int l, t, r, b;
    nc_metrics(WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, &l, &t, &r, &b);
    int ww = cw + l + r, wh = ch + t + b;
    HWND ow = owner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, owner) : NULL;
    if (!ow) {
        HWND a = (HWND)SYS(NtFocus, FOC_GETACTIVE, 0);
        wnd_info ai;
        if (a && SYS(NtWndInfo, a, &ai) && ai.tid == current_tid_u()) ow = a;
    }
    RECT orc, wa;
    int wx, wy;
    SYS(NtMetrics, 1, 0, &wa);
    if (ow && SYS(NtQuery, Q_ISVISIBLE, ow) && SYS(NtGetRect, ow, 1, &orc)) { wx = orc.left + (orc.right - orc.left - ww) / 2; wy = orc.top + (orc.bottom - orc.top - wh) / 2; }
    else { wx = (wa.right - ww) / 2; wy = (wa.bottom - wh) / 2; }
    if (wx < 0) wx = 0;
    if (wy < 0) wy = 0;
    HWND dlg = CreateWindowExW(0, (const wchar *)L"PortalsMessageBox", caption ? caption : (const wchar *)L"Error",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU, wx, wy, ww, wh, ow, NULL, NULL, NULL);
    if (!dlg) { proc_free(m.text); return 0; }
    SYS(NtSetLong, dlg, KA((s64)-21), &m, 8, 1);
    HWND first = NULL, btns[3];
    for (int i = 0; i < nb; i++) {
        int id = sets[set][i];
        wchar lbl[16];
        a2w(mb_names[id], lbl, 16);
        int bx = cw - 24 - (nb - i) * 108 + 8;
        btns[i] = CreateWindowExW(0, (const wchar *)L"BUTTON", lbl, WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i == defidx ? BS_DEFPUSHBUTTON : 0),
                                  bx, ch - 48, 100, 32, dlg, (HMENU)(ULONG_PTR)id, NULL, NULL);
        if (i == defidx) first = btns[i];
    }
    int owner_was_enabled = 0;
    if (ow && SYS(NtQuery, Q_ISENABLED, ow)) { EnableWindow(ow, FALSE); owner_was_enabled = 1; }
    ShowWindow(dlg, SW_SHOW);
    if (first) SetFocus(first);
    gui_log("[gui] MessageBox \"%s\" open: %s\n", ca, ta);

    int quit = 0, quit_code = 0;
    while (!m.done && IsWindow(dlg)) {
        MSG msg;
        if (!GetMessageW(&msg, NULL, 0, 0)) { quit = 1; quit_code = (int)msg.wParam; break; }
        if (msg.message == WM_KEYDOWN && (msg.hwnd == dlg || SYS(NtQuery, Q_ISCHILD, dlg, msg.hwnd))) {
            if (msg.wParam == VK_ESCAPE) { send_msg(dlg, WM_COMMAND, 2, 0); continue; }
            if (msg.wParam == VK_RETURN) {
                HWND f = GetFocus();
                int id = sets[set][defidx];
                for (int i = 0; i < nb; i++) if (btns[i] == f) id = sets[set][i];
                send_msg(dlg, WM_COMMAND, (WPARAM)id, 0);
                continue;
            }
            if (msg.wParam == VK_TAB || msg.wParam == VK_RIGHT || msg.wParam == VK_LEFT) {
                HWND f = GetFocus();
                int cur = 0;
                for (int i = 0; i < nb; i++) if (btns[i] == f) cur = i;
                int back = msg.wParam == VK_LEFT || (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000);
                SetFocus(btns[(cur + (back ? nb - 1 : 1)) % nb]);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner_was_enabled && IsWindow(ow)) EnableWindow(ow, TRUE);
    if (IsWindow(dlg)) { SYS(NtSetLong, dlg, KA((s64)-21), 0, 8, 1); DestroyWindow(dlg); }
    if (ow && IsWindow(ow)) { SYS(NtFocus, FOC_SETACTIVE, ow); deliver_sent(); }
    proc_free(m.text);
    if (quit) SYS(NtPostMessage, 0, WM_QUIT, KA((s64)quit_code), 0, 2);
    int res = m.done ? m.result : (m.cancel_id ? m.cancel_id : sets[set][0]);
    gui_log("[gui] MessageBox \"%s\" closed: %s\n", ca, mb_names[res < 12 ? res : 0]);
    return res;
}

int WINAPI MessageBoxA(HWND owner, const char *text, const char *caption, UINT type)
{
    wchar *t = a2w_dup(text ? text : ""), c[128];
    a2w(caption ? caption : "Error", c, 128);
    int r = MessageBoxW(owner, t, c, type);
    proc_free(t);
    return r;
}
int WINAPI MessageBoxExW(HWND o, const wchar *t, const wchar *c, UINT type, WORD lang) { (void)lang; return MessageBoxW(o, t, c, type); }
int WINAPI MessageBoxExA(HWND o, const char *t, const char *c, UINT type, WORD lang) { (void)lang; return MessageBoxA(o, t, c, type); }
typedef struct { UINT cbSize; HWND hwndOwner; HINSTANCE hInstance; const wchar *lpszText, *lpszCaption; DWORD dwStyle; } MSGBOXPARAMSW_;
int WINAPI MessageBoxIndirectW(const void *p)
{
    const MSGBOXPARAMSW_ *m = p;
    return m ? MessageBoxW(m->hwndOwner, m->lpszText, m->lpszCaption, m->dwStyle) : 0;
}

PAINTABLE(ButtonProc)
PAINTABLE(StaticProc)
PAINTABLE(EditProc)
/* ==== registration (once per process) ===================================== */
void ctl_register_classes(void)
{
    static volatile int done;
    if (done) return;
    done = 1;
    static const struct { const wchar *name; WNDPROC proc; UINT style; u32 cursor; } c[] = {
        { (const wchar *)L"BUTTON", ButtonProc_, CS_DBLCLKS, 32512 },
        { (const wchar *)L"STATIC", StaticProc_, 0, 32512 },
        { (const wchar *)L"EDIT", EditProc_, CS_DBLCLKS, 32513 },
        { (const wchar *)L"PortalsMessageBox", MsgBoxProc, 0, 32512 },
    };
    for (int i = 0; i < 4; i++) {
        WNDCLASSEX_ wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc; wc.style = c[i].style; wc.lpfnWndProc = c[i].proc;
        wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | c[i].cursor); wc.lpszClassName = c[i].name;
        SYS(NtRegisterClass, &wc, 1);
    }
    ctl2_register_classes();                                      /* LISTBOX, COMBOBOX, SCROLLBAR (controls2.c) */
    if (riched_register) riched_register(EditProc_);
    if (comctl32_register_classes) comctl32_register_classes();   /* the common controls (win32/comctl32) */
}
