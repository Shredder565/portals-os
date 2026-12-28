/*
 * bars.c - comctl32's ToolbarWindow32, SysHeader32, ReBarWindow32 and SysPager.
 *
 * Toolbar: text below or beside the picture (TBSTYLE_LIST), image lists (normal, hot, disabled), bitmaps added with
 *   TB_ADDBITMAP and the system's standard pictures (HINST_COMMCTRL), check and group buttons, drop-down arrows, wrapping,
 *   separators of any width, tooltips (TBN_GETINFOTIP, TTN_GETDISPINFO), custom draw. Not: TB_CUSTOMIZE, TB_SAVERESTORE.
 * Header: order, sort arrows, resizing and dragging columns with the mouse. No filter bar.
 * Rebar: bands in rows with their child windows; the user cannot drag the grippers.
 */
#include "cc.h"

typedef BOOL (WINAPI *moveproc)(HWND, int, int, int, int, BOOL);
typedef struct { NMHDR hdr; DWORD stage; HDC dc; RECT rc; DWORD_PTR_ item; UINT state; LPARAM lp; } NMCD;
#define CDDS_PREPAINT 1
#define CDDS_POSTPAINT 2
#define CDDS_ITEMPREPAINT 0x10001
#define CDDS_ITEMPOSTPAINT 0x10002
static void textrun(HDC dc, const RECT *r, u32 c, const wchar *t, UINT fmt)
{
    const COLORREF o = SetTextColor(dc, px2cref(c));
    const int m = SetBkMode(dc, 1);
    RECT q = *r;
    DrawTextW(dc, t, -1, &q, fmt);
    SetBkMode(dc, m); SetTextColor(dc, o);
}
static void parent_client(HWND h, RECT *r) { HWND p = GetParent(h); memset(r, 0, sizeof *r); if (p) GetClientRect(p, r); }

/* ==== ToolbarWindow32 ======================================================== */
typedef struct { int iBitmap, idCommand; BYTE fsState, fsStyle; BYTE pad[ON64(6, 2)]; DWORD_PTR_ dwData; LONG_PTR iString; } TBBUTTON_;
typedef struct { UINT cbSize; DWORD dwMask; int idCommand, iImage; BYTE fsState, fsStyle; WORD cx; DWORD_PTR_ lParam; void *pszText; int cchText; } TBBUTTONINFO_;
typedef struct { NMHDR hdr; int iItem; TBBUTTON_ btn; int cchText; void *pszText; RECT rc; } NMTOOLBAR_;
typedef struct { TBBUTTON_ b; wchar *text; int cx; RECT r; } tbtn;
typedef struct {
    tbtn *b; int n, cap, bw, bh, ix, iy, px, py, hot, down, downarrow, minw, maxw, indent, gap, rows, uni, ex, anchor; UINT dtf;
    HIMAGELIST il, hotil, disil; HIMAGELIST own; wchar **str; int nstr; int std; HWND parent, tip; int tipfor; int setsize;
} tbar;
enum { TBS_CHECKED = 1, TBS_PRESSED = 2, TBS_ENABLED = 4, TBS_HIDDEN = 8, TBS_INDET = 0x10, TBS_WRAP = 0x20, TBS_MARKED = 0x80 };
enum { BTNS_SEP_ = 1, BTNS_CHECK_ = 2, BTNS_GROUP_ = 4, BTNS_DROPDOWN_ = 8, BTNS_AUTOSIZE_ = 0x10, BTNS_NOPREFIX_ = 0x20, BTNS_SHOWTEXT_ = 0x40, BTNS_WHOLEDROPDOWN_ = 0x80 };
#define TBSTYLE_TOOLTIPS_ 0x100
#define TBSTYLE_WRAPABLE_ 0x200
#define TBSTYLE_LIST_ 0x1000
#define TBSTYLE_TRANSPARENT_ 0x8000

/* the standard pictures (STD_CUT ... STD_PRINT), as strokes on a 16x16 square: "x0y0x1y1" in hexadecimal */
static const char *const std_pic[] = {
    "41AABA5147A4759A", "224224288242262882686ED6D6BEB6E6EBE", "323C323E3E3C3EB2C2CE42526272624262"
    , "3678367A787A7AEAEA7E7E4E", "C678C67A787A727A72C72E2E4E", "2CC22C2C22CC", "3131A1A1D4D4DE3E31D43E3E", "1D14141464647676D61D1DAD", "21E121212E2EEE2EE1EE424242A484A4A42B2BEB",
    "3131A1A13E3E696AA9A9CDD", "21E121212EE1EE2EEE5151B454B484B4", "434343527262829262736869", "535393B656B88EB", "2C2C62626AA26CA2", "4242B2B2B5B551515D5E1E" };
static void std_draw(HDC dc, int x, int y, int i, int off)
{
    const u32 c = off ? 0xB0A69C : 0x4A3A2E;
    if (i < 0 || i > 14) return;
    const char *s = std_pic[i];
    static const char hx[] = "0123456789ABCDEF";
    const int n = (int)strlen(s) / 4;
    for (int k = 0; k < n; k++) {
        int v[4];
        for (int j = 0; j < 4; j++) { const char *q = strchr(hx, s[4 * k + j]); v[j] = q ? (int)(q - hx) : 0; }
        pd_line(dc, x + v[0] + .5f, y + v[1] + .5f, x + v[2] + .5f, y + v[3] + .5f, c);
    }
}

static int tb_find(tbar *t, int id) { for (int i = 0; i < t->n; i++) if (t->b[i].b.idCommand == id) return i; return -1; }
static const wchar *tb_text(tbar *t, int i)
{
    const LONG_PTR s = t->b[i].b.iString;
    if (t->b[i].text) return t->b[i].text;
    if (s >= 0 && s < t->nstr) return t->str[s];
    return NULL;
}
static void tb_settext(tbar *t, int i, const void *p, int ansi)
{
    proc_free(t->b[i].text); t->b[i].text = NULL; t->b[i].b.iString = -1;
    if (!p || p == (const void *)(LONG_PTR)-1) return;
    if (IS_INTRES(p)) { t->b[i].b.iString = (LONG_PTR)p; return; }
    t->b[i].text = ansi ? a2w_dup(p) : cc_wdup(p);
}
static void tb_layout(HWND h, tbar *t)
{
    wnd_info wi;
    if (!cc_info(h, &wi)) return;
    const int list = (wi.style & TBSTYLE_LIST_) != 0, vert = (wi.style & 0x80) != 0;      /* CCS_VERT */
    HDC dc = GetDC(h);
    const int fh = pd_widths(dc)[95];
    int anytext = 0;
    for (int i = 0; i < t->n; i++) { const wchar *s = tb_text(t, i); if (s && s[0]) anytext = 1; }
    if (t->maxw < 0) anytext = 0;
    const int texth = anytext ? fh + 2 : 0;
    int bh = list ? (t->iy > texth ? t->iy : texth) + t->py : t->iy + texth + t->py;
    if (t->bh > bh && t->setsize) bh = t->bh;
    int bw = t->ix + t->px;
    if (t->setsize && t->bw > bw) bw = t->bw;
    if (anytext && !list) for (int i = 0; i < t->n; i++) {             /* all as wide as the longest text (but for the autosizing ones) */
        const wchar *s = tb_text(t, i);
        if (!s || t->b[i].b.fsStyle & (BTNS_SEP_ | BTNS_AUTOSIZE_) || t->b[i].b.fsState & TBS_HIDDEN) continue;
        int w = cc_text_w(dc, s, wlen(s)) + 10; if (t->maxw > 0 && w > t->maxw) w = t->maxw;
        if (w > bw) bw = w;
    }
    if (bw < t->minw) bw = t->minw;
    int x = t->indent, y = 0, row = 1, W = wi.client_cx;
    for (int i = 0; i < t->n; i++) {
        tbtn *b = &t->b[i];
        if (b->b.fsState & TBS_HIDDEN) { memset(&b->r, 0, sizeof b->r); continue; }
        int w, hh = bh;
        const wchar *s = tb_text(t, i);
        if (b->b.fsStyle & BTNS_SEP_) { w = b->cx ? b->cx : b->b.iBitmap > 0 ? b->b.iBitmap : 8; if (vert) { hh = w; w = bw; } }
        else {
            const int pic = b->b.iBitmap != -2;             /* I_IMAGENONE */
            const int shown = s && s[0] && t->maxw >= 0 && (!list || !(t->ex & 8) || (b->b.fsStyle & BTNS_SHOWTEXT_));       /* TBSTYLE_EX_MIXEDBUTTONS */
            if (b->cx) w = b->cx;
            else if (list) w = (pic ? t->ix : 0) + t->px + (shown ? cc_text_w(dc, s, wlen(s)) + (pic ? 4 : 0) + 4 : 0);
            else if (b->b.fsStyle & BTNS_AUTOSIZE_) { w = t->ix + t->px; if (shown) { const int q = cc_text_w(dc, s, wlen(s)) + 10; if (q > w) w = q; } }
            else w = bw;
            if (list && t->setsize && !(b->b.fsStyle & BTNS_AUTOSIZE_) && !shown && w < bw) w = bw;
            if ((b->b.fsStyle & BTNS_DROPDOWN_ && t->ex & 1) || b->b.fsStyle & BTNS_WHOLEDROPDOWN_) w += 14;
        }
        if (vert || (x + w > W && x > t->indent && wi.style & TBSTYLE_WRAPABLE_ && !(b->b.fsStyle & BTNS_SEP_))) { if (i && (vert || x > t->indent)) { if (!vert) { y += bh; row++; } x = t->indent; } }
        b->r.left = x; b->r.top = y; b->r.right = x + w; b->r.bottom = y + hh;
        if (vert) y += hh; else x += w;
        if (!vert && b->b.fsState & TBS_WRAP) { x = t->indent; y += bh; row++; }
    }
    t->rows = row;
    if (!t->setsize) { t->bw = bw; }
    t->bh = bh;
    if (bw > t->bw) t->bw = bw;
    ReleaseDC(h, dc);
}
static void tb_extent(tbar *t, SIZE *s) { s->cx = s->cy = 0; for (int i = 0; i < t->n; i++) if (!(t->b[i].b.fsState & TBS_HIDDEN)) { if (t->b[i].r.right > s->cx) s->cx = t->b[i].r.right; if (t->b[i].r.bottom > s->cy) s->cy = t->b[i].r.bottom; } if (!t->n) s->cy = t->bh; }
static void tb_place(HWND h, tbar *t)
{
    wnd_info wi;
    if (!cc_info(h, &wi) || wi.style & 4) { cc_inval(h); return; }     /* CCS_NORESIZE */
    RECT pr; SIZE s;
    parent_client(h, &pr);
    tb_extent(t, &s);
    const int edge = wi.style & 0x40 ? 0 : 2, H = s.cy + 4 + edge;       /* CCS_NODIVIDER */
    RECT wr;
    SYS(NtGetRect, h, 0, &wr);
    HWND p = GetParent(h);
    if (p) SYS(NtMapPoints, 0, p, &wr, 2);
    if (wi.style & 8) cc_setpos(h, 0, 0, wr.right - wr.left, H, 2 | 4 | 0x10);         /* CCS_NOPARENTALIGN */
    else if (wi.style & 0x80) cc_setpos(h, wr.left, wr.top, s.cx, pr.bottom, 4 | 0x10);
    else if ((wi.style & 3) == 3) cc_setpos(h, 0, pr.bottom - H, pr.right, H, 4 | 0x10);
    else if ((wi.style & 3) == 2) cc_setpos(h, 0, wr.top, pr.right, H, 4 | 0x10);
    else cc_setpos(h, 0, 0, pr.right, H, 4 | 0x10);
    tb_layout(h, t);
    cc_inval(h);
}
static LRESULT tb_notify(HWND h, tbar *t, int code, void *nm)
{
    wnd_info i;
    NMHDR *n = nm;
    if (!cc_info(h, &i)) return 0;
    HWND p = t->parent ? t->parent : i.parent;
    n->hwndFrom = h; n->idFrom = i.id; n->code = (UINT)code;
    return p ? send_msg(p, WM_NOTIFY, (WPARAM)i.id, (LPARAM)nm) : 0;
}
static void tb_paint(HWND h, tbar *t, const wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    const int W = wi->client_cx, H = wi->client_cy, list = (wi->style & TBSTYLE_LIST_) != 0;
    if (wi->style & TBSTYLE_TRANSPARENT_) {                    /* what the parent has there */
        static int (WINAPI *pb)(HWND, HDC, const RECT *);
        if (!pb) pb = (int (WINAPI *)(HWND, HDC, const RECT *))find_export(find_dll("uxtheme.dll"), "DrawThemeParentBackground");
        if (pb) pb(h, dc, NULL);
    } else pd_fill(dc, 0, 0, W, H, TH_FACE);
    struct { NMCD cd; HBRUSH mono; HPEN pen; COLORREF text, btn, hot; int smode; RECT rt; int ho; int gap; } tcd;
    memset(&tcd, 0, sizeof tcd);
    tcd.cd.stage = CDDS_PREPAINT; tcd.cd.dc = dc; tcd.cd.rc.right = W; tcd.cd.rc.bottom = H;
    const LRESULT how = tb_notify(h, t, NM_CUSTOMDRAW, &tcd);
    if (!(how & 4)) for (int i = 0; i < t->n; i++) {           /* CDRF_SKIPDEFAULT */
        tbtn *b = &t->b[i];
        const RECT r = b->r;
        if (b->b.fsState & TBS_HIDDEN || r.right <= 0) continue;
        if (b->b.fsStyle & BTNS_SEP_) { if (!b->cx || b->cx < 20) { if (wi->style & 0x80) pd_fill(dc, r.left + 4, (r.top + r.bottom) / 2, r.right - 4, (r.top + r.bottom) / 2 + 1, TH_CTRL_BORDER); else pd_fill(dc, (r.left + r.right) / 2, r.top + 4, (r.left + r.right) / 2 + 1, r.bottom - 4, TH_CTRL_BORDER); } continue; }
        const int en = (b->b.fsState & TBS_ENABLED) != 0, chk = (b->b.fsState & TBS_CHECKED) != 0, dn = (b->b.fsState & TBS_PRESSED) || (t->down == i && t->hot == i), hot = t->hot == i && en;
        LRESULT ih = 0;
        if (how & 0x20) {                                     /* CDRF_NOTIFYITEMDRAW */
            tcd.cd.stage = CDDS_ITEMPREPAINT; tcd.cd.rc = r; tcd.cd.item = (DWORD_PTR_)b->b.idCommand; tcd.cd.lp = (LPARAM)b->b.dwData;
            tcd.cd.state = (en ? 0u : 4u) | (chk ? 8u : 0u) | (hot ? 0x40u : 0u) | (dn ? 1u : 0u); tcd.text = px2cref(TH_CTRL_TEXT);
            ih = tb_notify(h, t, NM_CUSTOMDRAW, &tcd);
            if (ih & 4) continue;
        }
        if (dn || chk || hot) {
            pd_round(dc, PD_FILL_ROUND, r.left + 1, r.top + 1, r.right - 1, r.bottom - 1, 4, dn ? 0xDDD2C6 : chk ? 0xEFD9C6 : 0xEAE1D8);
            if (chk) pd_round(dc, PD_FRAME_ROUND, r.left + 1, r.top + 1, r.right - 1, r.bottom - 1, 4, TH_ACCENT);
        }
        const wchar *s = tb_text(t, i);
        const int drop = (b->b.fsStyle & BTNS_DROPDOWN_ && t->ex & 1) || b->b.fsStyle & BTNS_WHOLEDROPDOWN_, right = r.right - (drop ? 14 : 0);
        const int pic = b->b.iBitmap != -2, shown = s && s[0] && t->maxw >= 0 && (!list || !(t->ex & 8) || (b->b.fsStyle & BTNS_SHOWTEXT_));
        const int fh = pd_widths(dc)[95];
        int ix = list ? (shown || !pic ? r.left + t->px / 2 : r.left + (right - r.left - t->ix) / 2) : r.left + (right - r.left - t->ix) / 2, iy = list || !shown ? r.top + (r.bottom - r.top - t->iy) / 2 : r.top + t->py / 2;
        int img = b->b.iBitmap;
        if (img == I_IMAGECALLBACK) {
            struct { NMHDR hdr; DWORD mask; int id; DWORD_PTR_ lp; int image; wchar *text; int cch; } di;
            memset(&di, 0, sizeof di); di.mask = 1; di.id = b->b.idCommand; di.lp = b->b.dwData; di.image = -1;
            tb_notify(h, t, -717, &di); img = di.image;       /* TBN_GETDISPINFOW */
        }
        if (pic && img >= 0) {
            HIMAGELIST il = !en && t->disil ? t->disil : hot && t->hotil ? t->hotil : t->il;
            if (il) {
                ImageList_Draw(il, img & 0xFFFF, dc, ix, iy, 1);
                if (!en && il != t->disil) for (int y = iy; y < iy + t->iy; y++) for (int x = ix + (y & 1); x < ix + t->ix; x += 2) pd_fill(dc, x, y, x + 1, y + 1, TH_FACE);       /* half of it washed out */
            } else if (t->std) std_draw(dc, ix, iy, img, !en);
        }
        if (shown) {
            RECT tr = list ? (RECT){ ix + (pic ? t->ix + 4 : 0), r.top, right - 2, r.bottom } : (RECT){ r.left + 2, pic ? iy + t->iy + 1 : r.top + (r.bottom - r.top - fh) / 2, right - 2, r.bottom };
            u32 c = en ? TH_CTRL_TEXT : 0xB0A69C;
            if (how & 0x20 && en) c = cref2px(tcd.text);
            textrun(dc, &tr, c, s, (list ? 0x24 : 0x21) | 0x8000 | (b->b.fsStyle & BTNS_NOPREFIX_ ? 0x800 : 0));
        }
        if (drop) { const int x = r.right - 9, y = (r.top + r.bottom) / 2 - 1; pd_line(dc, x - 3, y, x, y + 3, en ? TH_CTRL_TEXT : 0xB0A69C); pd_line(dc, x, y + 3, x + 3, y, en ? TH_CTRL_TEXT : 0xB0A69C); if (hot && !(b->b.fsStyle & BTNS_WHOLEDROPDOWN_)) pd_fill(dc, r.right - 15, r.top + 3, r.right - 14, r.bottom - 3, TH_CTRL_BORDER); }
        if (ih & 0x10) { tcd.cd.stage = CDDS_ITEMPOSTPAINT; tb_notify(h, t, NM_CUSTOMDRAW, &tcd); }
    }
    if (!(wi->style & 0x40)) pd_fill(dc, 0, (wi->style & 3) == 3 ? 0 : H - 1, W, (wi->style & 3) == 3 ? 1 : H, 0xE6DDD3);
    if (how & 0x10) { tcd.cd.stage = CDDS_POSTPAINT; tcd.cd.item = 0; tb_notify(h, t, NM_CUSTOMDRAW, &tcd); }
    EndPaint(h, &ps);
}
static int tb_hit(tbar *t, int x, int y)
{
    for (int i = 0; i < t->n; i++) if (!(t->b[i].b.fsState & TBS_HIDDEN) && x >= t->b[i].r.left && x < t->b[i].r.right && y >= t->b[i].r.top && y < t->b[i].r.bottom) return i;
    return -1;
}
static void tb_sethot(HWND h, tbar *t, int i, UINT why)
{
    if (i >= 0 && (t->b[i].b.fsStyle & BTNS_SEP_)) i = -1;
    if (i == t->hot) return;
    struct { NMHDR hdr; int o, n; DWORD f; } hi = { { 0 }, t->hot >= 0 ? t->b[t->hot].b.idCommand : 0, i >= 0 ? t->b[i].b.idCommand : 0, why | (t->hot < 0 ? 0x10u : 0) | (i < 0 ? 0x20u : 0) };
    if (tb_notify(h, t, -713, &hi) && i >= 0) i = -1;          /* TBN_HOTITEMCHANGE: not 0 keeps the item from being highlighted */
    if (i == t->hot) return;
    t->hot = i;
    cc_inval(h);
    if (t->tip) {
        struct { UINT cb, fl; HWND w; UINT_PTR id; RECT r; HINSTANCE inst; void *text; LPARAM lp; void *res; } ti;
        memset(&ti, 0, sizeof ti); ti.cb = sizeof ti; ti.w = h; ti.id = (UINT_PTR)t->tipfor;
        if (t->tipfor) send_msg(t->tip, 0x433, 0, (LPARAM)&ti);                                    /* TTM_DELTOOLW */
        t->tipfor = 0;
        if (i >= 0 && t->b[i].b.idCommand) { ti.id = (UINT_PTR)t->b[i].b.idCommand; ti.r = t->b[i].r; ti.text = LPSTR_TEXTCALLBACKW; ti.lp = (LPARAM)t->b[i].b.dwData; send_msg(t->tip, 0x432, 0, (LPARAM)&ti); t->tipfor = t->b[i].b.idCommand; }
    }
}
static void tb_check(HWND h, tbar *t, int i, int on)
{
    if (t->b[i].b.fsStyle & BTNS_GROUP_ && on) {              /* the others of the group come up */
        int a = i, z = i;
        while (a > 0 && t->b[a - 1].b.fsStyle & BTNS_GROUP_ && !(t->b[a - 1].b.fsStyle & BTNS_SEP_)) a--;
        while (z < t->n - 1 && t->b[z + 1].b.fsStyle & BTNS_GROUP_ && !(t->b[z + 1].b.fsStyle & BTNS_SEP_)) z++;
        for (; a <= z; a++) t->b[a].b.fsState &= (BYTE)~TBS_CHECKED;
    }
    t->b[i].b.fsState = (BYTE)(on ? t->b[i].b.fsState | TBS_CHECKED : t->b[i].b.fsState & ~TBS_CHECKED);
    cc_inval(h);
}
static int tb_insert(HWND h, tbar *t, int at, const TBBUTTON_ *b, int ansi)
{
    if (t->n == t->cap) {
        const int c = t->cap ? t->cap * 2 : 16;
        tbtn *q = c > 4096 ? NULL : proc_alloc(sizeof *q * (size_t)c);
        if (!q) return FALSE;
        if (t->n) memcpy(q, t->b, sizeof *q * (size_t)t->n);
        proc_free(t->b); t->b = q; t->cap = c;
    }
    if (at < 0 || at > t->n) at = t->n;
    memmove(t->b + at + 1, t->b + at, sizeof *t->b * (size_t)(t->n - at));
    memset(t->b + at, 0, sizeof *t->b);
    t->n++;
    if (t->hot >= at) t->hot = -1;
    t->b[at].b = *b;
    tb_settext(t, at, (const void *)b->iString, ansi);
    if (!b->iString) t->b[at].b.iString = t->nstr ? 0 : -1;
    tb_layout(h, t);
    return TRUE;
}
static int tb_addstrings(tbar *t, HINSTANCE inst, const void *p, int ansi)
{
    const int first = t->nstr;
    wchar buf[1024];
    const wchar *w = NULL; const char *a = NULL;
    if (IS_INTRES(p)) { rsrc_load_string(inst, (u32)(ULONG_PTR)p, buf, 1023); const wchar sep = buf[0]; int n = wlen(buf); buf[n + (n < 1023)] = 0; for (int i = 1; i < n; i++) if (buf[i] == sep) buf[i] = 0; w = n ? buf + 1 : buf; }
    else if (ansi) a = p; else w = p;
    while ((w && *w) || (a && *a)) {
        wchar **q = proc_alloc(sizeof *q * (size_t)(t->nstr + 1));
        if (!q) break;
        if (t->nstr) memcpy(q, t->str, sizeof *q * (size_t)t->nstr);
        proc_free(t->str); t->str = q;
        q[t->nstr++] = w ? cc_wdup(w) : a2w_dup(a);
        if (w) w += wlen(w) + 1; else a += strlen(a) + 1;
    }
    return first;
}
static int tb_addbitmap(tbar *t, int n, HINSTANCE inst, UINT_PTR id)
{
    typedef HIMAGELIST (WINAPI *mk)(int, int, UINT, int, int);
    if (inst == (HINSTANCE)(LONG_PTR)-1) { t->std = 1; return 0; }                /* HINST_COMMCTRL */
    const void *me = find_dll("comctl32.dll");
    HBITMAP bm = (HBITMAP)id;
    if (inst) { HANDLE (WINAPI *li)(HINSTANCE, const wchar *, UINT, int, int, UINT) = (void *)user_fn("LoadImageW"); bm = li ? (HBITMAP)li(inst, (const wchar *)id, 0, 0, 0, 0) : NULL; }
    if (!bm) return -1;
    if (!t->own) { t->own = ((mk)find_export(me, "ImageList_Create"))(t->ix, t->iy, 0x21, n > 0 ? n : 4, 8); if (!t->il) t->il = t->own; }
    const int first = t->own ? ImageList_GetImageCount(t->own) : 0;
    int (WINAPI *am)(HIMAGELIST, HBITMAP, COLORREF) = (void *)find_export(me, "ImageList_AddMasked");
    if (t->own && am) am(t->own, bm, 0xC0C0C0);               /* button grey is see-through, as it always was */
    if (inst) { BOOL (WINAPI *del)(HGDIOBJ) = (void *)gdi_fn("DeleteObject"); if (del) del(bm); }
    return first;
}
static LRESULT WINAPI ToolbarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    tbar *t = ctl_state(h, sizeof(tbar));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    const int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
    int i;
    switch (msg) {
    case WM_CREATE:
        t->hot = t->down = -1; t->ix = 16; t->iy = 15; t->px = 7; t->py = 6; t->bw = 23; t->bh = 22; t->uni = 1; t->gap = 4;
        if (wi.style & TBSTYLE_TOOLTIPS_) t->tip = CreateWindowExW(8, (const wchar *)L"tooltips_class32", NULL, 0x80000002u, 0, 0, 0, 0, h, NULL, NULL, NULL);
        return 0;
    case WM_NCDESTROY: {
        BOOL (WINAPI *del)(HIMAGELIST) = (void *)find_export(find_dll("comctl32.dll"), "ImageList_Destroy");
        for (i = 0; i < t->n; i++) proc_free(t->b[i].text);
        for (i = 0; i < t->nstr; i++) proc_free(t->str[i]);
        proc_free(t->b); proc_free(t->str); t->b = NULL; t->str = NULL; t->n = t->cap = t->nstr = 0;
        if (t->own && del) del(t->own);
        t->own = NULL;
        break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: tb_paint(h, t, &wi); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); tb_layout(h, t); cc_inval(h); return 0;
    case WM_SIZE: tb_layout(h, t); cc_inval(h); return 0;
    case WM_GETDLGCODE: return 0x81;                          /* DLGC_WANTARROWS | DLGC_WANTCHARS */
    case WM_MOUSEMOVE: {
        i = tb_hit(t, x, y);
        if (i >= 0 && !(t->b[i].b.fsState & TBS_ENABLED)) i = -1;
        if (t->down >= 0 && i != t->down) i = -1;
        tb_sethot(h, t, i, 1);
        struct { DWORD cb, fl; HWND w; DWORD ho; } tm = { sizeof tm, 2, h, 0 };
        static BOOL (WINAPI *tme)(void *);
        if (!tme) tme = (BOOL (WINAPI *)(void *))user_fn("TrackMouseEvent");
        if (tme) tme(&tm);
        return 0;
    }
    case WM_MOUSELEAVE: if (t->down < 0 && !t->anchor) tb_sethot(h, t, -1, 1); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        i = tb_hit(t, x, y);
        if (i < 0 || t->b[i].b.fsStyle & BTNS_SEP_ || !(t->b[i].b.fsState & TBS_ENABLED)) return 0;
        tbtn *b = &t->b[i];
        if (b->b.fsStyle & BTNS_WHOLEDROPDOWN_ || (b->b.fsStyle & BTNS_DROPDOWN_ && (!(t->ex & 1) || x >= b->r.right - 14))) {
            NMTOOLBAR_ nt;
            memset(&nt, 0, sizeof nt); nt.iItem = b->b.idCommand; nt.rc = b->r;
            const int id = b->b.idCommand;
            b->b.fsState |= TBS_PRESSED; cc_inval(h);
            const LRESULT r = tb_notify(h, t, -710, &nt);      /* TBN_DROPDOWN; 0 or 2: handled, TBDDRET_TREATPRESSED 2 */
            i = tb_find(t, id);
            if (i >= 0) { t->b[i].b.fsState &= (BYTE)~TBS_PRESSED; cc_inval(h); }
            if (r != 2) return 0;
        }
        t->down = i; t->hot = i; SetCapture(h); cc_inval(h);
        NMTOOLBAR_ nt; memset(&nt, 0, sizeof nt); nt.iItem = t->b[i].b.idCommand; tb_notify(h, t, -701, &nt);            /* TBN_BEGINDRAG */
        return 0;
    }
    case WM_LBUTTONUP: {
        if (t->down < 0) return 0;
        const int d = t->down; t->down = -1;
        ReleaseCapture();
        i = tb_hit(t, x, y); cc_inval(h);
        if (d >= t->n) return 0;
        const int id = t->b[d].b.idCommand;
        NMTOOLBAR_ nt; memset(&nt, 0, sizeof nt); nt.iItem = id; tb_notify(h, t, -702, &nt);           /* TBN_ENDDRAG */
        if (i != d || !IsWindow(h)) return 0;
        if (t->b[d].b.fsStyle & BTNS_CHECK_) { if (!(t->b[d].b.fsStyle & BTNS_GROUP_)) tb_check(h, t, d, !(t->b[d].b.fsState & TBS_CHECKED)); else if (!(t->b[d].b.fsState & TBS_CHECKED)) tb_check(h, t, d, 1); }
        HWND p = t->parent ? t->parent : wi.parent;
        if (p) send_msg(p, WM_COMMAND, (WPARAM)(u16)id, (LPARAM)h);
        if (IsWindow(h)) { struct { NMHDR hdr; DWORD_PTR_ item, data; POINT pt; LPARAM hit; } nm; memset(&nm, 0, sizeof nm); nm.item = (DWORD_PTR_)id; nm.pt.x = x; nm.pt.y = y; tb_notify(h, t, NM_CLICK, &nm); }
        return 0;
    }
    case WM_RBUTTONUP: { struct { NMHDR hdr; DWORD_PTR_ item, data; POINT pt; LPARAM hit; } nm; memset(&nm, 0, sizeof nm); i = tb_hit(t, x, y); nm.item = i >= 0 ? (DWORD_PTR_)t->b[i].b.idCommand : (DWORD_PTR_)-1; nm.pt.x = x; nm.pt.y = y; if (tb_notify(h, t, NM_RCLICK, &nm)) return 0; break; }
    case WM_KEYDOWN: {
        int d = wp == VK_RIGHT || wp == VK_DOWN ? 1 : wp == VK_LEFT || wp == VK_UP ? -1 : 0;
        if (d && t->n) { i = t->hot; for (int k = 0; k < t->n; k++) { i = i < 0 ? (d > 0 ? 0 : t->n - 1) : (i + d + t->n) % t->n; if (!(t->b[i].b.fsStyle & BTNS_SEP_) && (t->b[i].b.fsState & (TBS_ENABLED | TBS_HIDDEN)) == TBS_ENABLED) break; } tb_sethot(h, t, i, 2); return 0; }
        if ((wp == VK_RETURN || wp == VK_SPACE) && t->hot >= 0) { HWND p = t->parent ? t->parent : wi.parent; if (p) send_msg(p, WM_COMMAND, (WPARAM)(u16)t->b[t->hot].b.idCommand, (LPARAM)h); return 0; }
        break;
    }
    case WM_NOTIFY: {                                         /* the tooltip asks for its text */
        NMHDR *n = (NMHDR *)lp;
        if (n && n->hwndFrom == t->tip && (int)n->code == -530) {
            struct { NMHDR hdr; void *text; wchar sz[80]; HINSTANCE inst; UINT fl; LPARAM lp; } *d = (void *)lp;
            i = tb_find(t, (int)n->idFrom);
            static wchar buf[256];
            struct { NMHDR hdr; wchar *text; int cch, item; LPARAM lp; } it = { { 0 }, buf, 256, (int)n->idFrom, i >= 0 ? (LPARAM)t->b[i].b.dwData : 0 };
            buf[0] = 0;
            tb_notify(h, t, -719, &it);                       /* TBN_GETINFOTIPW */
            if (buf[0]) { d->text = buf; return 0; }
            HWND p = t->parent ? t->parent : wi.parent;
            if (p) send_msg(p, WM_NOTIFY, n->idFrom, lp);
            if (!d->text && !d->sz[0] && i >= 0 && (t->maxw < 0 || (wi.style & TBSTYLE_LIST_ && t->ex & 8 && !(t->b[i].b.fsStyle & BTNS_SHOWTEXT_))) && tb_text(t, i)) d->text = (void *)tb_text(t, i);
            return 0;
        }
        return wi.parent ? send_msg(wi.parent, msg, wp, lp) : 0;
    }
    case WM_COMMAND: return wi.parent ? send_msg(wi.parent, msg, wp, lp) : 0;       /* a combo box on the bar */
    #define ST(bit) i = tb_find(t, (int)wp); if (i < 0) return FALSE; t->b[i].b.fsState = (BYTE)((lp & 0xFFFF) ? t->b[i].b.fsState | (bit) : t->b[i].b.fsState & ~(bit)); cc_inval(h); return TRUE
    case 0x401: ST(TBS_ENABLED);
    case 0x402: i = tb_find(t, (int)wp); if (i < 0) return FALSE; tb_check(h, t, i, (lp & 0xFFFF) != 0); return TRUE;
    case 0x403: ST(TBS_PRESSED);
    case 0x404: i = tb_find(t, (int)wp); if (i < 0) return FALSE; t->b[i].b.fsState = (BYTE)((lp & 0xFFFF) ? t->b[i].b.fsState | TBS_HIDDEN : t->b[i].b.fsState & ~TBS_HIDDEN); tb_layout(h, t); cc_inval(h); return TRUE;
    case 0x405: ST(TBS_INDET);
    case 0x406: ST(TBS_MARKED);
    case 0x409: case 0x40A: case 0x40B: case 0x40C: case 0x40D: { static const BYTE m[5] = { 4, 1, 2, 8, 0x10 }; i = tb_find(t, (int)wp); return i < 0 ? -1 : (t->b[i].b.fsState & m[msg - 0x409]) != 0; }
    case 0x40E: i = tb_find(t, (int)wp); return i < 0 ? -1 : t->hot == i;
    case 0x411: i = tb_find(t, (int)wp); if (i < 0) return FALSE; { const BYTE o = t->b[i].b.fsState; t->b[i].b.fsState = (BYTE)lp; if ((o ^ (BYTE)lp) & (TBS_HIDDEN | TBS_WRAP)) tb_layout(h, t); if (o != (BYTE)lp) cc_inval(h); } return TRUE;
    case 0x412: i = tb_find(t, (int)wp); return i < 0 ? -1 : t->b[i].b.fsState;
    case 0x413: { const struct { HINSTANCE inst; UINT_PTR id; } *a = (const void *)lp; return a ? tb_addbitmap(t, (int)wp, a->inst, a->id) : -1; }
    case 0x414: case 0x444: { const TBBUTTON_ *b = (const TBBUTTON_ *)lp; if (!b) return FALSE; for (i = 0; i < (int)wp; i++) if (!tb_insert(h, t, -1, b + i, msg == 0x414)) return FALSE; cc_inval(h); return TRUE; }
    case 0x415: case 0x443: if (!lp || !tb_insert(h, t, (int)wp, (const TBBUTTON_ *)lp, msg == 0x415)) return FALSE; cc_inval(h); return TRUE;
    case 0x416: if ((int)wp < 0 || (int)wp >= t->n) return FALSE; tb_sethot(h, t, -1, 0); { NMTOOLBAR_ nt; memset(&nt, 0, sizeof nt); nt.iItem = t->b[wp].b.idCommand; nt.btn = t->b[wp].b; tb_notify(h, t, -715, &nt); }     /* TBN_DELETINGBUTTON */
        proc_free(t->b[wp].text); memmove(t->b + wp, t->b + wp + 1, sizeof *t->b * (size_t)(t->n - (int)wp - 1)); t->n--; t->hot = t->down = -1; tb_layout(h, t); cc_inval(h); return TRUE;
    case 0x417: if ((int)wp < 0 || (int)wp >= t->n || !lp) return FALSE; *(TBBUTTON_ *)lp = t->b[wp].b; if (t->b[wp].text) ((TBBUTTON_ *)lp)->iString = (LONG_PTR)t->b[wp].text; return TRUE;
    case 0x418: return t->n;
    case 0x419: return tb_find(t, (int)wp);
    case 0x41C: case 0x44D: { const int r = tb_addstrings(t, (HINSTANCE)wp, (const void *)lp, msg == 0x41C); tb_layout(h, t); return r; }
    case 0x433: i = tb_find(t, (int)wp); goto rect;           /* TB_GETRECT: by command */
    case 0x41D: i = (int)wp; rect: if (i < 0 || i >= t->n || !lp || t->b[i].b.fsState & TBS_HIDDEN) return FALSE; *(RECT *)lp = t->b[i].r; return TRUE;
    case 0x41E: return 0;                                     /* TB_BUTTONSTRUCTSIZE: there is only one size on x64 */
    case 0x41F: t->bw = (short)(lp & 0xFFFF); t->bh = (short)(lp >> 16); t->setsize = lp != 0; tb_layout(h, t); cc_inval(h); return TRUE;
    case 0x420: if (x > 0) t->ix = x; if (y > 0) t->iy = y; tb_layout(h, t); return TRUE;
    case 0x421: tb_layout(h, t); tb_place(h, t); return 0;
    case 0x423: return (LRESULT)t->tip;
    case 0x424: t->tip = (HWND)wp; return 0;
    case 0x425: { HWND o = t->parent ? t->parent : wi.parent; t->parent = (HWND)wp; return (LRESULT)o; }
    case 0x427: if (lp) tb_layout(h, t), tb_extent(t, (SIZE *)&((RECT *)lp)->right); return 0;
    case 0x428: return t->rows;
    case 0x429: return 0;
    case 0x42A: if ((int)wp < 0 || (int)wp >= t->n) return FALSE; t->b[wp].b.idCommand = (int)lp; return TRUE;
    case 0x42B: i = tb_find(t, (int)wp); if (i < 0) return FALSE; t->b[i].b.iBitmap = (int)lp; cc_inval(h); return TRUE;
    case 0x42C: i = tb_find(t, (int)wp); return i < 0 ? 0 : t->b[i].b.iBitmap;
    case 0x42D: case 0x44B: { i = tb_find(t, (int)wp); const wchar *s = i < 0 ? NULL : tb_text(t, i); if (!s) return -1; const int n = wlen(s); if (lp) { if (msg == 0x44B) memcpy((void *)lp, s, (size_t)n * 2 + 2); else { char *a = w2a_dup(s); if (a) { memcpy((void *)lp, a, strlen(a) + 1); proc_free(a); } } } return n; }
    case 0x42F: t->indent = (int)wp; tb_layout(h, t); cc_inval(h); return TRUE;
    case 0x430: case 0x434: case 0x436: { HIMAGELIST *l = msg == 0x430 ? &t->il : msg == 0x434 ? &t->hotil : &t->disil; const HIMAGELIST o = *l; if (msg == 0x430 && wp) return 0; *l = (HIMAGELIST)lp; if (msg == 0x430 && lp) { int cx, cy; if (ImageList_GetIconSize(t->il, &cx, &cy)) { t->ix = cx; t->iy = cy; } } tb_layout(h, t); cc_inval(h); return (LRESULT)o; }
    case 0x431: return (LRESULT)t->il;
    case 0x435: return (LRESULT)t->hotil;
    case 0x437: return (LRESULT)t->disil;
    case 0x432: t->std = 1; return 15;                        /* TB_LOADIMAGES */
    case 0x438: SYS(NtSetLong, h, KA((s64)-16), KA(((wi.style & 0xFFFF0000u) | (UINT)(lp & 0xFFFF))), 4, 1); tb_layout(h, t); cc_inval(h); return 0;
    case 0x439: return (LRESULT)(wi.style & 0xFFFF);
    case 0x43A: return (LRESULT)((u32)t->bw & 0xFFFF) | (LRESULT)t->bh << 16;
    case 0x43B: t->minw = x; t->maxw = y; tb_layout(h, t); cc_inval(h); return TRUE;
    case 0x43C: t->maxw = wp ? (t->maxw < 0 ? 0 : t->maxw) : -1; tb_layout(h, t); cc_inval(h); return TRUE;        /* 0 rows: the texts become tooltips */
    case 0x43D: return t->maxw < 0 ? 0 : 1;
    case 0x43F: case 0x441: case 0x440: case 0x442: {
        TBBUTTONINFO_ *b = (TBBUTTONINFO_ *)lp;
        const int set = msg == 0x440 || msg == 0x442, ansi = msg >= 0x441;
        if (!b || b->cbSize < sizeof *b) return set ? 0 : -1;
        i = b->dwMask & 0x80000000u ? ((int)wp < t->n ? (int)wp : -1) : tb_find(t, (int)wp);
        if (i < 0) return set ? 0 : -1;
        tbtn *q = &t->b[i];
        if (set) {
            if (b->dwMask & 1) q->b.iBitmap = b->iImage;
            if (b->dwMask & 2) tb_settext(t, i, b->pszText, ansi);
            if (b->dwMask & 4) q->b.fsState = b->fsState;
            if (b->dwMask & 8) q->b.fsStyle = b->fsStyle;
            if (b->dwMask & 0x10) q->b.dwData = b->lParam;
            if (b->dwMask & 0x20) q->b.idCommand = b->idCommand;
            if (b->dwMask & 0x40) q->cx = b->cx;
            tb_layout(h, t); cc_inval(h);
            return TRUE;
        }
        if (b->dwMask & 1) b->iImage = q->b.iBitmap;
        if (b->dwMask & 2) cc_wstr_to(tb_text(t, i) ? tb_text(t, i) : (const wchar *)L"", ansi, b->pszText, b->cchText);
        if (b->dwMask & 4) b->fsState = q->b.fsState;
        if (b->dwMask & 8) b->fsStyle = q->b.fsStyle;
        if (b->dwMask & 0x10) b->lParam = q->b.dwData;
        if (b->dwMask & 0x20) b->idCommand = q->b.idCommand;
        if (b->dwMask & 0x40) b->cx = (WORD)(q->cx ? q->cx : q->r.right - q->r.left);
        return i;
    }
    case 0x445: { const POINT *p = (const POINT *)lp; if (!p) return -1; i = tb_hit(t, p->x, p->y); if (i >= 0) return t->b[i].b.fsStyle & BTNS_SEP_ ? -i : i; return -t->n - 1; }
    case 0x446: { const UINT o = t->dtf; t->dtf = (t->dtf & ~(UINT)wp) | (UINT)(lp & wp); return o; }
    case 0x447: return t->hot;
    case 0x45E: case 0x448: { const int o = t->hot; tb_sethot(h, t, (int)wp >= t->n || (int)wp < 0 ? -1 : (int)wp, 0); return o; }
    case 0x449: { const int o = t->anchor; t->anchor = wp != 0; return o; }
    case 0x44A: return t->anchor;
    case 0x452: { const int to = (int)lp; i = (int)wp; if (i < 0 || i >= t->n || to < 0 || to >= t->n) return FALSE; const tbtn q = t->b[i]; memmove(t->b + i, t->b + i + 1, sizeof q * (size_t)(t->n - i - 1)); memmove(t->b + to + 1, t->b + to, sizeof q * (size_t)(t->n - 1 - to)); t->b[to] = q; tb_layout(h, t); cc_inval(h); return TRUE; }
    case 0x453: if (!lp) return FALSE; tb_extent(t, (SIZE *)lp); return TRUE;
    case 0x463: { SIZE s; if (!lp) return FALSE; tb_extent(t, &s); if (wp) ((SIZE *)lp)->cy = s.cy; else ((SIZE *)lp)->cx = s.cx; return TRUE; }
    case 0x454: { const int o = t->ex; t->ex = wp ? (t->ex & ~(int)wp) | (int)(lp & wp) : (int)lp; tb_layout(h, t); cc_inval(h); return o; }
    case 0x455: return t->ex;
    case 0x456: return t->px | t->py << 16;
    case 0x457: { const int o = t->px | t->py << 16; if (x >= 0) t->px = x; if (y >= 0) t->py = y; tb_layout(h, t); return o; }
    case 0x460: t->gap = (int)wp; return 0;
    case 0x462: return 0;
    case 0x467: i = (int)wp; if (i < 0 || i >= t->n || !lp || !(t->b[i].b.fsStyle & BTNS_DROPDOWN_)) return FALSE; *(RECT *)lp = t->b[i].r; ((RECT *)lp)->left = t->b[i].r.right - 14; return TRUE;
    case 0x465: { struct { UINT cb; DWORD mask; int cxp, cyp, cxb, cyb, cxs, cys; } *m = (void *)lp; if (!m) return 0; if (m->mask & 1) { m->cxp = t->px; m->cyp = t->py; } if (m->mask & 2) m->cxb = m->cyb = 0; if (m->mask & 4) m->cxs = m->cys = 0; return 0; }
    case 0x466: { const struct { UINT cb; DWORD mask; int cxp, cyp; } *m = (const void *)lp; if (m && m->mask & 1) { t->px = m->cxp; t->py = m->cyp; tb_layout(h, t); cc_inval(h); } return 0; }
    case 0x44E: case 0x45A: {                                 /* TB_MAPACCELERATOR */
        const wchar c = (wchar)(wp >= 'a' && wp <= 'z' ? wp - 32 : wp);
        for (i = 0; i < t->n; i++) { const wchar *s = tb_text(t, i); for (; s && *s; s++) if (*s == '&' && s[1] != '&' && (s[1] >= 'a' && s[1] <= 'z' ? s[1] - 32 : s[1]) == c) { if (lp) *(int *)lp = t->b[i].b.idCommand; return TRUE; } }
        return FALSE;
    }
    case 0x41A: case 0x44C: case 0x41B: case 0x42E: case 0x44F: case 0x450: case 0x451: case 0x458: case 0x459: case 0x43E: return 0;
    case CCM_SETUNICODEFORMAT: i = t->uni; t->uni = wp != 0; return i;
    case CCM_GETUNICODEFORMAT: return t->uni;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysHeader32 ============================================================= */
typedef struct { UINT mask; int cxy; void *pszText; HBITMAP hbm; int cchTextMax, fmt; LPARAM lParam; int iImage, iOrder; UINT type; void *filter; UINT state; } HDITEM_;
typedef struct { NMHDR hdr; int iItem, iButton; HDITEM_ *pitem; } NMHEADER_;
typedef struct { wchar *text; int w, fmt, image; HBITMAP bm; LPARAM lp; } hcol;
#define HD_MAX 256
typedef struct { hcol c[HD_MAX]; int order[HD_MAX], n, hot, down, size, drag, dx, w0, moved; HIMAGELIST il; } hbar;
#define HDS_BUTTONS_ 2
#define HDS_DRAGDROP_ 0x40
#define HDS_FULLDRAG_ 0x80
static int hd_left(hbar *t, int item) { int x = 0; for (int k = 0; k < t->n; k++) { if (t->order[k] == item) return x; x += t->c[t->order[k]].w; } return x; }
/* item under x; *size: the divider at the item's right edge */
static int hd_hit(hbar *t, int x, int *size)
{
    int l = 0;
    *size = 0;
    for (int k = 0; k < t->n; k++) {
        const int i = t->order[k], r = l + t->c[i].w;
        if (x < r - 4 || (k == t->n - 1 && x < r)) { if (k && x < l + 4) { *size = 1; return t->order[k - 1]; } if (x >= r - 4) *size = 1; return i; }
        if (x < r) { *size = 1; return i; }
        l = r;
    }
    if (t->n && x < l + 4) { *size = 1; return t->order[t->n - 1]; }
    return -1;
}
static LRESULT hd_notify(HWND h, int code, int item, HDITEM_ *it) { NMHEADER_ n; memset(&n, 0, sizeof n); n.iItem = item; n.pitem = it; return cc_notify(h, code, &n.hdr); }
static void hd_paint(HWND h, hbar *t, const wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    const int H = wi->client_cy, fh = pd_widths(dc)[95];
    pd_fill(dc, 0, 0, wi->client_cx, H, 0xFFFFFF);
    int x = 0;
    for (int k = 0; k < t->n; k++) {
        const int i = t->order[k], w = t->c[i].w;
        if (w <= 0) continue;
        if (t->down == i && !t->size) pd_fill(dc, x, 0, x + w - 1, H, 0xEFE4DA); else if (t->hot == i) pd_fill(dc, x, 0, x + w - 1, H, 0xF7F0E9);
        pd_fill(dc, x + w - 1, 4, x + w, H - 4, 0xE0D6CB);
        int l = x + 8, r = x + w - 8;
        if (t->c[i].fmt & 0x8000) {                           /* HDF_OWNERDRAW */
            struct { UINT type, id, item, action, state; HWND w; HDC dc; RECT r; ULONG_PTR data; } di = { 100, (UINT)wi->id, (UINT)i, 1, 0, h, dc, { x, 0, x + w - 1, H }, (ULONG_PTR)t->c[i].lp };
            if (wi->parent) send_msg(wi->parent, WM_DRAWITEM, wi->id, (LPARAM)&di);
            x += w; continue;
        }
        if (t->il && t->c[i].fmt & 0x800 && t->c[i].image >= 0) { int cx = 16, cy = 16; ImageList_GetIconSize(t->il, &cx, &cy); if (t->c[i].fmt & 0x1000) { ImageList_Draw(t->il, t->c[i].image, dc, r - cx, (H - cy) / 2, 1); r -= cx + 4; } else { ImageList_Draw(t->il, t->c[i].image, dc, l, (H - cy) / 2, 1); l += cx + 4; } }
        if (t->c[i].fmt & 0x600) { const int up = t->c[i].fmt & 0x400, cx = x + w / 2, y = 3; pd_line(dc, cx - 3, y + (up ? 3 : 0), cx, y + (up ? 0 : 3), 0x6B5D52); pd_line(dc, cx, y + (up ? 0 : 3), cx + 3, y + (up ? 3 : 0), 0x6B5D52); }
        if (t->c[i].text && r > l) { const int tw = cc_text_w(dc, t->c[i].text, wlen(t->c[i].text)), al = t->c[i].fmt & 3; int tx = l; if (tw < r - l) tx = al == 1 ? r - tw : al == 2 ? (l + r - tw) / 2 : l; cc_text_clip(dc, tx, (H - fh) / 2, r - tx, TH_CTRL_TEXT, t->c[i].text); }
        x += w;
    }
    pd_fill(dc, 0, H - 1, wi->client_cx, H, 0xE0D6CB);
    EndPaint(h, &ps);
}
static LRESULT WINAPI HeaderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    hbar *t = ctl_state(h, sizeof(hbar));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    const int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
    int i, sz;
    switch (msg) {
    case WM_CREATE: t->hot = t->down = t->drag = -1; return 0;
    case WM_NCDESTROY: for (i = 0; i < t->n; i++) { proc_free(t->c[i].text); t->c[i].text = NULL; } t->n = 0; break;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: hd_paint(h, t, &wi); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); cc_inval(h); return 0;
    case WM_SETCURSOR: {
        POINT p; SYS(NtCursor, 1, 0, &p); SYS(NtMapPoints, 0, h, &p, 1);
        i = hd_hit(t, p.x, &sz);
        HCURSOR (WINAPI *lc)(HINSTANCE, const wchar *) = (void *)user_fn("LoadCursorW"); HCURSOR (WINAPI *sc)(HCURSOR) = (void *)user_fn("SetCursor");
        if (i >= 0 && sz && !(wi.style & 0x800) && lc && sc) { sc(lc(NULL, (const wchar *)(ULONG_PTR)32644)); return TRUE; }      /* HDS_NOSIZING */
        break;
    }
    case WM_MOUSEMOVE:
        if (t->down >= 0 && t->size) {
            int w = t->w0 + x - t->dx; if (w < 0) w = 0;
            HDITEM_ it; memset(&it, 0, sizeof it); it.mask = 1; it.cxy = w;
            if (w != t->c[t->down].w && !hd_notify(h, -328, t->down, &it) && !hd_notify(h, -320, t->down, &it)) { t->c[t->down].w = it.cxy; hd_notify(h, -321, t->down, &it); cc_inval(h); }
            return 0;
        }
        if (t->down >= 0 && wi.style & HDS_DRAGDROP_ && (t->moved || x < t->dx - 5 || x > t->dx + 5)) {
            if (!t->moved) { HDITEM_ it; memset(&it, 0, sizeof it); it.mask = 0x80; it.iOrder = 0; for (int k = 0; k < t->n; k++) if (t->order[k] == t->down) it.iOrder = k; if (hd_notify(h, -310, t->down, &it)) { t->down = -1; return 0; } t->moved = 1; }
            return 0;
        }
        i = hd_hit(t, x, &sz); if (y < 0 || y >= wi.client_cy) i = -1;
        if (i != t->hot) { t->hot = i; cc_inval(h); }
        { struct { DWORD cb, fl; HWND w; DWORD ho; } tm = { sizeof tm, 2, h, 0 }; BOOL (WINAPI *tme)(void *) = (void *)user_fn("TrackMouseEvent"); if (tme) tme(&tm); }
        return 0;
    case WM_MOUSELEAVE: if (t->hot >= 0) { t->hot = -1; cc_inval(h); } return 0;
    case WM_LBUTTONDBLCLK: i = hd_hit(t, x, &sz); if (i >= 0) hd_notify(h, sz ? -325 : -323, i, NULL); return 0;
    case WM_LBUTTONDOWN: {
        i = hd_hit(t, x, &sz);
        if (i < 0) return 0;
        if (sz && wi.style & 0x800) sz = 0;
        if (sz) { HDITEM_ it; memset(&it, 0, sizeof it); it.mask = 1; it.cxy = t->c[i].w; if (hd_notify(h, -326, i, &it)) return 0; }       /* HDN_BEGINTRACKW */
        t->down = i; t->size = sz; t->dx = x; t->w0 = t->c[i].w; t->moved = 0; SetCapture(h); cc_inval(h);
        return 0;
    }
    case WM_LBUTTONUP: {
        const int d = t->down, s = t->size, mv = t->moved;
        if (d < 0) return 0;
        t->down = -1; t->moved = 0; ReleaseCapture(); cc_inval(h);
        HDITEM_ it; memset(&it, 0, sizeof it);
        if (s) { it.mask = 1; it.cxy = t->c[d].w; hd_notify(h, -327, d, &it); return 0; }
        if (mv) {
            int from = 0, to = t->n - 1, l = 0;
            for (int k = 0; k < t->n; k++) if (t->order[k] == d) from = k;
            for (int k = 0; k < t->n; k++) { const int w = t->c[t->order[k]].w; if (x < l + w / 2) { to = k > from ? k - 1 : k; break; } l += w; }
            it.mask = 0x80; it.iOrder = to;
            if (!hd_notify(h, -311, d, &it) && to != from) { memmove(t->order + from, t->order + from + 1, sizeof(int) * (size_t)(t->n - from - 1)); memmove(t->order + to + 1, t->order + to, sizeof(int) * (size_t)(t->n - 1 - to)); t->order[to] = d; hd_notify(h, -321, d, &it); cc_inval(h); }
            return 0;
        }
        i = hd_hit(t, x, &sz);
        if (i == d && wi.style & HDS_BUTTONS_ && y >= 0 && y < wi.client_cy) hd_notify(h, -322, d, NULL);
        return 0;
    }
    case WM_RBUTTONUP: { NMHDR n; if (cc_notify(h, NM_RCLICK, &n)) return 0; break; }
    case 0x1200: return t->n;
    case 0x1201: case 0x120A: {
        const HDITEM_ *it = (const HDITEM_ *)lp;
        if (!it || t->n >= HD_MAX) return -1;
        i = (int)wp; if (i < 0 || i > t->n) i = t->n;
        memmove(t->c + i + 1, t->c + i, sizeof *t->c * (size_t)(t->n - i)); memset(t->c + i, 0, sizeof *t->c);
        for (int k = 0; k < t->n; k++) if (t->order[k] >= i) t->order[k]++;
        int at = it->mask & 0x80 && it->iOrder >= 0 && it->iOrder <= t->n ? it->iOrder : i; if (at > t->n) at = t->n;
        memmove(t->order + at + 1, t->order + at, sizeof(int) * (size_t)(t->n - at)); t->order[at] = i; t->n++;
        t->c[i].image = -1;
        wp = (WPARAM)i;
    }   /* fall through */
    case 0x1204: case 0x120C: {
        HDITEM_ *it = (HDITEM_ *)lp;
        const int fresh = msg == 0x1201 || msg == 0x120A, ansi = msg == 0x1201 || msg == 0x1204;
        i = (int)wp;
        if (!it || i < 0 || i >= t->n) return FALSE;
        if (!fresh && hd_notify(h, -320, i, it)) return FALSE;
        hcol *c = t->c + i;
        if (it->mask & 1) c->w = it->cxy;
        if (it->mask & 2) { proc_free(c->text); c->text = it->pszText && it->pszText != (void *)LPSTR_TEXTCALLBACKW ? ansi ? a2w_dup(it->pszText) : cc_wdup(it->pszText) : NULL; }
        if (it->mask & 4) c->fmt = it->fmt;
        if (it->mask & 8) c->lp = it->lParam;
        if (it->mask & 0x10) c->bm = it->hbm;
        if (it->mask & 0x20) { c->image = it->iImage; if (fresh) c->fmt |= 0x800; }
        if (it->mask & 0x80 && !fresh && it->iOrder >= 0 && it->iOrder < t->n) { int from = 0; for (int k = 0; k < t->n; k++) if (t->order[k] == i) from = k; memmove(t->order + from, t->order + from + 1, sizeof(int) * (size_t)(t->n - from - 1)); memmove(t->order + it->iOrder + 1, t->order + it->iOrder, sizeof(int) * (size_t)(t->n - 1 - it->iOrder)); t->order[it->iOrder] = i; }
        if (!fresh) hd_notify(h, -321, i, it);
        cc_inval(h);
        return fresh ? i : TRUE;
    }
    case 0x1202: {
        i = (int)wp; if (i < 0 || i >= t->n) return FALSE;
        proc_free(t->c[i].text); memmove(t->c + i, t->c + i + 1, sizeof *t->c * (size_t)(t->n - i - 1));
        int o = 0; for (int k = 0; k < t->n; k++) if (t->order[k] != i) { t->order[o] = t->order[k] > i ? t->order[k] - 1 : t->order[k]; o++; }
        t->n--; t->hot = t->down = -1; cc_inval(h);
        return TRUE;
    }
    case 0x1203: case 0x120B: {
        HDITEM_ *it = (HDITEM_ *)lp; i = (int)wp;
        if (!it || i < 0 || i >= t->n) return FALSE;
        const hcol *c = t->c + i;
        if (it->mask & 1) it->cxy = c->w;
        if (it->mask & 2) cc_wstr_to(c->text ? c->text : (const wchar *)L"", msg == 0x1203, it->pszText, it->cchTextMax);
        if (it->mask & 4) it->fmt = c->fmt;
        if (it->mask & 8) it->lParam = c->lp;
        if (it->mask & 0x10) it->hbm = c->bm;
        if (it->mask & 0x20) it->iImage = c->image;
        if (it->mask & 0x80) for (int k = 0; k < t->n; k++) if (t->order[k] == i) it->iOrder = k;
        return TRUE;
    }
    case 0x1205: {                                            /* HDM_LAYOUT: where the header belongs, what is left below it */
        struct { RECT *r; struct { HWND h, after; int x, y, cx, cy; UINT fl; } *wp; } *l = (void *)lp;
        if (!l || !l->r || !l->wp) return FALSE;
        const int hh = wi.style & 8 ? 0 : cc_font_h(h) + 10;   /* HDS_HIDDEN */
        l->wp->h = h; l->wp->after = NULL; l->wp->x = l->r->left; l->wp->y = l->r->top; l->wp->cx = l->r->right - l->r->left; l->wp->cy = hh; l->wp->fl = 0x10;
        l->r->top += hh;
        return TRUE;
    }
    case 0x1206: { struct { POINT pt; UINT fl; int item; } *q = (void *)lp; if (!q) return -1; i = hd_hit(t, q->pt.x, &sz); if (q->pt.y < 0 || q->pt.y >= wi.client_cy) { q->fl = q->pt.y < 0 ? 0x100 : 0x200; q->item = -1; return -1; } q->fl = i < 0 ? 1 : sz ? 4 : 2; q->item = i; return i; }
    case 0x1207: { RECT *r = (RECT *)lp; i = (int)wp; if (!r || i < 0 || i >= t->n) return FALSE; r->left = hd_left(t, i); r->right = r->left + t->c[i].w; r->top = 0; r->bottom = wi.client_cy; return TRUE; }
    case 0x1208: { const HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; cc_inval(h); return (LRESULT)o; }
    case 0x1209: return (LRESULT)t->il;
    case 0x120F: return (int)wp >= 0 && (int)wp < t->n ? t->order[wp] : (int)wp;
    case 0x1211: if (!lp || (int)wp < t->n) return FALSE; memcpy((void *)lp, t->order, sizeof(int) * (size_t)t->n); return TRUE;
    case 0x1212: {
        const int *o = (const int *)lp; BYTE seen[HD_MAX] = { 0 };
        if (!o || (int)wp != t->n) return FALSE;
        for (i = 0; i < t->n; i++) { if (o[i] < 0 || o[i] >= t->n || seen[o[i]]) return FALSE; seen[o[i]] = 1; }
        memcpy(t->order, o, sizeof(int) * (size_t)t->n); cc_inval(h);
        return TRUE;
    }
    case 0x1210: case 0x1213: case 0x1214: case 0x1216: case 0x1217: case 0x1218: case 0x1219: case 0x121A: case 0x121B: case 0x121C: return 0;
    case 0x1215: return 6;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== ReBarWindow32 ============================================================ */
typedef struct { UINT cbSize, fMask, fStyle; COLORREF fore, back; void *lpText; UINT cch; int iImage; HWND child; UINT cxMin, cyMin, cx; HBITMAP bk; UINT id, cyChild, cyMax, cyInt, cxIdeal; LPARAM lp; UINT cxHeader; RECT chevron; UINT cs; } REBARBAND_;
typedef struct { REBARBAND_ b; wchar *text; RECT r; int row; } rband;
#define RB_MAX 64
typedef struct { rband b[RB_MAX]; int n, rows, height, busy; COLORREF bk; HIMAGELIST il; HWND parent; } rbar;
#define HIDDEN_(q) ((q)->b.fStyle & 8)
static int rb_header(HDC dc, const rband *b) { int w = b->b.fStyle & 0x100 ? 2 : 10; if (b->text && b->text[0]) w += cc_text_w(dc, b->text, wlen(b->text)) + 8; if (b->b.fMask & 0x800 && b->b.cxHeader) w = (int)b->b.cxHeader; return w; }
static void rb_layout(HWND h, rbar *t, const wnd_info *wi)
{
    if (t->busy) return;
    t->busy = 1;
    HDC dc = GetDC(h);
    const int vert = (wi->style & 0x80) != 0, W = vert ? wi->client_cy : wi->client_cx;
    int y = 0, row = 0;
    for (int i = 0; i < t->n; ) {
        if (HIDDEN_(&t->b[i])) { memset(&t->b[i].r, 0, sizeof(RECT)); i++; continue; }
        int z = i, x = 0, hh = 0, last = i;
        for (; z < t->n; z++) {                                /* how many fit in the row */
            rband *b = &t->b[z];
            if (HIDDEN_(b)) continue;
            const int need = rb_header(dc, b) + (int)b->b.cxMin;
            if (z > i && (b->b.fStyle & 1 || x + need > W)) break;
            const int w = (int)b->b.cx > need ? (int)b->b.cx : need;
            b->r.left = x; x += need; b->r.right = w; last = z;
            const int ch = (int)(b->b.cyMin > b->b.cyChild ? b->b.cyMin : b->b.cyChild) + 4;
            if (ch > hh) hh = ch;
        }
        int spare = W - x;
        for (int k = i, at = 0; k < z; k++) {                  /* the wanted widths as far as there is room; the last takes the rest */
            rband *b = &t->b[k];
            if (HIDDEN_(b)) continue;
            const int need = rb_header(dc, b) + (int)b->b.cxMin; int more = k == last ? spare : b->r.right - need;
            if (more > spare) more = spare;
            if (more < 0) more = 0;
            spare -= more;
            b->r.left = at; b->r.top = y; at += need + more; b->r.right = at; b->r.bottom = y + hh; b->row = row;
        }
        y += hh; row++; i = z;
    }
    t->rows = row;
    const int old = t->height;
    t->height = y;
    for (int i = 0; i < t->n; i++) {
        rband *b = &t->b[i];
        if (!b->b.child) continue;
        if (HIDDEN_(b)) { SYS(NtShowWindow, b->b.child, SW_HIDE); continue; }
        const int hd = rb_header(dc, b), ch = (int)(b->b.cyMin > b->b.cyChild ? b->b.cyMin : b->b.cyChild), top = b->r.top + (b->r.bottom - b->r.top - ch) / 2;
        if (vert) cc_setpos(b->b.child, top, b->r.left + hd, ch, b->r.right - b->r.left - hd, 4 | 0x10 | 0x40); else cc_setpos(b->b.child, b->r.left + hd, top, b->r.right - b->r.left - hd, ch, 4 | 0x10 | 0x40);
    }
    ReleaseDC(h, dc);
    if (!(wi->style & 4)) {                                    /* CCS_NORESIZE */
        RECT pr; parent_client(h, &pr);
        if (vert) cc_setpos(h, 0, 0, y, pr.bottom, 4 | 0x10); else if ((wi->style & 3) == 3) cc_setpos(h, 0, pr.bottom - y, pr.right, y, 4 | 0x10); else if (!(wi->style & 8)) cc_setpos(h, 0, 0, pr.right, y, 4 | 0x10 | ((wi->style & 3) == 2 ? 2 : 0)); else cc_setpos(h, 0, 0, wi->client_cx, y, 2 | 4 | 0x10);
    }
    t->busy = 0;
    cc_inval(h);
    if (old != y) { NMHDR n; cc_notify(h, -831, &n); }          /* RBN_HEIGHTCHANGE */
}
static void rb_take(rband *b, const REBARBAND_ *s, int ansi, HWND h)
{
    const UINT m = s->fMask;
    b->b.fMask |= m;
    if (m & 1) b->b.fStyle = s->fStyle;
    if (m & 2) { b->b.fore = s->fore; b->b.back = s->back; }
    if (m & 4) { proc_free(b->text); b->text = s->lpText ? ansi ? a2w_dup(s->lpText) : cc_wdup(s->lpText) : NULL; }
    if (m & 8) b->b.iImage = s->iImage;
    if (m & 0x10 && s->child != b->b.child) { b->b.child = s->child; HWND (WINAPI *sp)(HWND, HWND) = (void *)user_fn("SetParent"); if (s->child && sp && GetParent(s->child) != h) sp(s->child, h); }
    if (m & 0x20) { b->b.cxMin = s->cxMin; b->b.cyMin = s->cyMin; if (b->b.fStyle & 0x40) { b->b.cyChild = s->cyChild; b->b.cyMax = s->cyMax; b->b.cyInt = s->cyInt; } }       /* RBBS_VARIABLEHEIGHT */
    if (m & 0x40) b->b.cx = s->cx;
    if (m & 0x100) b->b.id = s->id;
    if (m & 0x200) b->b.cxIdeal = s->cxIdeal;
    if (m & 0x400) b->b.lp = s->lp;
    if (m & 0x800 && s->cbSize >= 112) b->b.cxHeader = s->cxHeader;
}
static LRESULT WINAPI RebarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    rbar *t = ctl_state(h, sizeof(rbar));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    int i = (int)wp;
    switch (msg) {
    case WM_CREATE: t->bk = CLR_NONE; return 0;
    case WM_NCDESTROY: for (i = 0; i < t->n; i++) { proc_free(t->b[i].text); t->b[i].text = NULL; } t->n = 0; break;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: rb_layout(h, t, &wi); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        if (!dc) return 0;
        pd_fill(dc, 0, 0, wi.client_cx, wi.client_cy, t->bk == CLR_NONE ? TH_FACE : cref2px(t->bk));
        const int fh = pd_widths(dc)[95];
        for (i = 0; i < t->n; i++) {
            const rband *b = &t->b[i];
            if (HIDDEN_(b)) continue;
            const int g = !(b->b.fStyle & 0x100);
            if (g && !(wi.style & 0x80)) for (int y = b->r.top + 6; y < b->r.bottom - 6; y += 4) pd_fill(dc, b->r.left + 4, y, b->r.left + 6, y + 2, TH_CTRL_BORDER);
            if (b->text) pd_text(dc, b->r.left + (g ? 12 : 4), (b->r.top + b->r.bottom - fh) / 2, TH_CTRL_TEXT, b->text, wlen(b->text));
            if (wi.style & 0x400 && b->r.bottom < wi.client_cy) pd_fill(dc, b->r.left, b->r.bottom - 1, b->r.right, b->r.bottom, 0xE6DDD3);       /* RBS_BANDBORDERS */
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NOTIFY: case WM_COMMAND: case WM_DRAWITEM: { HWND p = t->parent ? t->parent : wi.parent; return p ? send_msg(p, msg, wp, lp) : 0; }
    case 0x401: case 0x40A: {
        const REBARBAND_ *b = (const REBARBAND_ *)lp;
        if (!b || t->n >= RB_MAX) return FALSE;
        if (i < 0 || i > t->n) i = t->n;
        memmove(t->b + i + 1, t->b + i, sizeof *t->b * (size_t)(t->n - i)); memset(t->b + i, 0, sizeof *t->b); t->n++;
        rb_take(t->b + i, b, msg == 0x401, h); rb_layout(h, t, &wi);
        return TRUE;
    }
    case 0x402: if (i < 0 || i >= t->n) return FALSE; if (t->b[i].b.child) SYS(NtShowWindow, t->b[i].b.child, SW_HIDE); proc_free(t->b[i].text); memmove(t->b + i, t->b + i + 1, sizeof *t->b * (size_t)(t->n - i - 1)); t->n--; rb_layout(h, t, &wi); return TRUE;
    case 0x403: { struct { UINT cb, m; HIMAGELIST il; } *q = (void *)lp; if (!q) return FALSE; if (q->m & 1) q->il = t->il; return TRUE; }
    case 0x404: { const struct { UINT cb, m; HIMAGELIST il; } *q = (const void *)lp; if (!q) return FALSE; if (q->m & 1) t->il = q->il; cc_inval(h); return TRUE; }
    case 0x406: case 0x40B: if (i < 0 || i >= t->n || !lp) return FALSE; rb_take(t->b + i, (const REBARBAND_ *)lp, msg == 0x406, h); rb_layout(h, t, &wi); return TRUE;
    case 0x405: case 0x41C: case 0x41D: {
        REBARBAND_ *b = (REBARBAND_ *)lp;
        if (i < 0 || i >= t->n || !b) return FALSE;
        const rband *s = t->b + i; const UINT m = b->fMask;
        if (m & 1) b->fStyle = s->b.fStyle;
        if (m & 2) { b->fore = s->b.fore; b->back = s->b.back; }
        if (m & 4) cc_wstr_to(s->text ? s->text : (const wchar *)L"", msg != 0x41C, b->lpText, (int)b->cch);
        if (m & 8) b->iImage = s->b.iImage;
        if (m & 0x10) b->child = s->b.child;
        if (m & 0x20) { b->cxMin = s->b.cxMin; b->cyMin = s->b.cyMin; b->cyChild = s->b.cyChild; b->cyMax = s->b.cyMax; b->cyInt = s->b.cyInt; }
        if (m & 0x40) b->cx = (UINT)(s->r.right - s->r.left);
        if (m & 0x100) b->id = s->b.id;
        if (m & 0x200) b->cxIdeal = s->b.cxIdeal;
        if (m & 0x400) b->lp = s->b.lp;
        if (m & 0x800) { HDC dc = GetDC(h); b->cxHeader = (UINT)rb_header(dc, s); ReleaseDC(h, dc); }
        return TRUE;
    }
    case 0x407: { HWND o = t->parent ? t->parent : wi.parent; t->parent = (HWND)wp; return (LRESULT)o; }
    case 0x408: { struct { POINT pt; UINT fl; int band; } *q = (void *)lp; if (!q) return -1; q->band = -1; q->fl = 1; for (i = 0; i < t->n; i++) if (!HIDDEN_(&t->b[i]) && q->pt.x >= t->b[i].r.left && q->pt.x < t->b[i].r.right && q->pt.y >= t->b[i].r.top && q->pt.y < t->b[i].r.bottom) { q->band = i; q->fl = q->pt.x < t->b[i].r.left + 10 ? 4 : 3; } return q->band; }
    case 0x409: if (i < 0 || i >= t->n || !lp) return FALSE; *(RECT *)lp = t->b[i].r; return TRUE;
    case 0x40C: return t->n;
    case 0x40D: return t->rows;
    case 0x40E: return i >= 0 && i < t->n ? t->b[i].r.bottom - t->b[i].r.top : 0;
    case 0x410: for (i = 0; i < t->n; i++) if (t->b[i].b.id == (UINT)wp) return i; return -1;
    case 0x413: { const COLORREF o = t->bk; t->bk = (COLORREF)lp; cc_inval(h); return (LRESULT)o; }
    case 0x414: return (LRESULT)t->bk;
    case 0x417: rb_layout(h, t, &wi); return TRUE;
    case 0x41B: return t->height;
    case 0x41E: case 0x41F: return 0;
    case 0x422: if (i < 0 || i >= t->n || !lp) return 0; { RECT *r = (RECT *)lp; HDC dc = GetDC(h); r->left = rb_header(dc, t->b + i); r->top = r->right = r->bottom = 0; ReleaseDC(h, dc); } return 0;
    case 0x423: if (i < 0 || i >= t->n) return FALSE; if (lp) t->b[i].b.fStyle &= ~8u; else t->b[i].b.fStyle |= 8; rb_layout(h, t, &wi); return TRUE;
    case 0x427: { const int to = (int)lp; if (i < 0 || i >= t->n || to < 0 || to >= t->n) return FALSE; const rband q = t->b[i]; memmove(t->b + i, t->b + i + 1, sizeof q * (size_t)(t->n - i - 1)); memmove(t->b + to + 1, t->b + to, sizeof q * (size_t)(t->n - 1 - to)); t->b[to] = q; rb_layout(h, t, &wi); return TRUE; }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysPager: shows its child from a position on ============================== */
typedef struct { HWND child; int pos, button, border; } pager;
static LRESULT WINAPI PagerProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    pager *t = ctl_state(h, sizeof(pager));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: t->button = 12; return 0;
    case 0x1401: t->child = (HWND)lp; { HWND (WINAPI *sp)(HWND, HWND) = (void *)user_fn("SetParent"); if (lp && sp && GetParent((HWND)lp) != h) sp((HWND)lp, h); }   /* fall through */
    case WM_SIZE: case 0x1402: case 0x1408: {
        if (msg == 0x1408) t->pos = (int)lp;
        if (!t->child) return 0;
        const int horz = wi.style & 1;
        struct { NMHDR hdr; DWORD fl; int w, hh; } n = { { 0 }, horz ? 1u : 2u, wi.client_cx, wi.client_cy };
        cc_notify(h, -902, &n.hdr);                           /* PGN_CALCSIZE */
        const int full = horz ? n.w : n.hh, room = horz ? wi.client_cx : wi.client_cy;
        if (t->pos > full - room) t->pos = full - room;
        if (t->pos < 0) t->pos = 0;
        cc_setpos(t->child, horz ? -t->pos : 0, horz ? 0 : -t->pos, horz ? (full > room ? full : room) : wi.client_cx, horz ? wi.client_cy : (full > room ? full : room), 4 | 0x10);
        return 0;
    }
    case 0x1409: return t->pos;
    case 0x140A: { const int o = t->button; t->button = (int)lp; return o; }
    case 0x140B: return t->button;
    case 0x1406: t->border = (int)lp; return 0;
    case 0x1407: return t->border;
    case 0x020A: send_msg(h, 0x1408, 0, t->pos - (short)(wp >> 16) / 4); return 0;
    case WM_NOTIFY: case WM_COMMAND: return wi.parent ? send_msg(wi.parent, msg, wp, lp) : 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static HWND WINAPI CreateToolbarEx(HWND parent, DWORD style, UINT id, int nbm, HINSTANCE inst, UINT_PTR bm, const TBBUTTON_ *b, int n, int dx, int dy, int cx, int cy, UINT size)
{
    HWND h = CreateWindowExW(0, (const wchar *)L"ToolbarWindow32", NULL, style | WS_CHILD, 0, 0, 100, 30, parent, (HMENU)(ULONG_PTR)id, NULL, NULL);
    if (!h) return NULL;
    send_msg(h, 0x41E, size, 0);
    if (cx && cy) send_msg(h, 0x420, 0, (LPARAM)((u32)cx | (u32)cy << 16));
    if (dx && dy) send_msg(h, 0x41F, 0, (LPARAM)((u32)dx | (u32)dy << 16));
    if (nbm > 0) { struct { HINSTANCE i; UINT_PTR id; } ab = { inst, bm }; send_msg(h, 0x413, (WPARAM)nbm, (LPARAM)&ab); }
    if (n > 0) send_msg(h, 0x444, (WPARAM)n, (LPARAM)b);
    send_msg(h, 0x421, 0, 0);
    return h;
}
#define E(n) { #n, (void *)n }
static const export_t bars[] = { E(CreateToolbarEx), { NULL, NULL } };
USER_DLL(comctl32_bars, "comctl32.dll", bars);

PAINTABLE(HeaderProc)
PAINTABLE(RebarProc)
PAINTABLE(PagerProc)
PAINTABLE(ToolbarProc)
void cc_bars_register(void)
{
    cc_register((const wchar *)L"ToolbarWindow32", ToolbarProc_, CS_DBLCLKS, 32512);
    cc_register((const wchar *)L"SysHeader32", HeaderProc_, CS_DBLCLKS, 32512);
    cc_register((const wchar *)L"ReBarWindow32", RebarProc_, CS_DBLCLKS, 32512);
    cc_register((const wchar *)L"SysPager", PagerProc_, 0, 32512);
}
