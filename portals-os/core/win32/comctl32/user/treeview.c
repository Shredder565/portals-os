/*
 * treeview.c - SysTreeView32 (comctl32): items with children, expand /
 * collapse (Windows 11 chevrons instead of +/- boxes), selection, images
 * from an image list (normal and selected), lines (TVS_HASLINES), keyboard
 * (arrows: up/down move, right expands / goes to the first child, left
 * collapses / goes to the parent; Home/End, PgUp/PgDn, Enter), wheel, a
 * vertical scroll bar, text callbacks, TVM_SORTCHILDREN.
 * Notifications: TVN_SELCHANGING/SELCHANGED, TVN_ITEMEXPANDING/EXPANDED,
 * TVN_GETDISPINFO, TVN_DELETEITEM, NM_CLICK, NM_DBLCLK, NM_RCLICK, NM_RETURN
 * (W or A codes as the parent window is Unicode or not).
 */
#include "cc.h"

#define TVS_HASBUTTONS 1
#define TVS_HASLINES 2
#define TVS_LINESATROOT 4
#define TVS_SHOWSELALWAYS 0x20
#define TVS_FULLROWSELECT 0x1000
#define TVIF_TEXT 1
#define TVIF_IMAGE 2
#define TVIF_PARAM 4
#define TVIF_STATE 8
#define TVIF_HANDLE 0x10
#define TVIF_SELECTEDIMAGE 0x20
#define TVIF_CHILDREN 0x40
#define TVIS_SELECTED 2
#define TVIS_BOLD 0x10
#define TVIS_EXPANDED 0x20
#define TVIS_EXPANDEDONCE 0x40
#define TVE_COLLAPSE 1
#define TVE_EXPAND 2
#define TVE_TOGGLE 3
#define TVGN_ROOT 0
#define TVGN_NEXT 1
#define TVGN_PREVIOUS 2
#define TVGN_PARENT 3
#define TVGN_CHILD 4
#define TVGN_FIRSTVISIBLE 5
#define TVGN_NEXTVISIBLE 6
#define TVGN_PREVIOUSVISIBLE 7
#define TVGN_DROPHILITE 8
#define TVGN_CARET 9
#define TVGN_LASTVISIBLE 0xA
#define TVI_ROOT ((ti *)(LONG_PTR)-0x10000)
#define TVI_FIRST ((ti *)(LONG_PTR)-0x0FFFF)
#define TVI_LAST ((ti *)(LONG_PTR)-0x0FFFE)
#define TVI_SORT ((ti *)(LONG_PTR)-0x0FFFD)
#define TVHT_NOWHERE 1
#define TVHT_ONITEMICON 2
#define TVHT_ONITEMLABEL 4
#define TVHT_ONITEMINDENT 8
#define TVHT_ONITEMBUTTON 0x10
#define TVHT_ONITEMRIGHT 0x20
#define TVHT_ONITEMSTATEICON 0x40
#define TVS_CHECKBOXES 0x100
#define TVSIL_NORMAL 0
#define TVSIL_STATE 2
enum { TVM_INSERTITEMA = 0x1100, TVM_DELETEITEM, TVM_EXPAND, TVM_GETITEMRECT = 0x1104, TVM_GETCOUNT, TVM_GETINDENT, TVM_SETINDENT,
       TVM_GETIMAGELIST, TVM_SETIMAGELIST, TVM_GETNEXTITEM, TVM_SELECTITEM, TVM_GETITEMA, TVM_SETITEMA, TVM_EDITLABELA,
       TVM_GETEDITCONTROL, TVM_GETVISIBLECOUNT, TVM_HITTEST, TVM_CREATEDRAGIMAGE, TVM_SORTCHILDREN, TVM_ENSUREVISIBLE,
       TVM_SORTCHILDRENCB, TVM_ENDEDITLABELNOW, TVM_GETISEARCHSTRINGA, TVM_SETTOOLTIPS, TVM_GETTOOLTIPS, TVM_SETINSERTMARK,
       TVM_SETITEMHEIGHT, TVM_GETITEMHEIGHT, TVM_SETBKCOLOR, TVM_SETTEXTCOLOR, TVM_GETBKCOLOR, TVM_GETTEXTCOLOR,
       TVM_SETSCROLLTIME, TVM_GETSCROLLTIME, TVM_SETINSERTMARKCOLOR = 0x1125, TVM_GETINSERTMARKCOLOR, TVM_GETITEMSTATE,
       TVM_SETLINECOLOR, TVM_GETLINECOLOR, TVM_MAPACCIDTOHTREEITEM, TVM_MAPHTREEITEMTOACCID, TVM_SETEXTENDEDSTYLE,
       TVM_GETEXTENDEDSTYLE, TVM_INSERTITEMW = 0x1132, TVM_GETITEMW = 0x113E, TVM_SETITEMW, TVM_EDITLABELW = 0x1141 };
#define TVN_SELCHANGINGA (-401)
#define TVN_SELCHANGEDA (-402)
#define TVN_GETDISPINFOA (-403)
#define TVN_ITEMEXPANDINGA (-405)
#define TVN_ITEMEXPANDEDA (-406)
#define TVN_DELETEITEMA (-409)
#define TVN_SELCHANGINGW (-450)
#define TVN_SELCHANGEDW (-451)
#define TVN_GETDISPINFOW (-452)
#define TVN_ITEMEXPANDINGW (-454)
#define TVN_ITEMEXPANDEDW (-455)
#define TVN_DELETEITEMW (-458)
#define TVN_KEYDOWN (-412)
#define TVC_UNKNOWN 0
#define TVC_BYMOUSE 1
#define TVC_BYKEYBOARD 2

typedef struct ti {
    struct ti *parent, *child, *next, *prev;
    wchar *text;                                  /* LPSTR_TEXTCALLBACKW for callbacks */
    int image, simage, children;                  /* children: I_CHILDRENCALLBACK (-2) or 0/1 from TVIF_CHILDREN, -1 = count them */
    UINT state;
    LPARAM lp;
    u32 magic;
} ti;
#define TI_MAGIC 0x54495445u
/* TVITEMW (x64) */
typedef struct { UINT mask; ti *hItem; UINT state, stateMask; void *pszText; int cchTextMax, iImage, iSelectedImage, cChildren; LPARAM lParam; } TVITEM_;
typedef struct { ti *hParent, *hInsertAfter; TVITEM_ item; } TVINSERT_;
typedef struct { NMHDR hdr; UINT action; TVITEM_ itemOld, itemNew; POINT ptDrag; } NMTREEVIEW_;
typedef struct { NMHDR hdr; TVITEM_ item; } NMTVDISPINFO_;
typedef struct { POINT pt; UINT flags; ti *hItem; } TVHITTEST_;

typedef struct {
    ti root;                              /* its children are the top-level items */
    ti *sel, *hot;
    int top, rowh, indent, focused, init, count;
    HIMAGELIST il, il_state;
    COLORREF bk, text;
} tv_t;

static int ti_ok(ti *t) { return t && (ULONG_PTR)t > 0x10000 && (ULONG_PTR)t < 0xFFFFFFFFFFFF0000ull && t->magic == TI_MAGIC; }
static int tv_has_children(ti *t) { return t->child || t->children > 0 || t->children == -2; }
static int tv_expanded(ti *t) { return (t->state & TVIS_EXPANDED) && t->child; }
/* the next item in display order (expanded parents show their children) */
static ti *tv_next_vis(ti *t)
{
    if (tv_expanded(t)) return t->child;
    while (t) { if (t->next) return t->next; t = t->parent; if (t && !t->parent) return NULL; }
    return NULL;
}
static ti *tv_first(tv_t *v) { return v->root.child; }
static int tv_depth(ti *t) { int d = 0; while (t->parent && t->parent->parent) { d++; t = t->parent; } return d; }
static int tv_index(tv_t *v, ti *want)
{
    int i = 0;
    for (ti *t = tv_first(v); t; t = tv_next_vis(t), i++) if (t == want) return i;
    return -1;
}
static ti *tv_at(tv_t *v, int idx)
{
    int i = 0;
    for (ti *t = tv_first(v); t; t = tv_next_vis(t), i++) if (i == idx) return t;
    return NULL;
}
static int tv_count_vis(tv_t *v) { int n = 0; for (ti *t = tv_first(v); t; t = tv_next_vis(t)) n++; return n; }
static int tv_vis(tv_t *v, wnd_info *wi) { int n = wi->client_cy / v->rowh; return n < 1 ? 1 : n; }
static int tv_ansi(HWND h) { return !cc_parent_unicode(h); }

static void tv_scroll(HWND h, tv_t *v, wnd_info *wi)
{
    int n = tv_count_vis(v);
    struct { UINT cb, mask; int mn, mx; UINT page; int pos, track; } si = { 28, 1 | 2 | 4, 0, n ? n - 1 : 0, (UINT)tv_vis(v, wi), v->top, 0 };
    SetScrollInfo(h, 1, &si, TRUE);
}
static void tv_set_top(HWND h, tv_t *v, wnd_info *wi, int top)
{
    int mx = tv_count_vis(v) - tv_vis(v, wi);
    if (top > mx) top = mx;
    if (top < 0) top = 0;
    if (top != v->top) { v->top = top; cc_inval(h); }
    tv_scroll(h, v, wi);
}
static void tv_ensure(HWND h, tv_t *v, wnd_info *wi, ti *t)
{
    for (ti *p = t->parent; p && p->parent; p = p->parent) if (!(p->state & TVIS_EXPANDED)) p->state |= TVIS_EXPANDED;
    int i = tv_index(v, t), vis = tv_vis(v, wi);
    if (i < 0) return;
    if (i < v->top) tv_set_top(h, v, wi, i);
    else if (i >= v->top + vis) tv_set_top(h, v, wi, i - vis + 1);
    else tv_scroll(h, v, wi);
}

static void tv_fill(ti *t, TVITEM_ *it, UINT mask)
{
    memset(it, 0, sizeof *it);
    if (!t) return;
    it->mask = mask | TVIF_HANDLE; it->hItem = t; it->state = t->state; it->stateMask = 0xFFFF; it->lParam = t->lp;
    it->iImage = t->image; it->iSelectedImage = t->simage; it->cChildren = tv_has_children(t);
}
static const wchar *tv_text(HWND h, ti *t, wchar *buf, int n)
{
    if (t->text != LPSTR_TEXTCALLBACKW) return t->text ? t->text : (const wchar *)L"";
    NMTVDISPINFO_ di;
    int ansi = tv_ansi(h);
    char abuf[260];
    tv_fill(t, &di.item, TVIF_TEXT);
    buf[0] = 0; abuf[0] = 0;
    di.item.pszText = ansi ? (void *)abuf : (void *)buf; di.item.cchTextMax = ansi ? (int)sizeof abuf : n;
    cc_notify(h, ansi ? TVN_GETDISPINFOA : TVN_GETDISPINFOW, &di.hdr);
    if (ansi) { a2w(di.item.pszText ? (const char *)di.item.pszText : "", buf, n); return buf; }
    if (di.item.pszText && di.item.pszText != buf) wcpy(buf, (const wchar *)di.item.pszText, n);
    return buf;
}
static LRESULT tv_notify(HWND h, int wcode, int acode, NMTREEVIEW_ *nm) { return cc_notify(h, tv_ansi(h) ? acode : wcode, &nm->hdr); }

static int tv_select(HWND h, tv_t *v, wnd_info *wi, ti *t, UINT how)
{
    if (t == v->sel) { if (t) tv_ensure(h, v, wi, t); return TRUE; }
    NMTREEVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    nm.action = how;
    tv_fill(v->sel, &nm.itemOld, TVIF_STATE | TVIF_PARAM);
    tv_fill(t, &nm.itemNew, TVIF_STATE | TVIF_PARAM);
    if (tv_notify(h, TVN_SELCHANGINGW, TVN_SELCHANGINGA, &nm)) return FALSE;
    if (v->sel && ti_ok(v->sel)) v->sel->state &= ~TVIS_SELECTED;
    ti *old = v->sel;
    v->sel = t;
    if (t) { t->state |= TVIS_SELECTED; tv_ensure(h, v, wi, t); }
    cc_inval(h);
    memset(&nm, 0, sizeof nm);
    nm.action = how;
    tv_fill(old && ti_ok(old) ? old : NULL, &nm.itemOld, TVIF_STATE | TVIF_PARAM);
    tv_fill(t, &nm.itemNew, TVIF_STATE | TVIF_PARAM);
    tv_notify(h, TVN_SELCHANGEDW, TVN_SELCHANGEDA, &nm);
    return TRUE;
}
static int tv_expand(HWND h, tv_t *v, wnd_info *wi, ti *t, UINT how)
{
    if (!ti_ok(t)) return FALSE;
    how &= 3;
    int open = how == TVE_TOGGLE ? !(t->state & TVIS_EXPANDED) : how == TVE_EXPAND;
    if (open == ((t->state & TVIS_EXPANDED) != 0)) return TRUE;
    NMTREEVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    nm.action = open ? TVE_EXPAND : TVE_COLLAPSE;
    tv_fill(t, &nm.itemNew, TVIF_STATE | TVIF_PARAM | TVIF_HANDLE);
    if (tv_notify(h, TVN_ITEMEXPANDINGW, TVN_ITEMEXPANDINGA, &nm)) return FALSE;
    if (open) t->state |= TVIS_EXPANDED | TVIS_EXPANDEDONCE; else t->state &= ~TVIS_EXPANDED;
    if (!open && v->sel && v->sel != t) for (ti *p = v->sel->parent; p; p = p->parent) if (p == t) { tv_select(h, v, wi, t, TVC_UNKNOWN); break; }
    tv_set_top(h, v, wi, v->top);
    cc_inval(h);
    tv_fill(t, &nm.itemNew, TVIF_STATE | TVIF_PARAM | TVIF_HANDLE);
    tv_notify(h, TVN_ITEMEXPANDEDW, TVN_ITEMEXPANDEDA, &nm);
    return TRUE;
}

static ti *tv_insert(HWND h, tv_t *v, wnd_info *wi, const TVINSERT_ *ins, int ansi)
{
    ti *parent = (!ins->hParent || ins->hParent == TVI_ROOT) ? &v->root : ins->hParent;
    if (parent != &v->root && !ti_ok(parent)) return NULL;
    ti *t = proc_alloc(sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->magic = TI_MAGIC; t->parent = parent; t->children = -1;
    const TVITEM_ *it = &ins->item;
    if (it->mask & TVIF_TEXT) t->text = it->pszText == (void *)LPSTR_TEXTCALLBACKW ? LPSTR_TEXTCALLBACKW :
                                        it->pszText ? (ansi ? a2w_dup((const char *)it->pszText) : cc_wdup((const wchar *)it->pszText)) : NULL;
    t->image = (it->mask & TVIF_IMAGE) ? it->iImage : 0;
    t->simage = (it->mask & TVIF_SELECTEDIMAGE) ? it->iSelectedImage : t->image;
    if (it->mask & TVIF_PARAM) t->lp = it->lParam;
    if (it->mask & TVIF_STATE) t->state = it->state & it->stateMask & ~TVIS_SELECTED;
    { wnd_info si; if (!(t->state & 0xF000) && cc_info(h, &si) && (si.style & TVS_CHECKBOXES)) t->state |= 0x1000; }      /* a new item has an empty box */
    if (it->mask & TVIF_CHILDREN) t->children = it->cChildren;
    /* where */
    ti *after = ins->hInsertAfter;
    if (after == TVI_SORT) {
        after = NULL;
        for (ti *c = parent->child; c; c = c->next) {
            const wchar *a = c->text && c->text != LPSTR_TEXTCALLBACKW ? c->text : (const wchar *)L"";
            if (wicmp(a, t->text && t->text != LPSTR_TEXTCALLBACKW ? t->text : (const wchar *)L"") <= 0) after = c; else break;
        }
        if (!after) after = TVI_FIRST;
    }
    if (after == TVI_FIRST || !parent->child) {
        t->next = parent->child;
        if (parent->child) parent->child->prev = t;
        parent->child = t;
    } else {
        ti *a = parent->child;
        if (after == TVI_LAST || !ti_ok(after) || after->parent != parent) while (a->next) a = a->next;
        else a = after;
        t->next = a->next; t->prev = a;
        if (a->next) a->next->prev = t;
        a->next = t;
    }
    v->count++;
    tv_scroll(h, v, wi);
    cc_inval(h);
    return t;
}
static void tv_free(HWND h, tv_t *v, ti *t)
{
    while (t->child) { ti *c = t->child; t->child = c->next; tv_free(h, v, c); }
    NMTREEVIEW_ nm;
    memset(&nm, 0, sizeof nm);
    tv_fill(t, &nm.itemOld, TVIF_PARAM | TVIF_HANDLE);
    tv_notify(h, TVN_DELETEITEMW, TVN_DELETEITEMA, &nm);
    if (v->sel == t) v->sel = NULL;
    if (v->hot == t) v->hot = NULL;
    if (t->text != LPSTR_TEXTCALLBACKW) proc_free(t->text);
    t->magic = 0;
    proc_free(t);
    v->count--;
}
static void tv_delete(HWND h, tv_t *v, wnd_info *wi, ti *t)
{
    if (t == &v->root) { while (v->root.child) tv_delete(h, v, wi, v->root.child); v->top = 0; tv_scroll(h, v, wi); return; }
    if (t->prev) t->prev->next = t->next; else t->parent->child = t->next;
    if (t->next) t->next->prev = t->prev;
    t->next = t->prev = NULL;
    int was_sel = v->sel && (v->sel == t);
    for (ti *s = v->sel; s && !was_sel; s = s->parent) if (s == t) was_sel = 1;
    if (was_sel) v->sel = NULL;
    while (t->child) { ti *c = t->child; t->child = c->next; c->next = NULL; tv_free(h, v, c); }
    tv_free(h, v, t);
    tv_set_top(h, v, wi, v->top);
    cc_inval(h);
}

/* the picture of an item's state (bits 12-15: the number of a picture in the state list; with TVS_CHECKBOXES alone our own box) */
static int tv_state_w(tv_t *v, const wnd_info *wi, const ti *t)
{
    int w = 16;
    if (!(t->state >> 12 & 15)) return 0;
    if (v->il_state) ImageList_GetIconSize(v->il_state, &w, NULL); else if (!(wi->style & TVS_CHECKBOXES)) return 0;
    return w + 4;
}
static void tv_toggle(HWND h, ti *t) { t->state = (t->state & ~0xF000u) | ((t->state >> 12 & 15) == 2 ? 0x1000 : 0x2000); cc_inval(h); }
static void tv_paint(HWND h, tv_t *v, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, fh = pd_widths(dc)[95];
    u32 bg = v->bk != CLR_DEFAULT && v->bk != CLR_NONE ? cref2px(v->bk) : 0xFFFFFF, tc = v->text != CLR_DEFAULT ? cref2px(v->text) : TH_CTRL_TEXT;
    pd_fill(dc, 0, 0, W, H, bg);
    int root_btn = (wi->style & TVS_LINESATROOT) && (wi->style & (TVS_HASBUTTONS | TVS_HASLINES));
    int isz = 16;
    if (v->il) ImageList_GetIconSize(v->il, &isz, NULL);
    int i = 0, y = 0;
    for (ti *t = tv_first(v); t && y < H; t = tv_next_vis(t), i++) {
        if (i < v->top) continue;
        const int swd = tv_state_w(v, wi, t);
        int d = tv_depth(t) + root_btn, x = 6 + d * v->indent + swd;
        int sel = t == v->sel && (v->focused || (wi->style & TVS_SHOWSELALWAYS));
        wchar b[260];
        const wchar *txt = tv_text(h, t, b, 260);
        int tw = cc_text_w(dc, txt, wlen(txt));
        int lx = x + (v->il ? isz + 6 : 0);
        int r0 = (wi->style & TVS_FULLROWSELECT) ? 2 : lx - 6, r1 = (wi->style & TVS_FULLROWSELECT) ? W - 2 : lx + tw + 8;
        if (sel) pd_round(dc, PD_FILL_ROUND, r0, y + 1, r1, y + v->rowh - 1, 4, v->focused ? 0xF8DCC4 : 0xEDE6DF);
        else if (t == v->hot) pd_round(dc, PD_FILL_ROUND, r0, y + 1, r1, y + v->rowh - 1, 4, 0xF5F0EB);
        if (sel && v->focused) pd_round(dc, PD_FILL_ROUND, r0, y + 6, r0 + 3, y + v->rowh - 6, 1, TH_ACCENT);
        if ((wi->style & TVS_HASLINES) && d > 0) {                  /* dotted connector to the parent */
            int px = x - swd - v->indent / 2 - 2, cy = y + v->rowh / 2;
            for (int k = px; k < x - swd - 2; k += 2) pd_fill(dc, k, cy, k + 1, cy + 1, 0xC8BCB0);
            for (int k = y; k < (t->next ? y + v->rowh : cy); k += 2) pd_fill(dc, px, k, px + 1, k + 1, 0xC8BCB0);
        }
        if (((wi->style & TVS_HASBUTTONS) && (d > 0 || root_btn)) && tv_has_children(t)) {   /* the chevron */
            float cx = x - swd - v->indent / 2.0f - 2, cy = y + v->rowh / 2.0f;
            u32 c = 0x6B5D52;
            if (t->state & TVIS_EXPANDED) { pd_line(dc, cx - 4, cy - 2, cx, cy + 2, c); pd_line(dc, cx, cy + 2, cx + 4, cy - 2, c); }
            else { pd_line(dc, cx - 2, cy - 4, cx + 2, cy, c); pd_line(dc, cx + 2, cy, cx - 2, cy + 4, c); }
        }
        if (swd && v->il_state) { int sh = 16; ImageList_GetIconSize(v->il_state, NULL, &sh); ImageList_Draw(v->il_state, (int)(t->state >> 12 & 15), dc, x - swd, y + (v->rowh - sh) / 2, 1); }
        else if (swd) {
            const int by = y + (v->rowh - 14) / 2, bx = x - swd, on = (t->state >> 12 & 15) == 2;
            pd_round(dc, PD_FILL_ROUND, bx, by, bx + 14, by + 14, 3, on ? TH_ACCENT : 0x9A8E84);
            if (!on) pd_round(dc, PD_FILL_ROUND, bx + 1, by + 1, bx + 13, by + 13, 2, 0xFFFFFF);
            else { pd_line(dc, bx + 3, by + 7, bx + 6, by + 10, 0xFFFFFF); pd_line(dc, bx + 6, by + 10, bx + 11, by + 4, 0xFFFFFF); }
        }
        if (v->il) ImageList_Draw(v->il, sel ? t->simage : t->image, dc, x, y + (v->rowh - isz) / 2, 1);
        pd_text(dc, lx, y + (v->rowh - fh) / 2, tc, txt, wlen(txt));
        if (t->state & TVIS_BOLD) pd_text(dc, lx + 1, y + (v->rowh - fh) / 2, tc, txt, wlen(txt));
        y += v->rowh;
    }
    EndPaint(h, &ps);
}

static ti *tv_hit(tv_t *v, wnd_info *wi, int x, int y, UINT *flags)
{
    *flags = TVHT_NOWHERE;
    if (y < 0) return NULL;
    ti *t = tv_at(v, v->top + y / v->rowh);
    if (!t) return NULL;
    int root_btn = (wi->style & TVS_LINESATROOT) && (wi->style & (TVS_HASBUTTONS | TVS_HASLINES));
    int d = tv_depth(t) + root_btn, ix = 6 + d * v->indent;
    if (x < ix - v->indent + 2) *flags = TVHT_ONITEMINDENT;
    else if (x < ix) *flags = tv_has_children(t) ? TVHT_ONITEMBUTTON : TVHT_ONITEMINDENT;
    else if (x < ix + tv_state_w(v, wi, t)) *flags = TVHT_ONITEMSTATEICON;
    else if (v->il && x < ix + tv_state_w(v, wi, t) + 22) *flags = TVHT_ONITEMICON;
    else *flags = TVHT_ONITEMLABEL;
    return t;
}

static LRESULT WINAPI TreeViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    tv_t *v = ctl_state(h, sizeof(tv_t));
    wnd_info wi;
    if (!v || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!v->init) { v->init = 1; v->indent = 20; v->rowh = cc_font_h(h) + 10; v->bk = CLR_DEFAULT; v->text = CLR_DEFAULT; v->root.state = TVIS_EXPANDED; v->root.magic = 0; }
    int ansi = 0;
    switch (msg) {
    case WM_NCDESTROY: while (v->root.child) { ti *c = v->root.child; v->root.child = c->next; tv_free(h, v, c); } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: tv_paint(h, v, &wi); return 0;
    case WM_SIZE: tv_set_top(h, v, &wi, v->top); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); v->rowh = cc_font_h(h) + 10; cc_inval(h); return 0;
    case WM_SETFOCUS: { v->focused = 1; cc_inval(h); NMHDR nm; cc_notify(h, NM_SETFOCUS, &nm); return 0; }
    case WM_KILLFOCUS: { v->focused = 0; cc_inval(h); NMHDR nm; cc_notify(h, NM_KILLFOCUS, &nm); return 0; }
    case WM_GETDLGCODE: return 0x1 | 0x80;
    case WM_MOUSEWHEEL: tv_set_top(h, v, &wi, v->top - (short)(wp >> 16) / 40); return 0;
    case WM_VSCROLL: {
        int vis = tv_vis(v, &wi), t = v->top;
        switch (wp & 0xFFFF) {
        case 0: t--; break; case 1: t++; break; case 2: t -= vis; break; case 3: t += vis; break;
        case 4: case 5: t = (int)(short)(wp >> 16); break; case 6: t = 0; break; case 7: t = tv_count_vis(v); break;
        }
        tv_set_top(h, v, &wi, t);
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: {
        SetFocus(h);
        UINT fl;
        ti *t = tv_hit(v, &wi, (short)(lp & 0xFFFF), (short)(lp >> 16), &fl);
        NMHDR nm;
        if (msg == WM_RBUTTONDOWN) { cc_notify(h, NM_RCLICK, &nm); return 0; }
        if (!t) return 0;
        if (fl == TVHT_ONITEMBUTTON) { tv_expand(h, v, &wi, t, TVE_TOGGLE); return 0; }
        if (fl == TVHT_ONITEMSTATEICON) { if (!cc_notify(h, NM_CLICK, &nm) && (wi.style & TVS_CHECKBOXES)) tv_toggle(h, t); return 0; }
        if (msg == WM_LBUTTONDBLCLK) {
            if (!cc_notify(h, NM_DBLCLK, &nm) && tv_has_children(t)) tv_expand(h, v, &wi, t, TVE_TOGGLE);
            return 0;
        }
        tv_select(h, v, &wi, t, TVC_BYMOUSE);
        cc_notify(h, NM_CLICK, &nm);
        return 0;
    }
    case WM_MOUSEMOVE: {
        UINT fl;
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        ti *t = x >= 0 && y >= 0 && x < wi.client_cx && y < wi.client_cy ? tv_hit(v, &wi, x, y, &fl) : NULL;
        if (t != v->hot) { v->hot = t; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE: if (v->hot) { v->hot = NULL; InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_KEYDOWN: {
        struct { NMHDR hdr; u16 vk; UINT flags; } kd;
        memset(&kd, 0, sizeof kd);
        kd.vk = (u16)wp;
        cc_notify(h, TVN_KEYDOWN, &kd.hdr);
        ti *s = v->sel ? v->sel : tv_first(v);
        if (!s) return 0;
        int idx = tv_index(v, s), vis = tv_vis(v, &wi);
        ti *n = NULL;
        switch (wp) {
        case 0x20: if ((wi.style & TVS_CHECKBOXES) && (s->state & 0xF000)) tv_toggle(h, s); return 0;
        case VK_UP: n = idx > 0 ? tv_at(v, idx - 1) : NULL; break;
        case VK_DOWN: n = tv_next_vis(s); break;
        case VK_PRIOR: n = tv_at(v, idx - vis + 1 > 0 ? idx - vis + 1 : 0); break;
        case VK_NEXT: { int c = tv_count_vis(v); n = tv_at(v, idx + vis - 1 < c ? idx + vis - 1 : c - 1); break; }
        case VK_HOME: n = tv_first(v); break;
        case VK_END: n = tv_at(v, tv_count_vis(v) - 1); break;
        case VK_RIGHT: if (tv_has_children(s) && !(s->state & TVIS_EXPANDED)) tv_expand(h, v, &wi, s, TVE_EXPAND); else n = s->child; break;
        case VK_LEFT: if (s->state & TVIS_EXPANDED) tv_expand(h, v, &wi, s, TVE_COLLAPSE); else if (s->parent && s->parent != &v->root) n = s->parent; break;
        case VK_RETURN: { NMHDR nm; cc_notify(h, NM_RETURN, &nm); break; }
        case 0x6B: tv_expand(h, v, &wi, s, TVE_EXPAND); break;      /* numpad + */
        case 0x6D: tv_expand(h, v, &wi, s, TVE_COLLAPSE); break;    /* numpad - */
        }
        if (n) tv_select(h, v, &wi, n, TVC_BYKEYBOARD);
        return 0;
    }
    case TVM_INSERTITEMA: ansi = 1; /* fall through */
    case TVM_INSERTITEMW: return lp ? (LRESULT)tv_insert(h, v, &wi, (const TVINSERT_ *)lp, ansi) : 0;
    case TVM_DELETEITEM: {
        ti *t = (ti *)lp;
        if (!t || t == TVI_ROOT) { tv_delete(h, v, &wi, &v->root); return TRUE; }
        if (!ti_ok(t)) return FALSE;
        tv_delete(h, v, &wi, t);
        return TRUE;
    }
    case TVM_EXPAND: return tv_expand(h, v, &wi, (ti *)lp, (UINT)wp);
    case TVM_GETCOUNT: return v->count;
    case TVM_GETINDENT: return v->indent;
    case TVM_SETINDENT: v->indent = (int)wp < 8 ? 8 : (int)wp; cc_inval(h); return 0;
    case TVM_GETIMAGELIST: return (LRESULT)(wp == TVSIL_STATE ? v->il_state : v->il);
    case TVM_SETIMAGELIST: {
        HIMAGELIST o;
        if (wp == TVSIL_STATE) { o = v->il_state; v->il_state = (HIMAGELIST)lp; }
        else { o = v->il; v->il = (HIMAGELIST)lp; int ih = 16; if (v->il) ImageList_GetIconSize(v->il, NULL, &ih); int r = cc_font_h(h) + 10; v->rowh = ih + 8 > r ? ih + 8 : r; }
        cc_inval(h);
        return (LRESULT)o;
    }
    case TVM_GETNEXTITEM: {
        ti *t = (ti *)lp;
        switch (wp) {
        case TVGN_ROOT: return (LRESULT)v->root.child;
        case TVGN_CARET: return (LRESULT)v->sel;
        case TVGN_FIRSTVISIBLE: return (LRESULT)tv_at(v, v->top);
        case TVGN_LASTVISIBLE: return (LRESULT)tv_at(v, tv_count_vis(v) - 1);
        case TVGN_DROPHILITE: return 0;
        }
        if (!ti_ok(t)) return 0;
        switch (wp) {
        case TVGN_NEXT: return (LRESULT)t->next;
        case TVGN_PREVIOUS: return (LRESULT)t->prev;
        case TVGN_PARENT: return t->parent == &v->root ? 0 : (LRESULT)t->parent;
        case TVGN_CHILD: return (LRESULT)t->child;
        case TVGN_NEXTVISIBLE: return (LRESULT)tv_next_vis(t);
        case TVGN_PREVIOUSVISIBLE: { int i = tv_index(v, t); return i > 0 ? (LRESULT)tv_at(v, i - 1) : 0; }
        }
        return 0;
    }
    case TVM_SELECTITEM: {
        ti *t = (ti *)lp;
        if (t && !ti_ok(t)) return FALSE;
        if (wp == TVGN_CARET) return tv_select(h, v, &wi, t, TVC_UNKNOWN);
        if (wp == TVGN_FIRSTVISIBLE && t) { int i = tv_index(v, t); if (i >= 0) tv_set_top(h, v, &wi, i); return TRUE; }
        return TRUE;
    }
    case TVM_GETITEMA: ansi = 1; /* fall through */
    case TVM_GETITEMW: {
        TVITEM_ *it = (TVITEM_ *)lp;
        if (!it || !ti_ok(it->hItem)) return FALSE;
        ti *t = it->hItem;
        if (it->mask & TVIF_TEXT) { wchar b[260]; cc_wstr_to(tv_text(h, t, b, 260), ansi, it->pszText, it->cchTextMax); }
        if (it->mask & TVIF_IMAGE) it->iImage = t->image;
        if (it->mask & TVIF_SELECTEDIMAGE) it->iSelectedImage = t->simage;
        if (it->mask & TVIF_PARAM) it->lParam = t->lp;
        if (it->mask & TVIF_STATE) it->state = t->state & it->stateMask;
        if (it->mask & TVIF_CHILDREN) it->cChildren = tv_has_children(t);
        return TRUE;
    }
    case TVM_SETITEMA: ansi = 1; /* fall through */
    case TVM_SETITEMW: {
        const TVITEM_ *it = (const TVITEM_ *)lp;
        if (!it || !ti_ok(it->hItem)) return FALSE;
        ti *t = it->hItem;
        if (it->mask & TVIF_TEXT) {
            if (t->text != LPSTR_TEXTCALLBACKW) proc_free(t->text);
            t->text = it->pszText == (void *)LPSTR_TEXTCALLBACKW ? LPSTR_TEXTCALLBACKW : it->pszText ? (ansi ? a2w_dup((const char *)it->pszText) : cc_wdup((const wchar *)it->pszText)) : NULL;
        }
        if (it->mask & TVIF_IMAGE) t->image = it->iImage;
        if (it->mask & TVIF_SELECTEDIMAGE) t->simage = it->iSelectedImage;
        if (it->mask & TVIF_PARAM) t->lp = it->lParam;
        if (it->mask & TVIF_CHILDREN) t->children = it->cChildren;
        if (it->mask & TVIF_STATE) {
            UINT m = it->stateMask & ~(UINT)TVIS_SELECTED;
            t->state = (t->state & ~m) | (it->state & m);
            if ((it->stateMask & TVIS_SELECTED) && (it->state & TVIS_SELECTED)) tv_select(h, v, &wi, t, TVC_UNKNOWN);
        }
        tv_set_top(h, v, &wi, v->top);
        cc_inval(h);
        return TRUE;
    }
    case TVM_GETITEMSTATE: return ti_ok((ti *)wp) ? (LRESULT)(((ti *)wp)->state & (UINT)lp) : 0;
    case TVM_GETITEMRECT: {
        RECT *r = (RECT *)lp;
        if (!r) return FALSE;
        ti *t = *(ti **)lp;
        if (!ti_ok(t)) return FALSE;
        int i = tv_index(v, t);
        if (i < 0) return FALSE;
        int root_btn = (wi.style & TVS_LINESATROOT) && (wi.style & (TVS_HASBUTTONS | TVS_HASLINES));
        r->top = (i - v->top) * v->rowh; r->bottom = r->top + v->rowh;
        if (wp) {
            HDC dc = GetDC(h);
            wchar b[260];
            const wchar *txt = tv_text(h, t, b, 260);
            r->left = 6 + (tv_depth(t) + root_btn) * v->indent + tv_state_w(v, &wi, t) + (v->il ? 22 : 0);
            r->right = r->left + cc_text_w(dc, txt, wlen(txt));
            ReleaseDC(h, dc);
        } else { r->left = 0; r->right = wi.client_cx; }
        return TRUE;
    }
    case TVM_HITTEST: {
        TVHITTEST_ *ht = (TVHITTEST_ *)lp;
        if (!ht) return 0;
        ht->hItem = tv_hit(v, &wi, ht->pt.x, ht->pt.y, &ht->flags);
        return (LRESULT)ht->hItem;
    }
    case TVM_ENSUREVISIBLE: if (ti_ok((ti *)lp)) { tv_ensure(h, v, &wi, (ti *)lp); cc_inval(h); } return TRUE;
    case TVM_GETVISIBLECOUNT: return tv_vis(v, &wi);
    case TVM_SORTCHILDREN: {
        ti *p = (!lp || (ti *)lp == TVI_ROOT) ? &v->root : (ti *)lp;
        if (p != &v->root && !ti_ok(p)) return FALSE;
        ti *sorted = NULL;                                           /* insertion sort of the sibling list */
        while (p->child) {
            ti *c = p->child;
            p->child = c->next;
            const wchar *ct = c->text && c->text != LPSTR_TEXTCALLBACKW ? c->text : (const wchar *)L"";
            ti **pp = &sorted;
            while (*pp && wicmp((*pp)->text && (*pp)->text != LPSTR_TEXTCALLBACKW ? (*pp)->text : (const wchar *)L"", ct) <= 0) pp = &(*pp)->next;
            c->next = *pp;
            *pp = c;
        }
        p->child = sorted;
        ti *prev = NULL;
        for (ti *c = sorted; c; c = c->next) { c->prev = prev; prev = c; }
        cc_inval(h);
        return TRUE;
    }
    case TVM_SETITEMHEIGHT: { int o = v->rowh; if ((int)wp > 0) v->rowh = (int)wp; cc_inval(h); return o; }
    case TVM_GETITEMHEIGHT: return v->rowh;
    case TVM_SETBKCOLOR: { COLORREF o = v->bk; v->bk = (COLORREF)lp; cc_inval(h); return o; }
    case TVM_GETBKCOLOR: return v->bk;
    case TVM_SETTEXTCOLOR: { COLORREF o = v->text; v->text = (COLORREF)lp; cc_inval(h); return o; }
    case TVM_GETTEXTCOLOR: return v->text;
    case TVM_GETEDITCONTROL: case TVM_GETTOOLTIPS: case TVM_SETTOOLTIPS: case TVM_SETINSERTMARK: case TVM_SETLINECOLOR:
    case TVM_SETEXTENDEDSTYLE: case TVM_GETEXTENDEDSTYLE: case TVM_SETSCROLLTIME: return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

PAINTABLE(TreeViewProc)
void cc_treeview_register(void) { cc_register((const wchar *)L"SysTreeView32", TreeViewProc_, CS_DBLCLKS, 32512); }
