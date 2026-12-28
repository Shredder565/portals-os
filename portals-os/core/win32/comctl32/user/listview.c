/*
 * listview.c - SysListView32 (comctl32): report view with a header row of
 * columns (click = LVN_COLUMNCLICK, drag a divider to resize), sub-items,
 * small icons from an image list, single or multiple selection (Ctrl/Shift),
 * full-row select, grid lines, keyboard (arrows, Home/End, PgUp/PgDn, Space,
 * Ctrl+A, Enter = LVN_ITEMACTIVATE), wheel, a vertical scroll bar, text
 * callbacks (LVN_GETDISPINFO), LVM_SORTITEMS, LVM_FINDITEM. The icon, small
 * icon and list views are shown as a single column (list layout).
 * Notifications: LVN_ITEMCHANGING/ITEMCHANGED, NM_CLICK, NM_DBLCLK, NM_RCLICK,
 * LVN_ITEMACTIVATE, LVN_KEYDOWN, LVN_COLUMNCLICK, LVN_DELETEITEM,
 * LVN_INSERTITEM (W or A codes as the parent's window is Unicode or not).
 */
#include "cc.h"

#define LVS_ICON 0
#define LVS_REPORT 1
#define LVS_SMALLICON 2
#define LVS_LIST 3
#define LVS_TYPEMASK 3
#define LVS_SINGLESEL 4
#define LVS_SHOWSELALWAYS 8
#define LVS_SORTASCENDING 0x10
#define LVS_SORTDESCENDING 0x20
#define LVS_OWNERDATA 0x1000
#define LVS_NOCOLUMNHEADER 0x4000
#define LVS_EX_GRIDLINES 1
#define LVS_EX_FULLROWSELECT 0x20
#define LVS_EX_CHECKBOXES 4
#define LVIF_TEXT 1
#define LVIF_IMAGE 2
#define LVIF_PARAM 4
#define LVIF_STATE 8
#define LVIF_INDENT 0x10
#define LVIS_FOCUSED 1
#define LVIS_SELECTED 2
#define LVCF_FMT 1
#define LVCF_WIDTH 2
#define LVCF_TEXT 4
#define LVCF_SUBITEM 8
#define LVCFMT_RIGHT 1
#define LVCFMT_CENTER 2
#define LVNI_FOCUSED 1
#define LVNI_SELECTED 2
#define LVNI_ABOVE 0x100
#define LVNI_BELOW 0x200
#define LVN_ITEMCHANGING (-100)
#define LVN_ITEMCHANGED (-101)
#define LVN_INSERTITEM (-102)
#define LVN_DELETEITEM (-103)
#define LVN_DELETEALLITEMS (-104)
#define LVN_COLUMNCLICK (-108)
#define LVN_ITEMACTIVATE (-114)
#define LVN_GETDISPINFOA (-150)
#define LVN_GETDISPINFOW (-177)
#define LVN_KEYDOWN (-155)
#define LVIR_BOUNDS 0
#define LVIR_ICON 1
#define LVIR_LABEL 2
#define LVIR_SELECTBOUNDS 3
#define LVHT_NOWHERE 1
#define LVHT_ONITEMICON 2
#define LVHT_ONITEMLABEL 4
#define LVHT_ONITEM 0xE
#define LVSIL_NORMAL 0
#define LVSIL_SMALL 1
#define LVSIL_STATE 2
#define LV_VIEW_ICON 0
#define LV_VIEW_DETAILS 1
#define LV_VIEW_SMALLICON 2
#define LV_VIEW_LIST 3
enum {
    LVM_GETBKCOLOR = 0x1000, LVM_SETBKCOLOR, LVM_GETIMAGELIST, LVM_SETIMAGELIST, LVM_GETITEMCOUNT, LVM_GETITEMA, LVM_SETITEMA,
    LVM_INSERTITEMA, LVM_DELETEITEM, LVM_DELETEALLITEMS, LVM_GETCALLBACKMASK, LVM_SETCALLBACKMASK, LVM_GETNEXTITEM,
    LVM_FINDITEMA, LVM_GETITEMRECT, LVM_SETITEMPOSITION, LVM_GETITEMPOSITION, LVM_GETSTRINGWIDTHA, LVM_HITTEST,
    LVM_ENSUREVISIBLE, LVM_SCROLL, LVM_REDRAWITEMS, LVM_ARRANGE, LVM_EDITLABELA, LVM_GETEDITCONTROL, LVM_GETCOLUMNA,
    LVM_SETCOLUMNA, LVM_INSERTCOLUMNA, LVM_DELETECOLUMN, LVM_GETCOLUMNWIDTH, LVM_SETCOLUMNWIDTH, LVM_GETHEADER,
    LVM_CREATEDRAGIMAGE = 0x1021, LVM_GETVIEWRECT, LVM_GETTEXTCOLOR, LVM_SETTEXTCOLOR, LVM_GETTEXTBKCOLOR, LVM_SETTEXTBKCOLOR,
    LVM_GETTOPINDEX, LVM_GETCOUNTPERPAGE, LVM_GETORIGIN, LVM_UPDATE, LVM_SETITEMSTATE, LVM_GETITEMSTATE, LVM_GETITEMTEXTA,
    LVM_SETITEMTEXTA, LVM_SETITEMCOUNT, LVM_SORTITEMS, LVM_SETITEMPOSITION32, LVM_GETSELECTEDCOUNT, LVM_GETITEMSPACING,
    LVM_GETISEARCHSTRINGA, LVM_SETICONSPACING, LVM_SETEXTENDEDLISTVIEWSTYLE, LVM_GETEXTENDEDLISTVIEWSTYLE,
    LVM_GETSUBITEMRECT = 0x1038, LVM_SUBITEMHITTEST, LVM_SETCOLUMNORDERARRAY, LVM_GETCOLUMNORDERARRAY, LVM_SETHOTITEM,
    LVM_GETHOTITEM, LVM_SETHOTCURSOR, LVM_GETHOTCURSOR, LVM_APPROXIMATEVIEWRECT, LVM_SETWORKAREAS,
    LVM_GETSELECTIONMARK = 0x1042, LVM_SETSELECTIONMARK, LVM_GETITEMW = 0x104B, LVM_SETITEMW, LVM_INSERTITEMW,
    LVM_FINDITEMW = 0x1053, LVM_GETSTRINGWIDTHW = 0x1057, LVM_GETCOLUMNW = 0x105F, LVM_SETCOLUMNW, LVM_INSERTCOLUMNW,
    LVM_GETITEMTEXTW = 0x1073, LVM_SETITEMTEXTW, LVM_GETISEARCHSTRINGW, LVM_EDITLABELW, LVM_SETVIEW = 0x108E, LVM_GETVIEW,
    LVM_SORTITEMSEX = 0x1051, LVM_ISITEMVISIBLE = 0x10B6
};
#define LVM_SETUNICODEFORMAT 0x2005

/* LVITEMW / LVCOLUMNW (x64); pszText is wchar* or char* for the A messages */
typedef struct { UINT mask; int iItem, iSubItem; UINT state, stateMask; void *pszText; int cchTextMax, iImage; LPARAM lParam; int iIndent; } LVITEM_;
typedef struct { UINT mask; int fmt, cx; void *pszText; int cchTextMax, iSubItem, iImage, iOrder; } LVCOLUMN_;
typedef struct { NMHDR hdr; int iItem, iSubItem; UINT uNewState, uOldState, uChanged; POINT ptAction; LPARAM lParam; } NMLISTVIEW_;
typedef struct { NMHDR hdr; int iItem, iSubItem; UINT uNewState, uOldState, uChanged; POINT ptAction; LPARAM lParam; UINT uKeyFlags; } NMITEMACTIVATE_;
typedef struct { NMHDR hdr; LVITEM_ item; } NMLVDISPINFO_;
typedef struct PACKED86 { NMHDR hdr; u16 wVKey; UINT flags; } NMLVKEYDOWN_;
typedef struct { POINT pt; UINT flags; int iItem, iSubItem, iGroup; } LVHITTESTINFO_;
typedef struct { UINT flags; const void *psz; LPARAM lParam; POINT pt; UINT vkDirection; } LVFINDINFO_;

#define MAXCOL 32
typedef struct { wchar *text; int image; } lvsub;
typedef struct { lvsub *sub; int nsub; LPARAM lp; UINT state; int image, indent; } lvitem;
typedef struct {
    lvitem *it; int n, cap;
    struct { wchar *text; int cx, fmt; } col[MAXCOL]; int ncol;
    int top, hscroll, focus, anchor, hot, hotcol, rowh, hdrh, focused, drag_col, drag_x0, drag_w0, pressed_col;
    DWORD exstyle;
    HIMAGELIST il_small, il_normal, il_state;
    COLORREF bk, text, textbk;
    int view_override;                     /* LVM_SETVIEW (-1: from the style) */
    int init;
} lv_t;

static int lv_view(lv_t *l, wnd_info *wi) { return l->view_override >= 0 ? l->view_override : (int)(wi->style & LVS_TYPEMASK); }
static int lv_report(lv_t *l, wnd_info *wi) { return lv_view(l, wi) == LVS_REPORT; }
static int lv_hdr(lv_t *l, wnd_info *wi) { return lv_report(l, wi) && !(wi->style & LVS_NOCOLUMNHEADER) ? l->hdrh : 0; }
static int lv_vis(lv_t *l, wnd_info *wi) { int v = (wi->client_cy - lv_hdr(l, wi)) / l->rowh; return v < 1 ? 1 : v; }
static int lv_total_w(lv_t *l) { int w = 0; for (int i = 0; i < l->ncol; i++) w += l->col[i].cx; return w; }

static void lv_metrics(HWND h, lv_t *l)
{
    int fh = cc_font_h(h);
    int ih = 16;
    if (l->il_small) ImageList_GetIconSize(l->il_small, NULL, &ih);
    l->rowh = (fh > ih ? fh : ih) + 10;
    l->hdrh = fh + 12;
}
static void lv_scroll(HWND h, lv_t *l, wnd_info *wi)
{
    struct { UINT cb, mask; int mn, mx; UINT page; int pos, track; } si = { 28, 1 | 2 | 4, 0, l->n ? l->n - 1 : 0, (UINT)lv_vis(l, wi), l->top, 0 };
    SetScrollInfo(h, 1, &si, TRUE);
    if (lv_report(l, wi)) {
        int tw = lv_total_w(l);
        struct { UINT cb, mask; int mn, mx; UINT page; int pos, track; } sh = { 28, 1 | 2 | 4, 0, tw > 0 ? tw - 1 : 0, (UINT)(wi->client_cx > 0 ? wi->client_cx : 1), l->hscroll, 0 };
        if (tw > wi->client_cx || (wi->style & WS_HSCROLL)) SetScrollInfo(h, 0, &sh, TRUE);
    }
}
static void lv_set_top(HWND h, lv_t *l, wnd_info *wi, int top)
{
    int mx = l->n - lv_vis(l, wi);
    if (top > mx) top = mx;
    if (top < 0) top = 0;
    if (top != l->top) { l->top = top; cc_inval(h); }
    lv_scroll(h, l, wi);
}
static void lv_ensure(HWND h, lv_t *l, wnd_info *wi, int i)
{
    if (i < 0 || i >= l->n) return;
    int vis = lv_vis(l, wi);
    if (i < l->top) lv_set_top(h, l, wi, i);
    else if (i >= l->top + vis) lv_set_top(h, l, wi, i - vis + 1);
}
static int lv_ansi_parent(HWND h) { return !cc_parent_unicode(h); }

/* the text of item i, sub-item s (asks the parent for LPSTR_TEXTCALLBACK) */
static const wchar *lv_text(HWND h, lv_t *l, int i, int s, wchar *buf, int n)
{
    lvitem *it = &l->it[i];
    const wchar *t = s < it->nsub ? it->sub[s].text : NULL;
    if (t != LPSTR_TEXTCALLBACKW) return t ? t : (const wchar *)L"";
    NMLVDISPINFO_ di;
    memset(&di, 0, sizeof di);
    int ansi = lv_ansi_parent(h);
    char abuf[260];
    abuf[0] = 0; buf[0] = 0;
    di.item.mask = LVIF_TEXT; di.item.iItem = i; di.item.iSubItem = s; di.item.lParam = it->lp;
    di.item.pszText = ansi ? (void *)abuf : (void *)buf; di.item.cchTextMax = ansi ? (int)sizeof abuf : n;
    cc_notify(h, ansi ? LVN_GETDISPINFOA : LVN_GETDISPINFOW, &di.hdr);
    if (ansi) { a2w(di.item.pszText ? (const char *)di.item.pszText : "", buf, n); return buf; }
    if (di.item.pszText && di.item.pszText != buf) { wcpy(buf, (const wchar *)di.item.pszText, n); }
    return buf;
}

static int lv_item_changed(HWND h, lv_t *l, int i, UINT old, UINT now)
{
    if (old == now) return 0;
    NMLISTVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    nm.iItem = i; nm.uNewState = now; nm.uOldState = old; nm.uChanged = LVIF_STATE; nm.lParam = l->it[i].lp;
    if (cc_notify(h, LVN_ITEMCHANGING, &nm.hdr)) return 0;
    l->it[i].state = now;
    memset(&nm, 0, sizeof nm);
    nm.iItem = i; nm.uNewState = now; nm.uOldState = old; nm.uChanged = LVIF_STATE; nm.lParam = l->it[i].lp;
    cc_notify(h, LVN_ITEMCHANGED, &nm.hdr);
    return 1;
}
static void lv_set_state(HWND h, lv_t *l, int i, UINT state, UINT mask)
{
    if (i < 0) { for (int k = 0; k < l->n; k++) lv_set_state(h, l, k, state, mask); return; }
    if (i >= l->n) return;
    UINT old = l->it[i].state, now = (old & ~mask) | (state & mask);
    if ((mask & LVIS_FOCUSED) && (now & LVIS_FOCUSED)) {
        for (int k = 0; k < l->n; k++) if (k != i && (l->it[k].state & LVIS_FOCUSED)) lv_item_changed(h, l, k, l->it[k].state, l->it[k].state & ~LVIS_FOCUSED);
        l->focus = i;
    }
    lv_item_changed(h, l, i, old, now);
    InvalidateRect(h, NULL, FALSE);
}
static void lv_select_only(HWND h, lv_t *l, int i)
{
    for (int k = 0; k < l->n; k++) if (k != i && (l->it[k].state & LVIS_SELECTED)) lv_set_state(h, l, k, 0, LVIS_SELECTED);
    if (i >= 0 && i < l->n) lv_set_state(h, l, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
}

static int lv_set_sub(lvitem *it, int s, const void *txt, int ansi)
{
    if (s >= it->nsub) {
        lvsub *ns = proc_alloc((size_t)(s + 1) * sizeof *ns);
        if (!ns) return 0;
        memset(ns, 0, (size_t)(s + 1) * sizeof *ns);
        if (it->sub) { memcpy(ns, it->sub, (size_t)it->nsub * sizeof *ns); proc_free(it->sub); }
        it->sub = ns; it->nsub = s + 1;
    }
    if (it->sub[s].text != LPSTR_TEXTCALLBACKW) proc_free(it->sub[s].text);
    if (txt == (const void *)LPSTR_TEXTCALLBACKW || (ansi && txt == (const void *)(LONG_PTR)-1)) it->sub[s].text = LPSTR_TEXTCALLBACKW;
    else it->sub[s].text = txt ? (ansi ? a2w_dup((const char *)txt) : cc_wdup((const wchar *)txt)) : NULL;
    return 1;
}
static void lv_free_item(lvitem *it)
{
    for (int s = 0; s < it->nsub; s++) if (it->sub[s].text != LPSTR_TEXTCALLBACKW) proc_free(it->sub[s].text);
    proc_free(it->sub);
    it->sub = NULL; it->nsub = 0;
}
static int lv_cmp_text(lv_t *l, int a, const wchar *b)
{
    const wchar *t = l->it[a].nsub && l->it[a].sub[0].text != LPSTR_TEXTCALLBACKW && l->it[a].sub[0].text ? l->it[a].sub[0].text : (const wchar *)L"";
    return wicmp(t, b);
}
static int lv_insert(HWND h, lv_t *l, wnd_info *wi, const LVITEM_ *src, int ansi)
{
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 32;
        lvitem *ni = proc_alloc((size_t)nc * sizeof *ni);
        if (!ni) return -1;
        if (l->it) { memcpy(ni, l->it, (size_t)l->n * sizeof *ni); proc_free(l->it); }
        l->it = ni; l->cap = nc;
    }
    int i = src->iItem;
    if (i < 0 || i > l->n) i = l->n;
    wchar tmp[260];
    if ((wi->style & (LVS_SORTASCENDING | LVS_SORTDESCENDING)) && (src->mask & LVIF_TEXT)) {
        cc_wstr_from(src->pszText, ansi, tmp, 260);
        i = 0;
        while (i < l->n && ((wi->style & LVS_SORTASCENDING) ? lv_cmp_text(l, i, tmp) <= 0 : lv_cmp_text(l, i, tmp) >= 0)) i++;
    }
    memmove(&l->it[i + 1], &l->it[i], (size_t)(l->n - i) * sizeof *l->it);
    memset(&l->it[i], 0, sizeof l->it[0]);
    lvitem *it = &l->it[i];
    it->image = (src->mask & LVIF_IMAGE) ? src->iImage : -1;
    if (src->mask & LVIF_PARAM) it->lp = src->lParam;
    if (src->mask & LVIF_INDENT) it->indent = src->iIndent;
    if (src->mask & LVIF_STATE) it->state = src->state & src->stateMask;
    lv_set_sub(it, 0, (src->mask & LVIF_TEXT) ? src->pszText : NULL, ansi);
    l->n++;
    if (l->focus >= i && l->n > 1) l->focus++;
    NMLISTVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    nm.iItem = i;
    cc_notify(h, LVN_INSERTITEM, &nm.hdr);
    lv_scroll(h, l, wi);
    cc_inval(h);
    return i;
}
static void lv_delete(HWND h, lv_t *l, wnd_info *wi, int i)
{
    NMLISTVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    nm.iItem = i; nm.lParam = l->it[i].lp;
    cc_notify(h, LVN_DELETEITEM, &nm.hdr);
    lv_free_item(&l->it[i]);
    memmove(&l->it[i], &l->it[i + 1], (size_t)(l->n - i - 1) * sizeof *l->it);
    l->n--;
    if (l->focus > i) l->focus--;
    if (l->focus >= l->n) l->focus = l->n - 1;
    if (l->focus < 0) l->focus = 0;
    lv_set_top(h, l, wi, l->top);
    cc_inval(h);
}

static int lv_set_item(HWND h, lv_t *l, const LVITEM_ *src, int ansi)
{
    int i = src->iItem;
    if (i < 0 || i >= l->n) return FALSE;
    lvitem *it = &l->it[i];
    if (src->mask & LVIF_TEXT) lv_set_sub(it, src->iSubItem, src->pszText, ansi);
    if (src->iSubItem == 0) {
        if (src->mask & LVIF_IMAGE) it->image = src->iImage;
        if (src->mask & LVIF_PARAM) it->lp = src->lParam;
        if (src->mask & LVIF_INDENT) it->indent = src->iIndent;
        if (src->mask & LVIF_STATE) lv_set_state(h, l, i, src->state, src->stateMask);
    } else if ((src->mask & LVIF_IMAGE) && src->iSubItem < it->nsub) it->sub[src->iSubItem].image = src->iImage;
    InvalidateRect(h, NULL, FALSE);
    return TRUE;
}
static int lv_get_item(HWND h, lv_t *l, LVITEM_ *dst, int ansi)
{
    int i = dst->iItem;
    if (i < 0 || i >= l->n) return FALSE;
    lvitem *it = &l->it[i];
    if (dst->mask & LVIF_TEXT) { wchar b[260]; const wchar *t = lv_text(h, l, i, dst->iSubItem, b, 260); cc_wstr_to(t, ansi, dst->pszText, dst->cchTextMax); }
    if (dst->mask & LVIF_IMAGE) dst->iImage = it->image;
    if (dst->mask & LVIF_PARAM) dst->lParam = it->lp;
    if (dst->mask & LVIF_STATE) dst->state = it->state & dst->stateMask;
    if (dst->mask & LVIF_INDENT) dst->iIndent = it->indent;
    return TRUE;
}

/* ---- painting ---- */
static void lv_paint(HWND h, lv_t *l, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, fh = pd_widths(dc)[95], hdr = lv_hdr(l, wi), rep = lv_report(l, wi);
    u32 bg = l->bk != CLR_NONE && l->bk != CLR_DEFAULT ? cref2px(l->bk) : 0xFFFFFF;
    u32 tc = l->text != CLR_DEFAULT ? cref2px(l->text) : TH_CTRL_TEXT;
    pd_fill(dc, 0, 0, W, H, bg);
    int ncol = rep ? l->ncol : 1, x0 = rep ? -l->hscroll : 0;
    if (!rep || !l->ncol) ncol = 1;
    int full = (l->exstyle & LVS_EX_FULLROWSELECT) || !rep;
    int isz = 16;
    if (l->il_small) ImageList_GetIconSize(l->il_small, &isz, NULL);
    for (int i = l->top, y = hdr; i < l->n && y < H; i++, y += l->rowh) {
        lvitem *it = &l->it[i];
        int sel = (it->state & LVIS_SELECTED) && (l->focused || (wi->style & LVS_SHOWSELALWAYS));
        int c0w = rep && l->ncol ? l->col[0].cx : W;
        int rw = rep && l->ncol ? (full ? lv_total_w(l) : c0w) : W;
        if (rw > W - x0 && !rep) rw = W;
        u32 fill = sel ? (l->focused ? 0xF8DCC4 : 0xEDE6DF) : i == l->hot ? 0xF5F0EB : bg;
        if (fill != bg) pd_round(dc, PD_FILL_ROUND, x0 + 3, y + 1, x0 + rw - 3, y + l->rowh - 1, 4, fill);
        if (sel && l->focused) pd_round(dc, PD_FILL_ROUND, x0 + 3, y + 6, x0 + 6, y + l->rowh - 6, 1, TH_ACCENT);
        if (l->focused && i == l->focus && !(wi->style & LVS_SINGLESEL) && !sel) pd_round(dc, PD_FRAME_ROUND, x0 + 2, y, x0 + rw - 2, y + l->rowh, 4, 0xD8C8B8);
        int cx = x0;
        for (int c = 0; c < ncol; c++) {
            int cw = rep && l->ncol ? l->col[c].cx : W;
            int tx = cx + 10;
            if (c == 0) {
                tx += it->indent * isz;
                if (l->il_small && it->image >= 0) { ImageList_Draw(l->il_small, it->image, dc, tx, y + (l->rowh - isz) / 2, 1); tx += isz + 6; }
            }
            wchar b[260];
            const wchar *t = lv_text(h, l, i, c, b, 260);
            int fmt = rep && l->ncol ? l->col[c].fmt & 3 : 0, avail = cx + cw - tx - 6;
            int tw = cc_text_w(dc, t, wlen(t));
            if (fmt == LVCFMT_RIGHT && tw < avail) tx += avail - tw;
            else if (fmt == LVCFMT_CENTER && tw < avail) tx += (avail - tw) / 2;
            RECT clip = { cx, y, cx + cw, y + l->rowh };
            SYS(NtClip, dc, 1, 0, 0, &clip);
            cc_text_clip(dc, tx, y + (l->rowh - fh) / 2, avail, c && !sel ? 0x5A4A3E : tc, t);
            SYS(NtClip, dc, 0, 0);
            cx += cw;
            if (cx > W) break;
        }
        if ((l->exstyle & LVS_EX_GRIDLINES) && rep) pd_fill(dc, 0, y + l->rowh - 1, W, y + l->rowh, 0xEFE8E1);
    }
    if ((l->exstyle & LVS_EX_GRIDLINES) && rep) for (int c = 0, cx = x0; c < l->ncol; c++) { cx += l->col[c].cx; pd_fill(dc, cx - 1, hdr, cx, H, 0xEFE8E1); }
    if (hdr) {                                                     /* the header row */
        pd_fill(dc, 0, 0, W, hdr, 0xFFFFFF);
        pd_fill(dc, 0, hdr - 1, W, hdr, 0xE6DED6);
        for (int c = 0, cx = x0; c < l->ncol; c++) {
            int cw = l->col[c].cx;
            if (c == l->hotcol || c == l->pressed_col) pd_fill(dc, cx, 0, cx + cw, hdr - 1, c == l->pressed_col ? 0xEDE6DF : 0xF6F1EC);
            const wchar *t = l->col[c].text ? l->col[c].text : (const wchar *)L"";
            int tw = cc_text_w(dc, t, wlen(t)), tx = cx + 10, avail = cw - 20;
            if ((l->col[c].fmt & 3) == LVCFMT_RIGHT && tw < avail) tx += avail - tw;
            else if ((l->col[c].fmt & 3) == LVCFMT_CENTER && tw < avail) tx += (avail - tw) / 2;
            RECT clip = { cx, 0, cx + cw, hdr };
            SYS(NtClip, dc, 1, 0, 0, &clip);
            cc_text_clip(dc, tx, (hdr - fh) / 2, avail, 0x5A4A3E, t);
            SYS(NtClip, dc, 0, 0);
            cx += cw;
            pd_fill(dc, cx - 1, 6, cx, hdr - 6, 0xE0D6CC);
        }
    }
    EndPaint(h, &ps);
}

static int lv_hit(lv_t *l, wnd_info *wi, int x, int y, int *col, int *flags)
{
    int hdr = lv_hdr(l, wi);
    *col = -1;
    if (flags) *flags = LVHT_NOWHERE;
    if (y < hdr) return -1;
    int i = l->top + (y - hdr) / l->rowh;
    if (i >= l->n || i < 0) return -1;
    if (lv_report(l, wi) && l->ncol) {
        int cx = -l->hscroll;
        for (int c = 0; c < l->ncol; c++) { if (x >= cx && x < cx + l->col[c].cx) *col = c; cx += l->col[c].cx; }
        if (*col < 0 && !(l->exstyle & LVS_EX_FULLROWSELECT)) return -1;
        if (*col > 0 && !(l->exstyle & LVS_EX_FULLROWSELECT)) { if (flags) *flags = LVHT_NOWHERE; return -1; }
    } else *col = 0;
    if (flags) *flags = LVHT_ONITEMLABEL;
    return i;
}
static int lv_hdr_hit(lv_t *l, int x, int *divider)
{
    int cx = -l->hscroll;
    *divider = -1;
    for (int c = 0; c < l->ncol; c++) {
        cx += l->col[c].cx;
        if (x >= cx - 4 && x <= cx + 4) { *divider = c; return c; }
        if (x < cx) return c;
    }
    return -1;
}

static void lv_activate(HWND h, lv_t *l, int i, int code)
{
    NMITEMACTIVATE_ nm;
    memset(&nm, 0, sizeof nm);
    nm.iItem = i; nm.lParam = i >= 0 && i < l->n ? l->it[i].lp : 0;
    cc_notify(h, code, &nm.hdr);
}

static void lv_click(HWND h, lv_t *l, wnd_info *wi, int i)
{
    int ctrl = cc_key(VK_CONTROL), shift = cc_key(VK_SHIFT), single = (wi->style & LVS_SINGLESEL) != 0;
    if (i < 0) { if (!ctrl && !shift) lv_select_only(h, l, -1); return; }
    if (single || (!ctrl && !shift)) { lv_select_only(h, l, i); l->anchor = i; }
    else if (ctrl) { lv_set_state(h, l, i, (l->it[i].state & LVIS_SELECTED) ? LVIS_FOCUSED : LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); l->anchor = i; }
    else {
        int a = l->anchor < i ? l->anchor : i, b = l->anchor < i ? i : l->anchor;
        for (int k = 0; k < l->n; k++) lv_set_state(h, l, k, (k >= a && k <= b) ? LVIS_SELECTED : 0, LVIS_SELECTED);
        lv_set_state(h, l, i, LVIS_FOCUSED, LVIS_FOCUSED);
    }
    l->focus = i;
    lv_ensure(h, l, wi, i);
}

static LRESULT WINAPI ListViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    lv_t *l = ctl_state(h, sizeof(lv_t));
    wnd_info wi;
    if (!l || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!l->init) { l->init = 1; l->hot = -1; l->hotcol = -1; l->pressed_col = -1; l->drag_col = -1; l->view_override = -1;
                    l->bk = CLR_DEFAULT; l->text = CLR_DEFAULT; l->textbk = CLR_DEFAULT; lv_metrics(h, l); }
    int ansi = 0;
    switch (msg) {
    case WM_NCDESTROY:
        for (int i = 0; i < l->n; i++) lv_free_item(&l->it[i]);
        proc_free(l->it); l->it = NULL; l->n = 0;
        for (int c = 0; c < l->ncol; c++) proc_free(l->col[c].text);
        l->ncol = 0;
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: lv_paint(h, l, &wi); return 0;
    case WM_SIZE: lv_set_top(h, l, &wi, l->top); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); lv_metrics(h, l); cc_inval(h); return 0;
    case WM_SETFOCUS: { l->focused = 1; cc_inval(h); NMHDR nm; cc_notify(h, NM_SETFOCUS, &nm); return 0; }
    case WM_KILLFOCUS: { l->focused = 0; cc_inval(h); NMHDR nm; cc_notify(h, NM_KILLFOCUS, &nm); return 0; }
    case WM_GETDLGCODE: return 0x1 | 0x80;
    case WM_MOUSEWHEEL: lv_set_top(h, l, &wi, l->top - (short)(wp >> 16) / 40); return 0;
    case WM_VSCROLL: {
        int vis = lv_vis(l, &wi), t = l->top;
        switch (wp & 0xFFFF) {
        case 0: t--; break; case 1: t++; break; case 2: t -= vis; break; case 3: t += vis; break;
        case 4: case 5: t = (int)(short)(wp >> 16); break; case 6: t = 0; break; case 7: t = l->n; break;
        }
        lv_set_top(h, l, &wi, t);
        return 0;
    }
    case WM_HSCROLL: {
        int t = l->hscroll, mx = lv_total_w(l) - wi.client_cx;
        switch (wp & 0xFFFF) {
        case 0: t -= 20; break; case 1: t += 20; break; case 2: t -= wi.client_cx; break; case 3: t += wi.client_cx; break;
        case 4: case 5: t = (int)(short)(wp >> 16); break;
        }
        if (t > mx) t = mx;
        if (t < 0) t = 0;
        if (t != l->hscroll) { l->hscroll = t; cc_inval(h); lv_scroll(h, l, &wi); }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        SetFocus(h);
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), col;
        if (y < lv_hdr(l, &wi)) {
            if (msg != WM_LBUTTONDOWN) return 0;
            int div, c = lv_hdr_hit(l, x, &div);
            if (div >= 0) { l->drag_col = div; l->drag_x0 = x; l->drag_w0 = l->col[div].cx; SetCapture(h); return 0; }
            if (c >= 0) { l->pressed_col = c; SetCapture(h); InvalidateRect(h, NULL, FALSE); }
            return 0;
        }
        int i = lv_hit(l, &wi, x, y, &col, NULL);
        if (msg == WM_LBUTTONDBLCLK) {
            lv_activate(h, l, i, NM_DBLCLK);
            if (i >= 0) lv_activate(h, l, i, LVN_ITEMACTIVATE);
            return 0;
        }
        if (msg == WM_RBUTTONDOWN && i >= 0 && (l->it[i].state & LVIS_SELECTED)) { lv_activate(h, l, i, NM_RCLICK); return 0; }
        lv_click(h, l, &wi, i);
        lv_activate(h, l, i, msg == WM_LBUTTONDOWN ? NM_CLICK : NM_RCLICK);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), col;
        if (l->drag_col >= 0) {
            int w = l->drag_w0 + x - l->drag_x0;
            if (w < 8) w = 8;
            if (w != l->col[l->drag_col].cx) { l->col[l->drag_col].cx = w; cc_inval(h); lv_scroll(h, l, &wi); }
            return 0;
        }
        int hot = y >= lv_hdr(l, &wi) && x >= 0 && x < wi.client_cx && y < wi.client_cy ? lv_hit(l, &wi, x, y, &col, NULL) : -1;
        int div, hc = y >= 0 && y < lv_hdr(l, &wi) ? lv_hdr_hit(l, x, &div) : -1;
        if (hot != l->hot || hc != l->hotcol) { l->hot = hot; l->hotcol = hc; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE: if (l->hot >= 0 || l->hotcol >= 0) { l->hot = -1; l->hotcol = -1; InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_LBUTTONUP: {
        if (l->drag_col >= 0) { l->drag_col = -1; ReleaseCapture(); return 0; }
        if (l->pressed_col >= 0) {
            int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), div, c = y >= 0 && y < lv_hdr(l, &wi) ? lv_hdr_hit(l, x, &div) : -1;
            int pc = l->pressed_col;
            l->pressed_col = -1;
            ReleaseCapture();
            InvalidateRect(h, NULL, FALSE);
            if (c == pc) { NMLISTVIEW_ nm; memset(&nm, 0, sizeof nm); nm.iItem = -1; nm.iSubItem = c; cc_notify(h, LVN_COLUMNCLICK, &nm.hdr); }
        }
        return 0;
    }
    case WM_KEYDOWN: {
        NMLVKEYDOWN_ kd;
        memset(&kd, 0, sizeof kd);
        kd.wVKey = (u16)wp;
        cc_notify(h, LVN_KEYDOWN, &kd.hdr);
        int vis = lv_vis(l, &wi), i = l->focus, single = (wi.style & LVS_SINGLESEL) != 0;
        switch (wp) {
        case VK_UP: i--; break; case VK_DOWN: i++; break; case VK_PRIOR: i -= vis - 1; break; case VK_NEXT: i += vis - 1; break;
        case VK_HOME: i = 0; break; case VK_END: i = l->n - 1; break;
        case VK_SPACE: if (l->focus < l->n && !single) lv_set_state(h, l, l->focus, l->it[l->focus].state ^ LVIS_SELECTED, LVIS_SELECTED); return 0;
        case VK_RETURN: if (l->focus < l->n) lv_activate(h, l, l->focus, LVN_ITEMACTIVATE); return 0;
        case 'A': if (cc_key(VK_CONTROL) && !single) for (int k = 0; k < l->n; k++) lv_set_state(h, l, k, LVIS_SELECTED, LVIS_SELECTED); return 0;
        default: return 0;
        }
        if (i < 0) i = 0;
        if (i >= l->n) i = l->n - 1;
        if (i < 0) return 0;
        if (cc_key(VK_SHIFT) && !single) {
            int a = l->anchor < i ? l->anchor : i, b = l->anchor < i ? i : l->anchor;
            for (int k = 0; k < l->n; k++) lv_set_state(h, l, k, (k >= a && k <= b) ? LVIS_SELECTED : 0, LVIS_SELECTED);
            lv_set_state(h, l, i, LVIS_FOCUSED, LVIS_FOCUSED);
        } else if (cc_key(VK_CONTROL) && !single) lv_set_state(h, l, i, LVIS_FOCUSED, LVIS_FOCUSED);
        else { lv_select_only(h, l, i); l->anchor = i; }
        l->focus = i;
        lv_ensure(h, l, &wi, i);
        return 0;
    }
    case WM_CHAR: {
        wchar c = (wchar)wp;
        if (c <= ' ') return 0;
        for (int k = 1; k <= l->n; k++) {
            int i = (l->focus + k) % l->n;
            wchar b[260];
            const wchar *t = lv_text(h, l, i, 0, b, 260);
            if ((t[0] | 32) == (c | 32)) { lv_select_only(h, l, i); l->anchor = i; lv_ensure(h, l, &wi, i); break; }
        }
        return 0;
    }
    /* ---- columns ---- */
    case LVM_INSERTCOLUMNA: ansi = 1; /* fall through */
    case LVM_INSERTCOLUMNW: {
        const LVCOLUMN_ *c = (const LVCOLUMN_ *)lp;
        if (!c || l->ncol >= MAXCOL) return -1;
        int i = (int)wp;
        if (i < 0 || i > l->ncol) i = l->ncol;
        memmove(&l->col[i + 1], &l->col[i], (size_t)(l->ncol - i) * sizeof l->col[0]);
        memset(&l->col[i], 0, sizeof l->col[0]);
        l->col[i].cx = (c->mask & LVCF_WIDTH) ? c->cx : 100;
        l->col[i].fmt = (c->mask & LVCF_FMT) ? c->fmt : 0;
        if ((c->mask & LVCF_TEXT) && c->pszText) l->col[i].text = ansi ? a2w_dup((const char *)c->pszText) : cc_wdup((const wchar *)c->pszText);
        l->ncol++;
        lv_scroll(h, l, &wi);
        cc_inval(h);
        return i;
    }
    case LVM_SETCOLUMNA: ansi = 1; /* fall through */
    case LVM_SETCOLUMNW: {
        const LVCOLUMN_ *c = (const LVCOLUMN_ *)lp;
        if (!c || (int)wp < 0 || (int)wp >= l->ncol) return FALSE;
        if (c->mask & LVCF_WIDTH) l->col[wp].cx = c->cx;
        if (c->mask & LVCF_FMT) l->col[wp].fmt = c->fmt;
        if (c->mask & LVCF_TEXT) { proc_free(l->col[wp].text); l->col[wp].text = c->pszText ? (ansi ? a2w_dup((const char *)c->pszText) : cc_wdup((const wchar *)c->pszText)) : NULL; }
        cc_inval(h);
        return TRUE;
    }
    case LVM_GETCOLUMNA: ansi = 1; /* fall through */
    case LVM_GETCOLUMNW: {
        LVCOLUMN_ *c = (LVCOLUMN_ *)lp;
        if (!c || (int)wp < 0 || (int)wp >= l->ncol) return FALSE;
        if (c->mask & LVCF_WIDTH) c->cx = l->col[wp].cx;
        if (c->mask & LVCF_FMT) c->fmt = l->col[wp].fmt;
        if (c->mask & LVCF_SUBITEM) c->iSubItem = (int)wp;
        if (c->mask & LVCF_TEXT) cc_wstr_to(l->col[wp].text ? l->col[wp].text : (const wchar *)L"", ansi, c->pszText, c->cchTextMax);
        return TRUE;
    }
    case LVM_DELETECOLUMN:
        if ((int)wp < 0 || (int)wp >= l->ncol) return FALSE;
        proc_free(l->col[wp].text);
        memmove(&l->col[wp], &l->col[wp + 1], (size_t)(l->ncol - (int)wp - 1) * sizeof l->col[0]);
        l->ncol--;
        cc_inval(h);
        return TRUE;
    case LVM_GETCOLUMNWIDTH: return ((int)wp >= 0 && (int)wp < l->ncol) ? l->col[wp].cx : (lv_report(l, &wi) ? 0 : wi.client_cx);
    case LVM_SETCOLUMNWIDTH: {
        if ((int)wp < 0 || (int)wp >= l->ncol) return FALSE;
        int w = (int)(short)(lp & 0xFFFF);
        if (w == -1 || w == -2) {                                     /* LVSCW_AUTOSIZE (_USEHEADER) */
            HDC dc = GetDC(h);
            int mw = w == -2 && l->col[wp].text ? cc_text_w(dc, l->col[wp].text, wlen(l->col[wp].text)) : 0;
            for (int i = 0; i < l->n; i++) { wchar b[260]; const wchar *t = lv_text(h, l, i, (int)wp, b, 260); int tw = cc_text_w(dc, t, wlen(t)); if (tw > mw) mw = tw; }
            ReleaseDC(h, dc);
            w = mw + 24 + (wp == 0 && l->il_small ? 22 : 0);
            if (w == -2 && (int)wp == l->ncol - 1) { int rest = wi.client_cx - (lv_total_w(l) - l->col[wp].cx); if (rest > w) w = rest; }
        }
        l->col[wp].cx = w;
        lv_scroll(h, l, &wi);
        cc_inval(h);
        return TRUE;
    }
    case LVM_GETHEADER: return 0;
    /* ---- items ---- */
    case LVM_INSERTITEMA: ansi = 1; /* fall through */
    case LVM_INSERTITEMW: return lp ? lv_insert(h, l, &wi, (const LVITEM_ *)lp, ansi) : -1;
    case LVM_SETITEMA: ansi = 1; /* fall through */
    case LVM_SETITEMW: return lp ? lv_set_item(h, l, (const LVITEM_ *)lp, ansi) : FALSE;
    case LVM_GETITEMA: ansi = 1; /* fall through */
    case LVM_GETITEMW: return lp ? lv_get_item(h, l, (LVITEM_ *)lp, ansi) : FALSE;
    case LVM_SETITEMTEXTA: ansi = 1; /* fall through */
    case LVM_SETITEMTEXTW: {
        LVITEM_ it = *(const LVITEM_ *)lp;
        it.iItem = (int)wp; it.mask = LVIF_TEXT;
        return lv_set_item(h, l, &it, ansi);
    }
    case LVM_GETITEMTEXTA: ansi = 1; /* fall through */
    case LVM_GETITEMTEXTW: {
        LVITEM_ *it = (LVITEM_ *)lp;
        if (!it || (int)wp < 0 || (int)wp >= l->n) return 0;
        wchar b[260];
        const wchar *t = lv_text(h, l, (int)wp, it->iSubItem, b, 260);
        cc_wstr_to(t, ansi, it->pszText, it->cchTextMax);
        return ansi ? (LRESULT)strlen((char *)it->pszText) : wlen((wchar *)it->pszText);
    }
    case LVM_DELETEITEM: if ((int)wp < 0 || (int)wp >= l->n) return FALSE; lv_delete(h, l, &wi, (int)wp); return TRUE;
    case LVM_DELETEALLITEMS: {
        NMLISTVIEW_ nm;
        memset(&nm, 0, sizeof nm);
        nm.iItem = -1;
        cc_notify(h, LVN_DELETEALLITEMS, &nm.hdr);
        for (int i = 0; i < l->n; i++) lv_free_item(&l->it[i]);
        l->n = 0; l->top = 0; l->focus = 0; l->anchor = 0;
        lv_scroll(h, l, &wi);
        cc_inval(h);
        return TRUE;
    }
    case LVM_GETITEMCOUNT: return l->n;
    case LVM_SETITEMCOUNT: return TRUE;
    case LVM_SETITEMSTATE: { const LVITEM_ *it = (const LVITEM_ *)lp; if (!it) return FALSE; lv_set_state(h, l, (int)wp, it->state, it->stateMask); return TRUE; }
    case LVM_GETITEMSTATE: return ((int)wp >= 0 && (int)wp < l->n) ? (LRESULT)(l->it[wp].state & (UINT)lp) : 0;
    case LVM_GETSELECTEDCOUNT: { int c = 0; for (int i = 0; i < l->n; i++) if (l->it[i].state & LVIS_SELECTED) c++; return c; }
    case LVM_GETNEXTITEM: {
        UINT f = (UINT)(lp & 0xFFFF);
        int start = (int)wp;
        if (f & LVNI_ABOVE) { for (int i = start - 1; i >= 0; i--) if (!(f & 3) || (l->it[i].state & f & 3)) return i; return -1; }
        for (int i = start + 1; i < l->n; i++) {
            if ((f & LVNI_SELECTED) && !(l->it[i].state & LVIS_SELECTED)) continue;
            if ((f & LVNI_FOCUSED) && !(l->it[i].state & LVIS_FOCUSED)) continue;
            return i;
        }
        return -1;
    }
    case LVM_GETSELECTIONMARK: return l->anchor;
    case LVM_SETSELECTIONMARK: { int o = l->anchor; l->anchor = (int)lp; return o; }
    case LVM_ENSUREVISIBLE: lv_ensure(h, l, &wi, (int)wp); return TRUE;
    case LVM_ISITEMVISIBLE: return (int)wp >= l->top && (int)wp < l->top + lv_vis(l, &wi);
    case LVM_GETTOPINDEX: return l->top;
    case LVM_GETCOUNTPERPAGE: return lv_vis(l, &wi);
    case LVM_SCROLL: lv_set_top(h, l, &wi, l->top + (int)lp / (l->rowh ? l->rowh : 1)); return TRUE;
    case LVM_REDRAWITEMS: case LVM_UPDATE: cc_inval(h); return TRUE;
    case LVM_ARRANGE: return TRUE;
    case LVM_GETITEMRECT: case LVM_GETSUBITEMRECT: {
        RECT *r = (RECT *)lp;
        if (!r || (int)wp < 0 || (int)wp >= l->n) return FALSE;
        int y = lv_hdr(l, &wi) + ((int)wp - l->top) * l->rowh;
        r->top = y; r->bottom = y + l->rowh;
        r->left = -l->hscroll; r->right = lv_report(l, &wi) && l->ncol ? r->left + lv_total_w(l) : wi.client_cx;
        if (msg == LVM_GETSUBITEMRECT && r->top >= 0 && r->top < l->ncol) {
            int s = r->top, cx = -l->hscroll;
            for (int c = 0; c < s; c++) cx += l->col[c].cx;
            r->top = y; r->left = cx; r->right = cx + l->col[s].cx;
        } else if (msg == LVM_GETITEMRECT && r->left == LVIR_LABEL) { }
        return TRUE;
    }
    case LVM_HITTEST: case LVM_SUBITEMHITTEST: {
        LVHITTESTINFO_ *ht = (LVHITTESTINFO_ *)lp;
        if (!ht) return -1;
        int col, flags;
        int i = lv_hit(l, &wi, ht->pt.x, ht->pt.y, &col, &flags);
        ht->flags = (UINT)flags; ht->iItem = i;
        if (msg == LVM_SUBITEMHITTEST) ht->iSubItem = col < 0 ? 0 : col;
        return i;
    }
    case LVM_FINDITEMW: case LVM_FINDITEMA: {
        const LVFINDINFO_ *fi = (const LVFINDINFO_ *)lp;
        if (!fi) return -1;
        wchar want[260];
        if (fi->flags & 2) want[0] = 0; else cc_wstr_from(fi->psz, msg == LVM_FINDITEMA, want, 260);
        int n = wlen(want);
        for (int k = 0; k < l->n; k++) {
            int i = (int)wp + 1 + k;
            if (i >= l->n) { if (!(fi->flags & 0x20)) break; i -= l->n; }
            if (fi->flags & 1) { if (l->it[i].lp == fi->lParam) return i; continue; }       /* LVFI_PARAM */
            wchar b[260];
            const wchar *t = lv_text(h, l, i, 0, b, 260);
            if (fi->flags & 8) { int j = 0; while (j < n && t[j] && (t[j] | 32) == (want[j] | 32)) j++; if (j == n) return i; }   /* LVFI_PARTIAL */
            else if (!wicmp(t, want)) return i;
        }
        return -1;
    }
    case LVM_SORTITEMS: case LVM_SORTITEMSEX: {
        typedef int (WINAPI *cmp_fn)(LPARAM, LPARAM, LPARAM);
        cmp_fn cmp = (cmp_fn)lp;
        if (!cmp) return FALSE;
        int *ord = proc_alloc((size_t)(l->n ? l->n : 1) * sizeof(int));
        lvitem *tmp = proc_alloc((size_t)(l->n ? l->n : 1) * sizeof(lvitem));
        if (!ord || !tmp) { proc_free(ord); proc_free(tmp); return FALSE; }
        for (int i = 0; i < l->n; i++) ord[i] = i;
        for (int i = 1; i < l->n; i++) {                             /* insertion sort of indexes (stable); the list is not touched meanwhile */
            int t = ord[i], j = i - 1;
            while (j >= 0 && cmp(msg == LVM_SORTITEMS ? l->it[ord[j]].lp : ord[j], msg == LVM_SORTITEMS ? l->it[t].lp : t, (LPARAM)wp) > 0) { ord[j + 1] = ord[j]; j--; }
            ord[j + 1] = t;
        }
        for (int i = 0; i < l->n; i++) tmp[i] = l->it[ord[i]];
        memcpy(l->it, tmp, (size_t)l->n * sizeof(lvitem));
        proc_free(ord); proc_free(tmp);
        for (int i = 0; i < l->n; i++) if (l->it[i].state & LVIS_FOCUSED) l->focus = i;
        cc_inval(h);
        return TRUE;
    }
    case LVM_SETIMAGELIST: {
        HIMAGELIST o;
        if (wp == LVSIL_SMALL) { o = l->il_small; l->il_small = (HIMAGELIST)lp; lv_metrics(h, l); }
        else if (wp == LVSIL_STATE) { o = l->il_state; l->il_state = (HIMAGELIST)lp; }
        else { o = l->il_normal; l->il_normal = (HIMAGELIST)lp; }
        cc_inval(h);
        return (LRESULT)o;
    }
    case LVM_GETIMAGELIST: return (LRESULT)(wp == LVSIL_SMALL ? l->il_small : wp == LVSIL_STATE ? l->il_state : l->il_normal);
    case LVM_SETEXTENDEDLISTVIEWSTYLE: { DWORD o = l->exstyle, mask = wp ? (DWORD)wp : 0xFFFFFFFF; l->exstyle = (o & ~mask) | ((DWORD)lp & mask); cc_inval(h); return o; }
    case LVM_GETEXTENDEDLISTVIEWSTYLE: return l->exstyle;
    case LVM_SETBKCOLOR: l->bk = (COLORREF)lp; cc_inval(h); return TRUE;
    case LVM_GETBKCOLOR: return l->bk == CLR_DEFAULT ? RGBc(255, 255, 255) : l->bk;
    case LVM_SETTEXTCOLOR: l->text = (COLORREF)lp; cc_inval(h); return TRUE;
    case LVM_GETTEXTCOLOR: return l->text == CLR_DEFAULT ? px2cref(TH_CTRL_TEXT) : l->text;
    case LVM_SETTEXTBKCOLOR: l->textbk = (COLORREF)lp; return TRUE;
    case LVM_GETTEXTBKCOLOR: return l->textbk;
    case LVM_SETVIEW: if (wp > 4) return -1; l->view_override = (int)wp == 4 ? LVS_REPORT : (int)wp; cc_inval(h); lv_scroll(h, l, &wi); return 1;
    case LVM_GETVIEW: return lv_view(l, &wi);
    case LVM_GETSTRINGWIDTHW: case LVM_GETSTRINGWIDTHA: {
        wchar b[260];
        cc_wstr_from((const void *)lp, msg == LVM_GETSTRINGWIDTHA, b, 260);
        HDC dc = GetDC(h);
        int w = cc_text_w(dc, b, wlen(b));
        ReleaseDC(h, dc);
        return w;
    }
    case LVM_SETCALLBACKMASK: case LVM_SETICONSPACING: case LVM_SETHOTITEM: case LVM_SETCOLUMNORDERARRAY: case LVM_SETWORKAREAS: return TRUE;
    case LVM_GETCALLBACKMASK: return 0;
    case LVM_GETHOTITEM: return l->hot;
    case LVM_GETEDITCONTROL: return 0;
    case LVM_GETORIGIN: if (lp) { ((POINT *)lp)->x = 0; ((POINT *)lp)->y = 0; } return TRUE;
    case LVM_GETITEMSPACING: return ((LRESULT)l->rowh << 16) | 64;
    case LVM_SETUNICODEFORMAT: return TRUE;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

PAINTABLE(ListViewProc)
void cc_listview_register(void) { cc_register((const wchar *)L"SysListView32", ListViewProc_, CS_DBLCLKS, 32512); }
