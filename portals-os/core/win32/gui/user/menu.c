/*
 * menu.c - menus (user32): menu objects, menu bars, popup menus,
 * TrackPopupMenu, menu resources (LoadMenu, MENU and MENUEX templates) and
 * keyboard accelerators (LoadAccelerators, TranslateAccelerator).
 *
 * A menu is an object of this process (HMENU points to it). The menu bar of
 * a window is drawn by the window manager under the caption (NR_MenuBar:
 * we hand it the item texts); a click on it comes back as
 * WM_NCLBUTTONDOWN(HTMENU), and DefWindowProc calls menu_nc_click(). Popup
 * menus are top-level windows of class "#32768" drawn here. While a menu is
 * open we run a small loop of our own (like Windows' menu loop): the owner
 * window has the mouse capture, so every click arrives here; moving over an
 * item highlights it, moving over a submenu opens it, a click on a command
 * ends the loop and posts WM_COMMAND (or returns the id with TPM_RETURNCMD),
 * a click elsewhere or Esc closes the menus. Up/Down/Left/Right/Enter work
 * too. WM_INITMENU and WM_INITMENUPOPUP are sent first, so programs can
 * check/enable items. Not yet: Alt/F10 keyboard access to the menu bar,
 * owner-drawn and bitmap items (drawn as empty), the system menu.
 *
 * "[gui] menu item <text> at X,Y" lines in the kernel log give the screen
 * position of each item of an open popup (tests/gui/gui-test.py uses them).
 */
#include "u.h"

#define MF_BYPOSITION 0x400
#define MF_POPUP 0x10
#define MF_SEPARATOR 0x800
#define MF_GRAYED 1
#define MF_DISABLED 2
#define MF_CHECKED 8
#define MF_BITMAP 4
#define MF_OWNERDRAW 0x100
#define MF_DEFAULT 0x1000
#define MF_HILITE 0x80
#define MF_END 0x80
#define MFT_RADIOCHECK 0x200
#define TPM_RIGHTBUTTON 2
#define TPM_CENTERALIGN 4
#define TPM_RIGHTALIGN 8
#define TPM_VCENTERALIGN 0x10
#define TPM_BOTTOMALIGN 0x20
#define TPM_NONOTIFY 0x80
#define TPM_RETURNCMD 0x100
#define ITEM_H 28
#define SEP_H 9

typedef struct mitem {
    UINT type, state;                 /* MFT_* bits (separator, radio...), MFS_* bits (grayed, checked, default) */
    UINT_PTR id;
    struct umenu *sub;
    wchar *text;
    ULONG_PTR data;
    HBITMAP bmp, chk, unchk;          /* hbmpItem, hbmpChecked, hbmpUnchecked */
    int mw, mh;                       /* MF_OWNERDRAW, HBMMENU_CALLBACK: what WM_MEASUREITEM said */
} mitem;
typedef struct umenu {
    u32 magic;
    int popup;
    mitem *it;
    int n, cap;
    HWND bar_of;                      /* the window whose menu bar it is */
    ULONG_PTR menu_data;
    UINT style;                       /* MNS_* */
    struct umenu *next;
} umenu;
#define MENU_MAGIC 0x554E454Du        /* "MENU" */
static umenu *menus;
static ulock_t menu_lock;

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }

static umenu *M(HMENU h)
{
    if (!h) return NULL;
    ulock(&menu_lock);
    umenu *m = menus;
    while (m && m != (umenu *)h) m = m->next;
    uunlock(&menu_lock);
    if (!m) set_err(1401);                                        /* ERROR_INVALID_MENU_HANDLE */
    return m;
}

static umenu *menu_new(int popup)
{
    umenu *m = proc_alloc(sizeof *m);
    if (!m) return NULL;
    memset(m, 0, sizeof *m);
    m->magic = MENU_MAGIC;
    m->popup = popup;
    ulock(&menu_lock);
    m->next = menus; menus = m;
    uunlock(&menu_lock);
    return m;
}
static HMENU WINAPI CreateMenu(void) { return (HMENU)menu_new(0); }
static HMENU WINAPI CreatePopupMenu(void) { return (HMENU)menu_new(1); }

static BOOL WINAPI DestroyMenu(HMENU h)
{
    umenu *m = M(h);
    if (!m) return FALSE;
    for (int i = 0; i < m->n; i++) { if (m->it[i].sub) DestroyMenu((HMENU)m->it[i].sub); proc_free(m->it[i].text); }
    if (m->it) proc_free(m->it);
    ulock(&menu_lock);
    for (umenu **pp = &menus; *pp; pp = &(*pp)->next) if (*pp == m) { *pp = m->next; break; }
    uunlock(&menu_lock);
    m->magic = 0;
    proc_free(m);
    return TRUE;
}
static BOOL WINAPI IsMenu(HMENU h) { return M(h) != NULL; }

static wchar *wdup_(const wchar *s)
{
    if (!s) return NULL;
    int n = wlen(s);
    wchar *d = proc_alloc((size_t)n * 2 + 2);
    if (d) wcpy(d, s, n + 1);
    return d;
}

/* the item named by command id (searching submenus) or by position */
static mitem *find(umenu *m, UINT item, UINT flags, umenu **owner, int *pos)
{
    if (!m) return NULL;
    if (flags & MF_BYPOSITION) {
        if (item >= (UINT)m->n) return NULL;
        if (owner) *owner = m;
        if (pos) *pos = (int)item;
        return &m->it[item];
    }
    for (int i = 0; i < m->n; i++) {
        if (!m->it[i].sub && m->it[i].id == item && !(m->it[i].type & MF_SEPARATOR)) { if (owner) *owner = m; if (pos) *pos = i; return &m->it[i]; }
        if (m->it[i].sub) {
            mitem *r = find(m->it[i].sub, item, flags, owner, pos);
            if (r) return r;
        }
    }
    for (int i = 0; i < m->n; i++)                                 /* a popup item by its handle-as-id */
        if (m->it[i].sub && (UINT)(ULONG_PTR)m->it[i].sub == item) { if (owner) *owner = m; if (pos) *pos = i; return &m->it[i]; }
    return NULL;
}

static void menubar_refresh(umenu *m);

/* the MF_* flags of the classic functions -> an item */
static void set_from_flags(mitem *it, UINT flags, UINT_PTR id, const wchar *s)
{
    proc_free(it->text);
    it->text = NULL;
    it->type = flags & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW | MFT_RADIOCHECK | 0x20 | 0x40 | 0x4000);
    it->state = flags & (MF_GRAYED | MF_DISABLED | MF_CHECKED | MF_DEFAULT | MF_HILITE);
    it->sub = (flags & MF_POPUP) ? (umenu *)id : NULL;
    it->id = (flags & MF_POPUP) ? 0 : id;
    if (flags & MF_OWNERDRAW) it->data = (ULONG_PTR)s;
    else if (flags & MF_BITMAP) it->bmp = (HBITMAP)s;
    else if (!(flags & (MF_SEPARATOR | MF_BITMAP)) && s) it->text = wdup_(s);
}

static mitem *insert_at(umenu *m, int pos)
{
    if (m->n == m->cap) {
        int nc = m->cap ? m->cap * 2 : 8;
        mitem *a = proc_alloc((size_t)nc * sizeof *a);
        if (!a) return NULL;
        if (m->n) memcpy(a, m->it, (size_t)m->n * sizeof *a);
        if (m->it) proc_free(m->it);
        m->it = a; m->cap = nc;
    }
    if (pos < 0 || pos > m->n) pos = m->n;
    memmove(m->it + pos + 1, m->it + pos, (size_t)(m->n - pos) * sizeof *m->it);
    memset(&m->it[pos], 0, sizeof m->it[pos]);
    m->n++;
    return &m->it[pos];
}

static BOOL WINAPI InsertMenuW(HMENU h, UINT pos, UINT flags, UINT_PTR id, const wchar *s)
{
    umenu *m = M(h);
    if (!m) return FALSE;
    int at = m->n;
    if (pos != (UINT)-1) {
        if (flags & MF_BYPOSITION) at = (int)pos;
        else { umenu *o; int p; if (find(m, pos, 0, &o, &p) && o == m) at = p; }
    }
    mitem *it = insert_at(m, at);
    if (!it) return FALSE;
    set_from_flags(it, flags, id, s);
    menubar_refresh(m);
    return TRUE;
}
static BOOL WINAPI AppendMenuW(HMENU h, UINT flags, UINT_PTR id, const wchar *s) { return InsertMenuW(h, (UINT)-1, flags | MF_BYPOSITION, id, s); }
static int string_flags(UINT f) { return !(f & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW)); }
static BOOL WINAPI AppendMenuA(HMENU h, UINT flags, UINT_PTR id, const char *s)
{
    wchar *w = string_flags(flags) && s ? a2w_dup(s) : NULL;
    BOOL r = AppendMenuW(h, flags, id, w ? w : (const wchar *)s);
    if (w) proc_free(w);
    return r;
}
static BOOL WINAPI InsertMenuA(HMENU h, UINT pos, UINT flags, UINT_PTR id, const char *s)
{
    wchar *w = string_flags(flags) && s ? a2w_dup(s) : NULL;
    BOOL r = InsertMenuW(h, pos, flags, id, w ? w : (const wchar *)s);
    if (w) proc_free(w);
    return r;
}
static BOOL WINAPI ModifyMenuW(HMENU h, UINT pos, UINT flags, UINT_PTR id, const wchar *s)
{
    umenu *m = M(h), *o = NULL;
    mitem *it = find(m, pos, flags, &o, NULL);
    if (!it) return FALSE;
    set_from_flags(it, flags, id, s);
    menubar_refresh(o);
    return TRUE;
}
static BOOL WINAPI ModifyMenuA(HMENU h, UINT pos, UINT flags, UINT_PTR id, const char *s)
{
    wchar *w = string_flags(flags) && s ? a2w_dup(s) : NULL;
    BOOL r = ModifyMenuW(h, pos, flags, id, w ? w : (const wchar *)s);
    if (w) proc_free(w);
    return r;
}
static BOOL remove_item(HMENU h, UINT pos, UINT flags, int destroy)
{
    umenu *m = M(h), *o = NULL;
    int p;
    mitem *it = find(m, pos, flags, &o, &p);
    if (!it) return FALSE;
    if (destroy && it->sub) DestroyMenu((HMENU)it->sub);
    proc_free(it->text);
    memmove(o->it + p, o->it + p + 1, (size_t)(o->n - p - 1) * sizeof *it);
    o->n--;
    menubar_refresh(o);
    return TRUE;
}
static BOOL WINAPI RemoveMenu(HMENU h, UINT pos, UINT flags) { return remove_item(h, pos, flags, 0); }
static BOOL WINAPI DeleteMenu(HMENU h, UINT pos, UINT flags) { return remove_item(h, pos, flags, 1); }
static int WINAPI GetMenuItemCount(HMENU h) { umenu *m = M(h); return m ? m->n : -1; }
static UINT WINAPI GetMenuItemID(HMENU h, int pos)
{
    umenu *m = M(h);
    if (!m || pos < 0 || pos >= m->n || m->it[pos].sub) return (UINT)-1;
    return (UINT)m->it[pos].id;
}
static HMENU WINAPI GetSubMenu(HMENU h, int pos)
{
    umenu *m = M(h);
    return (m && pos >= 0 && pos < m->n) ? (HMENU)m->it[pos].sub : NULL;
}
static int WINAPI GetMenuStringW(HMENU h, UINT item, wchar *buf, int max, UINT flags)
{
    mitem *it = find(M(h), item, flags, NULL, NULL);
    if (!it) return 0;
    int n = wlen(it->text);
    if (!buf || max <= 0) return n;
    wcpy(buf, it->text ? it->text : (const wchar *)L"", max);
    return wlen(buf);
}
static int WINAPI GetMenuStringA(HMENU h, UINT item, char *buf, int max, UINT flags)
{
    mitem *it = find(M(h), item, flags, NULL, NULL);
    if (!it) return 0;
    char tmp[512];
    w2a(it->text ? it->text : (const wchar *)L"", tmp, sizeof tmp);
    if (!buf || max <= 0) return (int)strlen(tmp);
    size_t n = strlen(tmp);
    if (n >= (size_t)max) n = (size_t)max - 1;
    memcpy(buf, tmp, n); buf[n] = 0;
    return (int)n;
}
static UINT WINAPI GetMenuState(HMENU h, UINT item, UINT flags)
{
    mitem *it = find(M(h), item, flags, NULL, NULL);
    if (!it) return (UINT)-1;
    UINT r = it->state | it->type;
    if (it->sub) r |= MF_POPUP | ((UINT)it->sub->n << 8);
    return r;
}
static DWORD WINAPI CheckMenuItem(HMENU h, UINT item, UINT flags)
{
    mitem *it = find(M(h), item, flags, NULL, NULL);
    if (!it) return (DWORD)-1;
    DWORD old = it->state & MF_CHECKED;
    it->state = (it->state & ~(UINT)MF_CHECKED) | (flags & MF_CHECKED);
    return old;
}
static BOOL WINAPI EnableMenuItem(HMENU h, UINT item, UINT flags)
{
    umenu *o = NULL;
    mitem *it = find(M(h), item, flags, &o, NULL);
    if (!it) return -1;
    UINT old = it->state & (MF_GRAYED | MF_DISABLED);
    it->state = (it->state & ~(UINT)(MF_GRAYED | MF_DISABLED)) | (flags & (MF_GRAYED | MF_DISABLED));
    return (BOOL)old;
}
static BOOL WINAPI CheckMenuRadioItem(HMENU h, UINT first, UINT last, UINT check, UINT flags)
{
    umenu *m = M(h), *o = NULL;
    int pf, pl;
    if (!find(m, first, flags, &o, &pf) || !find(o, last, flags, NULL, &pl)) return FALSE;
    for (int i = pf; i <= pl && i < o->n; i++) {
        int on = (flags & MF_BYPOSITION) ? (UINT)i == check : o->it[i].id == check;
        if (on) { o->it[i].state |= MF_CHECKED; o->it[i].type |= MFT_RADIOCHECK; }
        else o->it[i].state &= ~(UINT)MF_CHECKED;
    }
    return TRUE;
}
static BOOL WINAPI SetMenuDefaultItem(HMENU h, UINT item, UINT bypos)
{
    umenu *m = M(h);
    if (!m) return FALSE;
    for (int i = 0; i < m->n; i++) m->it[i].state &= ~(UINT)MF_DEFAULT;
    if (item == (UINT)-1) return TRUE;
    mitem *it = find(m, item, bypos ? MF_BYPOSITION : 0, NULL, NULL);
    if (!it) return FALSE;
    it->state |= MF_DEFAULT;
    return TRUE;
}
static UINT WINAPI GetMenuDefaultItem(HMENU h, UINT bypos, UINT flags)
{
    (void)flags;
    umenu *m = M(h);
    for (int i = 0; m && i < m->n; i++) if (m->it[i].state & MF_DEFAULT) return bypos ? (UINT)i : (UINT)m->it[i].id;
    return (UINT)-1;
}
static BOOL WINAPI HiliteMenuItem(HWND w, HMENU h, UINT item, UINT flags)
{
    (void)w;
    mitem *it = find(M(h), item, flags, NULL, NULL);
    if (!it) return FALSE;
    it->state = (it->state & ~(UINT)MF_HILITE) | (flags & MF_HILITE);
    return TRUE;
}

/* MENUITEMINFO (x64 layout) */
typedef struct { UINT cbSize, fMask, fType, fState, wID; HMENU hSubMenu; HBITMAP hbmpChecked, hbmpUnchecked; ULONG_PTR dwItemData;
                 void *dwTypeData; UINT cch; HBITMAP hbmpItem; } MII;
#define MIIM_STATE 1
#define MIIM_ID 2
#define MIIM_SUBMENU 4
#define MIIM_TYPE 0x10
#define MIIM_DATA 0x20
#define MIIM_STRING 0x40
#define MIIM_FTYPE 0x100
static void apply_mii(mitem *it, const MII *mi, int ansi)
{
    if (mi->fMask & (MIIM_TYPE | MIIM_FTYPE)) it->type = mi->fType & ~0u;
    if (mi->fMask & MIIM_STATE) it->state = mi->fState;
    if (mi->fMask & MIIM_ID) it->id = mi->wID;
    if (mi->fMask & MIIM_SUBMENU) it->sub = M(mi->hSubMenu);
    if (mi->fMask & MIIM_DATA) it->data = mi->dwItemData;
    if (mi->fMask & 8) { it->chk = mi->hbmpChecked; it->unchk = mi->hbmpUnchecked; }                 /* MIIM_CHECKMARKS */
    if (mi->fMask & 0x80 && mi->cbSize >= sizeof *mi) it->bmp = mi->hbmpItem;                        /* MIIM_BITMAP */
    if (mi->fMask & MIIM_TYPE && mi->fType & MF_BITMAP) it->bmp = (HBITMAP)mi->dwTypeData;
    if ((mi->fMask & MIIM_STRING) || ((mi->fMask & MIIM_TYPE) && !(mi->fType & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW)))) {
        proc_free(it->text);
        it->text = !mi->dwTypeData ? NULL : ansi ? a2w_dup((const char *)mi->dwTypeData) : wdup_((const wchar *)mi->dwTypeData);
    }
}
static BOOL ins_item(HMENU h, UINT item, BOOL bypos, const MII *mi, int ansi)
{
    umenu *m = M(h);
    if (!m || !mi) return FALSE;
    int at = m->n;
    if (bypos) { if (item < (UINT)m->n) at = (int)item; }
    else { umenu *o; int p; if (find(m, item, 0, &o, &p) && o == m) at = p; }
    mitem *it = insert_at(m, at);
    if (!it) return FALSE;
    apply_mii(it, mi, ansi);
    menubar_refresh(m);
    return TRUE;
}
static BOOL WINAPI InsertMenuItemW(HMENU h, UINT item, BOOL bypos, const MII *mi) { return ins_item(h, item, bypos, mi, 0); }
static BOOL WINAPI InsertMenuItemA(HMENU h, UINT item, BOOL bypos, const MII *mi) { return ins_item(h, item, bypos, mi, 1); }
static BOOL set_info(HMENU h, UINT item, BOOL bypos, const MII *mi, int ansi)
{
    umenu *o = NULL;
    mitem *it = find(M(h), item, bypos ? MF_BYPOSITION : 0, &o, NULL);
    if (!it || !mi) return FALSE;
    apply_mii(it, mi, ansi);
    menubar_refresh(o);
    return TRUE;
}
static BOOL WINAPI SetMenuItemInfoW(HMENU h, UINT item, BOOL bypos, const MII *mi) { return set_info(h, item, bypos, mi, 0); }
static BOOL WINAPI SetMenuItemInfoA(HMENU h, UINT item, BOOL bypos, const MII *mi) { return set_info(h, item, bypos, mi, 1); }
static BOOL get_info(HMENU h, UINT item, BOOL bypos, MII *mi, int ansi)
{
    mitem *it = find(M(h), item, bypos ? MF_BYPOSITION : 0, NULL, NULL);
    if (!it || !mi) return FALSE;
    if (mi->fMask & (MIIM_TYPE | MIIM_FTYPE)) mi->fType = it->type;
    if (mi->fMask & MIIM_STATE) mi->fState = it->state;
    if (mi->fMask & MIIM_ID) mi->wID = (UINT)it->id;
    if (mi->fMask & MIIM_SUBMENU) mi->hSubMenu = (HMENU)it->sub;
    if (mi->fMask & MIIM_DATA) mi->dwItemData = it->data;
    if (mi->fMask & 8) { mi->hbmpChecked = it->chk; mi->hbmpUnchecked = it->unchk; }
    if (mi->fMask & 0x80 && mi->cbSize >= sizeof *mi) mi->hbmpItem = it->bmp;
    if (mi->fMask & (MIIM_STRING | MIIM_TYPE)) {
        const wchar *t = it->text ? it->text : (const wchar *)L"";
        if (ansi) {
            char tmp[512];
            w2a(t, tmp, sizeof tmp);
            UINT n = (UINT)strlen(tmp);
            if (mi->dwTypeData && mi->cch) { UINT k = n < mi->cch - 1 ? n : mi->cch - 1; memcpy(mi->dwTypeData, tmp, k); ((char *)mi->dwTypeData)[k] = 0; }
            mi->cch = n;
        } else {
            UINT n = (UINT)wlen(t);
            if (mi->dwTypeData && mi->cch) wcpy(mi->dwTypeData, t, (int)mi->cch);
            mi->cch = n;
        }
    }
    return TRUE;
}
static BOOL WINAPI GetMenuItemInfoW(HMENU h, UINT item, BOOL bypos, MII *mi) { return get_info(h, item, bypos, mi, 0); }
static BOOL WINAPI GetMenuItemInfoA(HMENU h, UINT item, BOOL bypos, MII *mi) { return get_info(h, item, bypos, mi, 1); }
typedef struct { DWORD size, mask, style; UINT maxh; HBRUSH back; DWORD help; ULONG_PTR data; } MENUINFO_;
static BOOL WINAPI SetMenuInfo(HMENU h, const MENUINFO_ *mi)
{
    umenu *m = M(h);
    if (!m || !mi || mi->size < sizeof *mi) { set_err(87); return FALSE; }
    if (mi->mask & 8) m->menu_data = mi->data;
    if (mi->mask & 0x10) m->style = mi->style;
    if (mi->mask & 0x80000000u) for (int i = 0; i < m->n; i++) if (m->it[i].sub) SetMenuInfo((HMENU)m->it[i].sub, mi);
    return TRUE;
}
static BOOL WINAPI GetMenuInfo(HMENU h, MENUINFO_ *mi)
{
    const umenu *m = M(h);
    if (!m || !mi || mi->size < sizeof *mi) { set_err(87); return FALSE; }
    if (mi->mask & 1) mi->maxh = 0;
    if (mi->mask & 2) mi->back = NULL;
    if (mi->mask & 4) mi->help = 0;
    if (mi->mask & 8) mi->data = m->menu_data;
    if (mi->mask & 0x10) mi->style = m->style;
    return TRUE;
}
static BOOL WINAPI SetMenuItemBitmaps_(HMENU h, UINT item, UINT flags, HBITMAP un, HBITMAP ch)
{
    mitem *it = find(M(h), item, flags & MF_BYPOSITION, NULL, NULL);
    if (!it) return FALSE;
    it->chk = ch; it->unchk = un;
    return TRUE;
}
static LONG WINAPI GetMenuCheckMarkDimensions(void) { return (16 << 16) | 16; }

/* ---- menu resources ------------------------------------------------------------------- */
static const u8 *load_items(umenu *m, const u8 *p, const u8 *end, int depth)
{
    for (int guard = 0; p + 4 <= end && guard < 1024; guard++) {
        u16 flags = *(const u16 *)p; p += 2;
        u16 id = 0;
        if (!(flags & MF_POPUP)) { id = *(const u16 *)p; p += 2; }
        const wchar *text = (const wchar *)p;
        while (p + 2 <= end && *(const u16 *)p) p += 2;
        p += 2;
        mitem *it = insert_at(m, m->n);
        if (!it) return end;
        UINT f = flags & ~(UINT)(MF_END | MF_POPUP);
        if (!(flags & MF_POPUP) && !id && !text[0] && !(flags & ~(UINT)MF_END)) f |= MF_SEPARATOR;   /* MENUITEM SEPARATOR */
        if (flags & MF_POPUP) {
            umenu *s = menu_new(1);
            if (s && depth < 8) p = load_items(s, p, end, depth + 1);
            set_from_flags(it, f | MF_POPUP, (UINT_PTR)s, text);
        } else set_from_flags(it, f, id, text);
        if (flags & MF_END) break;
    }
    return p;
}
static const u8 *load_items_ex(umenu *m, const u8 *p, const u8 *end, int depth)
{
    for (int guard = 0; p + 14 <= end && guard < 1024; guard++) {
        u32 type = *(const u32 *)p, state = *(const u32 *)(p + 4), id = *(const u32 *)(p + 8);
        u16 fl = *(const u16 *)(p + 12);
        p += 14;
        const wchar *text = (const wchar *)p;
        while (p + 2 <= end && *(const u16 *)p) p += 2;
        p += 2;
        p = (const u8 *)(((ULONG_PTR)p + 3) & ~3ull);
        mitem *it = insert_at(m, m->n);
        if (!it) return end;
        it->type = type; it->state = state; it->id = id;
        it->text = text[0] ? wdup_(text) : NULL;
        if (fl & 1) {                                               /* a popup: help id, then its items */
            p += 4;
            umenu *s = menu_new(1);
            if (s && depth < 8) p = load_items_ex(s, p, end, depth + 1);
            it->sub = s; it->id = 0;
        }
        if (fl & 0x80) break;
    }
    return p;
}
static HMENU WINAPI LoadMenuIndirectW(const void *tmpl)
{
    const u8 *p = tmpl;
    if (!p) return NULL;
    u16 ver = ((const u16 *)p)[0], off = ((const u16 *)p)[1];
    umenu *m = menu_new(0);
    if (!m) return NULL;
    const u8 *end = p + 65536;
    if (ver == 0) load_items(m, p + 4 + off, end, 0);
    else if (ver == 1) load_items_ex(m, p + 4 + off, end, 0);
    return (HMENU)m;
}
static HMENU WINAPI LoadMenuW(HINSTANCE inst, const wchar *name)
{
    u32 size;
    const void *t = rsrc_find(inst, (const wchar *)4, name, 0, &size);       /* RT_MENU */
    if (!t) { set_err(1814); return NULL; }
    return LoadMenuIndirectW(t);
}
static HMENU WINAPI LoadMenuA(HINSTANCE inst, const char *name)
{
    if (IS_INTRES(name)) return LoadMenuW(inst, (const wchar *)name);
    wchar *w = a2w_dup(name);
    HMENU r = LoadMenuW(inst, w);
    proc_free(w);
    return r;
}

/* ---- menu bars ----------------------------------------------------------------------------- */
#define MAXBARS 64
static struct { HWND h; umenu *m; } bars[MAXBARS];
static umenu *bar_of(HWND h) { for (int i = 0; i < MAXBARS; i++) if (bars[i].h == h && h) return bars[i].m; return NULL; }

/* the item texts for the window manager: '&' prefixes removed, "&&" -> "&" */
static void bar_send(HWND h, umenu *m)
{
    if (!m) { SYS(NtMenuBar, h, MB_SET, 0); return; }
    wchar buf[1024];
    int k = 0;
    for (int i = 0; i < m->n && k < 1000; i++) {
        const wchar *t = m->it[i].text;
        if (m->it[i].type & MF_SEPARATOR) continue;
        if (!t || !t[0]) t = (const wchar *)L" ";
        for (int j = 0; t[j] && t[j] != '\t' && k < 1000; j++) {
            if (t[j] == '&') { if (t[j + 1] == '&') buf[k++] = '&', j++; continue; }
            buf[k++] = t[j];
        }
        buf[k++] = 0;
    }
    buf[k++] = 0; buf[k] = 0;
    SYS(NtMenuBar, h, MB_SET, k > 1 ? buf : NULL);
}
static void menubar_refresh(umenu *m) { if (m && m->bar_of) bar_send(m->bar_of, m); }

static BOOL WINAPI SetMenu(HWND h, HMENU hm)
{
    umenu *m = hm ? M(hm) : NULL;
    if (hm && !m) return FALSE;
    int slot = -1;
    for (int i = 0; i < MAXBARS; i++) if (bars[i].h == h) { slot = i; break; }
    if (slot < 0) for (int i = 0; i < MAXBARS; i++) if (!bars[i].h) { slot = i; break; }
    if (slot < 0) return FALSE;
    if (bars[slot].m && bars[slot].m != m) bars[slot].m->bar_of = NULL;
    bars[slot].h = m ? h : NULL;
    bars[slot].m = m;
    if (m) m->bar_of = h;
    bar_send(h, m);
    deliver_sent();
    return TRUE;
}
static HMENU WINAPI GetMenu(HWND h) { return (HMENU)bar_of(h); }
static BOOL WINAPI DrawMenuBar(HWND h) { bar_send(h, bar_of(h)); return TRUE; }
HMENU menu_bar_handle(HWND h) { return (HMENU)bar_of(h); }
/* The window menu: a copy for the program to change, made the first time it asks (as in Windows). Alt+Space and a right
 * click on the title bar are the window manager's own; what the program changes here is remembered for the program alone. */
#define MAXSYS 64
static struct { HWND h; umenu *m; } sysm[MAXSYS];
static HMENU WINAPI GetSystemMenu(HWND h, BOOL revert)
{
    int slot = -1;
    if (!IsWindow(h) || !(SYS(NtGetLong, h, KA((s64)-16), 4) & WS_SYSMENU)) return NULL;
    for (int i = 0; i < MAXSYS; i++) {
        if (sysm[i].h && sysm[i].h != h && !IsWindow(sysm[i].h)) { DestroyMenu((HMENU)sysm[i].m); sysm[i].h = NULL; }
        if (sysm[i].h == h) { if (!revert) return (HMENU)sysm[i].m; DestroyMenu((HMENU)sysm[i].m); sysm[i].h = NULL; return NULL; }
        if (!sysm[i].h && slot < 0) slot = i;
    }
    if (revert || slot < 0) return NULL;
    static const struct { UINT id; const wchar *t; } it[] = { { SC_RESTORE, (const wchar *)L"&Restore" }, { SC_MOVE, (const wchar *)L"&Move" }, { SC_SIZE, (const wchar *)L"&Size" }, { SC_MINIMIZE, (const wchar *)L"Mi&nimize" },
        { SC_MAXIMIZE, (const wchar *)L"Ma&ximize" }, { 0, NULL }, { SC_CLOSE, (const wchar *)L"&Close\tAlt+F4" } };
    HMENU m = CreatePopupMenu();
    for (unsigned i = 0; m && i < sizeof it / sizeof *it; i++) AppendMenuW(m, it[i].id ? 0 : 0x800, it[i].id, it[i].t);
    if (m) { sysm[slot].h = h; sysm[slot].m = (umenu *)m; }
    return m;
}
static BOOL WINAPI GetMenuItemRect(HWND h, HMENU hm, UINT pos, RECT *r)
{
    if (!r) return FALSE;
    umenu *m = M(hm);
    if (m && m->bar_of == h) return (BOOL)SYS(NtMenuBar, h, MB_ITEMRECT, pos, 0, r);
    return FALSE;
}

/* the class's menu (WNDCLASS lpszMenuName): remembered here, attached by CreateWindowEx */
#define MAXCLS 32
static struct { wchar name[64]; HINSTANCE inst; ULONG_PTR menu; } clsmenu[MAXCLS];
void menu_class_registered(const void *wcx, int unicode)
{
    const WNDCLASSEX_ *wc = wcx;
    if (!wc || !wc->lpszMenuName || IS_INTRES(wc->lpszClassName)) return;
    wchar name[64];
    if (unicode) wcpy(name, wc->lpszClassName, 64); else a2w(wc->lpszClassName, name, 64);
    ULONG_PTR menu = (ULONG_PTR)wc->lpszMenuName;
    if (!IS_INTRES(wc->lpszMenuName)) {
        wchar *s = unicode ? wdup_(wc->lpszMenuName) : a2w_dup(wc->lpszMenuName);
        if (!s) return;
        menu = (ULONG_PTR)s;
    }
    for (int i = 0; i < MAXCLS; i++)
        if (!clsmenu[i].name[0] || !wicmp(clsmenu[i].name, name)) { wcpy(clsmenu[i].name, name, 64); clsmenu[i].inst = wc->hInstance; clsmenu[i].menu = menu; return; }
}
ULONG_PTR menu_class_name(const wchar *cls) { if (cls && !IS_INTRES(cls)) for (int i = 0; i < MAXCLS; i++) if (clsmenu[i].name[0] && !wicmp(clsmenu[i].name, cls)) return clsmenu[i].menu; return 0; }
int menu_has_bar(HWND h) { RECT r; return SYS(NtMenuBar, h, MB_ITEMRECT, 0, 0, &r) != 0; }
void menu_window_created(HWND h, HMENU menu, const wchar *cls)
{
    if (!menu && cls && !IS_INTRES(cls))
        for (int i = 0; i < MAXCLS && clsmenu[i].name[0]; i++)
            if (!wicmp(clsmenu[i].name, cls)) { menu = LoadMenuW(clsmenu[i].inst, (const wchar *)clsmenu[i].menu); break; }
    if (menu && M(menu)) SetMenu(h, menu);
}
void menu_window_destroyed(HWND h)
{
    for (int i = 0; i < MAXBARS; i++)
        if (bars[i].h == h) { umenu *m = bars[i].m; bars[i].h = NULL; bars[i].m = NULL; if (m) { m->bar_of = NULL; DestroyMenu((HMENU)m); } }
}

/* ---- popup windows and the menu loop ---------------------------------------------------- */
typedef struct {
    HWND w;
    umenu *m;
    int hot, x, y, cw, ch;
    int tops[128], tx;                /* tx: where the texts begin */
} plevel;
static struct {
    int active;
    HWND owner;
    plevel lv[8];
    int nlv;
    umenu *bar;                       /* tracking a menu bar */
    int bar_index;
    UINT flags;
    UINT_PTR result;
    int done;
} T;

static void UpdateWindow_(HWND h) { if (SYS(NtInvalidate, 2, h, NULL)) send_msg(h, WM_PAINT, 0, 0); }
static void ClientToScreen_(HWND h, POINT *p) { SYS(NtMapPoints, h, 0, p, 1); }
static int item_h(const mitem *it) { return it->type & MF_OWNERDRAW && it->mh > 0 ? it->mh : (it->type & MF_SEPARATOR) ? SEP_H : it->mh + 4 > ITEM_H ? it->mh + 4 : ITEM_H; }
#define CALLBACK_BMP(it) ((it)->bmp == (HBITMAP)(LONG_PTR)-1)            /* HBMMENU_CALLBACK: the owner draws the picture */
/* WM_MEASUREITEM for what the owner draws; the size of a picture */
static void measure(HWND owner, mitem *it)
{
    it->mw = it->mh = 0;
    if (it->type & MF_OWNERDRAW || CALLBACK_BMP(it)) {
        struct { UINT type, ctl, id, w, h; ULONG_PTR data; } mi = { 1, 0, (UINT)it->id, 0, it->type & MF_SEPARATOR ? SEP_H : 16, it->data };         /* ODT_MENU */
        send_msg(owner, 0x2C, 0, (LPARAM)&mi);
        it->mw = (int)mi.w; it->mh = (int)mi.h;
    } else if ((ULONG_PTR)it->bmp > 32) { BITMAP b; if (GetObjectW(it->bmp, sizeof b, &b)) { it->mw = b.bmWidth; it->mh = b.bmHeight < 0 ? -b.bmHeight : b.bmHeight; } }
}
static void draw_item(HWND owner, HDC dc, const umenu *m, const mitem *it, int hot, RECT r)      /* WM_DRAWITEM */
{
    struct { UINT type, ctl, id, action, state; HWND w; HDC dc; RECT r; ULONG_PTR data; } di = { 1, 0, (UINT)it->id, 1, (hot ? 1u : 0) | (it->state & MF_GRAYED ? 2u : 0) | (it->state & MF_DISABLED ? 4u : 0) | (it->state & MF_CHECKED ? 8u : 0) | (it->state & MF_DEFAULT ? 0x20u : 0), (HWND)m, dc, r, it->data };
    send_msg(owner, 0x2B, 0, (LPARAM)&di);
}
static void draw_bmp(HDC dc, HBITMAP bm, int x, int y, int w, int h)         /* with its alpha, if it has any */
{
    static HDC (WINAPI *cc)(HDC); static BOOL (WINAPI *del)(HDC), (WINAPI *ab)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD), (WINAPI *blt)(HDC, int, int, int, int, HDC, int, int, DWORD);
    if (!cc) { const void *g = find_dll("gdi32.dll"); ab = (void *)find_export(g, "GdiAlphaBlend"); blt = (void *)find_export(g, "BitBlt"); del = (void *)find_export(g, "DeleteDC"); cc = (void *)find_export(g, "CreateCompatibleDC"); }
    BITMAP b;
    HDC mem = cc(dc);
    HGDIOBJ old = SelectObject(mem, bm);
    if (GetObjectW(bm, sizeof b, &b) && b.bmBitsPixel == 32) ab(dc, x, y, w, h, mem, 0, 0, w, h, 0x01FF0000); else blt(dc, x, y, w, h, mem, 0, 0, 0x00CC0020);
    SelectObject(mem, old); del(mem);
}
static void split_text(const wchar *t, wchar *left, wchar *right)
{
    int i = 0, k = 0;
    left[0] = right[0] = 0;
    if (!t) return;
    for (; t[i] && t[i] != '\t' && i < 250; i++) left[i] = t[i];
    left[i] = 0;
    if (t[i] == '\t') { i++; for (; t[i] && k < 60; i++) right[k++] = t[i]; }
    right[k] = 0;
}
static int text_w(HDC dc, const wchar *s)
{
    RECT r = { 0, 0, 2000, 100 };
    DrawTextW(dc, s, -1, &r, 0x20 | 0x400);                      /* DT_SINGLELINE | DT_CALCRECT */
    return r.right;
}

static LRESULT WINAPI PopupProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return 3;                        /* MA_NOACTIVATE */
    if (msg != WM_PAINT) return DefWindowProcW(h, msg, wp, lp);
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    plevel *L = NULL;
    for (int i = 0; i < T.nlv; i++) if (T.lv[i].w == h) L = &T.lv[i];
    if (dc && L) {
        int dark = (int)((SYS(NtShell, SH_THEME, 0, 0) >> 24) & 1);       /* the user's dark mode (Settings > Personalisation) */
        pd_fill(dc, 0, 0, L->cw, L->ch, dark ? 0x2B1E15 : 0xFBF8F5);
        SetBkMode(dc, 1);
        for (int i = 0; i < L->m->n; i++) {
            mitem *it = &L->m->it[i];
            int y = L->tops[i], ih = item_h(it);
            if (it->type & MF_OWNERDRAW) { const RECT q = { 1, y, L->cw - 1, y + ih }; const int sv = (int)SYS(NtSaveRestoreDC, dc, 0); draw_item(T.owner, dc, L->m, it, i == L->hot, q); SYS(NtSaveRestoreDC, dc, 1, KA((s64)sv)); continue; }
            if (it->type & MF_SEPARATOR) { pd_fill(dc, 12, y + 4, L->cw - 12, y + 5, dark ? 0x4A382B : 0xE2D8CE); continue; }
            int grayed = (it->state & (MF_GRAYED | MF_DISABLED)) != 0;
            if (i == L->hot && !grayed) pd_round(dc, PD_FILL_ROUND, 4, y + 2, L->cw - 4, y + ih - 2, 4, dark ? 0x45322A : 0xEDE2D7);
            u32 fg = grayed ? (dark ? 0x8A7868 : 0xA89C90) : dark ? TH_TEXT : TH_CTRL_TEXT;
            if (it->state & MF_CHECKED) {
                if (it->type & MFT_RADIOCHECK) pd_circle(dc, 16, y + ih / 2.0f, 3.5f, fg);
                else { pd_line(dc, 11, y + 14, 15, y + 18, fg); pd_line(dc, 15, y + 18, 22, y + 10, fg); }
            }
            if (CALLBACK_BMP(it)) { const RECT q = { it->state & MF_CHECKED ? 26 : 8, y, 8 + (it->mw > 20 ? it->mw : 20), y + ih }; draw_item(T.owner, dc, L->m, it, i == L->hot, q); }
            else if ((ULONG_PTR)it->bmp > 32 && !(it->state & MF_CHECKED && it->mw <= 20)) draw_bmp(dc, it->bmp, it->mw <= 20 ? 7 + (20 - it->mw) / 2 : 8, y + (ih - it->mh) / 2, it->mw, it->mh);
            else if (!(it->state & MF_CHECKED) && it->unchk) draw_bmp(dc, it->unchk, 9, y + (ih - 16) / 2, 16, 16);
            wchar left[256], right[64];
            split_text(it->text, left, right);
            SetTextColor(dc, px2cref(fg));
            RECT r = { L->tx, y, L->cw - 28, y + ih };
            DrawTextW(dc, left, -1, &r, 0x20 | 4);                 /* DT_SINGLELINE | DT_VCENTER */
            if (right[0]) DrawTextW(dc, right, -1, &r, 0x20 | 4 | 2);
            if (it->sub) {
                float ax = (float)L->cw - 16, ay = y + ih / 2.0f;
                pd_line(dc, ax - 2, ay - 4, ax + 2, ay, fg);
                pd_line(dc, ax + 2, ay, ax - 2, ay + 4, fg);
            }
        }
    }
    EndPaint(h, &ps);
    return 0;
}

static void popup_class(void)
{
    static int done;
    if (done) return;
    done = 1;
    WNDCLASSEX_ wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc; wc.lpfnWndProc = PopupProc; wc.lpszClassName = (const wchar *)L"#32768";
    wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512);
    SYS(NtRegisterClass, &wc, 1);
}

static void close_from(int level)
{
    while (T.nlv > level) {
        plevel *L = &T.lv[--T.nlv];
        if (L->hot >= 0 && L->hot < L->m->n && L->m->it[L->hot].sub) {}
        HWND w = L->w;
        L->w = NULL;
        if (w) DestroyWindow(w);
        if (!(T.flags & TPM_NONOTIFY)) send_msg(T.owner, WM_UNINITMENUPOPUP, (WPARAM)L->m, 0);
    }
}

static void log_items(plevel *L)
{
    char a[200];
    for (int i = 0; i < L->m->n; i++) {
        mitem *it = &L->m->it[i];
        if (it->type & MF_SEPARATOR) continue;
        wchar left[256], right[64];
        split_text(it->text, left, right);
        int k = 0;
        for (int j = 0; left[j] && k < 60; j++) if (left[j] != '&' && left[j] != ' ') left[k++] = left[j];
        left[k] = 0;
        w2a(left, a, sizeof a);
        gui_log("[gui] menu item %s at %d,%d\n", a, L->x + 1 + L->cw / 2, L->y + 1 + L->tops[i] + item_h(it) / 2);
    }
}

/* open menu m as level `level` with its top-left near (x, y); avoid = the rectangle of the parent item */
static void open_level(int level, umenu *m, int x, int y, const RECT *avoid, int from_bar_index)
{
    if (level >= 8 || !m) return;
    close_from(level);
    if (!(T.flags & TPM_NONOTIFY)) send_msg(T.owner, WM_INITMENUPOPUP, (WPARAM)m, from_bar_index >= 0 ? from_bar_index : 0);
    popup_class();
    plevel *L = &T.lv[level];
    memset(L, 0, sizeof *L);
    L->m = m; L->hot = -1;
    HDC sdc = GetDC(NULL);
    int y0 = 4, tw = 0, kw = 0, own = 0;
    L->tx = 32;
    for (int i = 0; i < m->n && i < 128; i++) { measure(T.owner, &m->it[i]); if (!(m->it[i].type & MF_OWNERDRAW) && m->it[i].mw > 20 && m->it[i].mw + 16 > L->tx) L->tx = m->it[i].mw + 16; }
    for (int i = 0; i < m->n && i < 128; i++) {
        L->tops[i] = y0;
        y0 += item_h(&m->it[i]);
        if (m->it[i].type & MF_OWNERDRAW) { if (m->it[i].mw + 24 > own) own = m->it[i].mw + 24; continue; }         /* (a check mark's width more, as in Windows) */
        if (m->it[i].type & MF_SEPARATOR) continue;
        wchar left[256], right[64];
        split_text(m->it[i].text, left, right);
        int a = text_w(sdc, left), b = right[0] ? text_w(sdc, right) : 0;
        if (a > tw) tw = a;
        if (b > kw) kw = b;
    }
    ReleaseDC(NULL, sdc);
    L->cw = L->tx + tw + (kw ? kw + 32 : 0) + 36;
    if (own && !tw) L->cw = own; else if (own > L->cw) L->cw = own;
    if (L->cw < 140 && !(own && !tw)) L->cw = 140;
    L->ch = y0 + 4;
    RECT wa;
    SYS(NtMetrics, 1, 0, &wa);
    int ww = L->cw + 2, wh = L->ch + 2;
    if (x + ww > wa.right) x = avoid ? avoid->left - ww : wa.right - ww;
    if (y + wh > wa.bottom) y = avoid && from_bar_index >= 0 ? avoid->top - wh : wa.bottom - wh;
    if (x < wa.left) x = wa.left;
    if (y < wa.top) y = wa.top;
    L->x = x; L->y = y;
    T.nlv = level + 1;
    L->w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, (const wchar *)L"#32768", (const wchar *)L"", WS_POPUP | WS_BORDER,
                           x, y, ww, wh, T.owner, NULL, NULL, NULL);
    if (!L->w) { T.nlv = level; return; }
    ShowWindow(L->w, SW_SHOWNA);
    UpdateWindow_(L->w);
    log_items(L);
}

static int level_at(int sx, int sy)
{
    for (int i = T.nlv - 1; i >= 0; i--) {
        plevel *L = &T.lv[i];
        if (sx >= L->x && sx < L->x + L->cw + 2 && sy >= L->y && sy < L->y + L->ch + 2) return i;
    }
    return -1;
}
static int item_at(plevel *L, int sx, int sy)
{
    int y = sy - L->y - 1;
    for (int i = 0; i < L->m->n && i < 128; i++)
        if (y >= L->tops[i] && y < L->tops[i] + item_h(&L->m->it[i])) return (L->m->it[i].type & MF_SEPARATOR) ? -1 : i;
    return -1;
}
static void set_hot(int level, int idx)
{
    plevel *L = &T.lv[level];
    if (L->hot == idx) return;
    L->hot = idx;
    InvalidateRect(L->w, NULL, FALSE);
    if (!(T.flags & TPM_NONOTIFY) && idx >= 0)
        send_msg(T.owner, WM_MENUSELECT, ((WPARAM)(L->m->it[idx].sub ? 0x10 : 0) << 16) | (u16)(L->m->it[idx].sub ? (UINT_PTR)idx : L->m->it[idx].id), (LPARAM)L->m);
}
static void open_sub(int level)
{
    plevel *L = &T.lv[level];
    if (L->hot < 0) return;
    mitem *it = &L->m->it[L->hot];
    if (!it->sub || (it->state & (MF_GRAYED | MF_DISABLED))) return;
    if (T.nlv > level + 1 && T.lv[level + 1].m == it->sub) return;
    RECT r = { L->x, L->y + L->tops[L->hot], L->x + L->cw + 2, L->y + L->tops[L->hot] + ITEM_H };
    open_level(level + 1, it->sub, L->x + L->cw - 2, L->y + L->tops[L->hot] - 4, &r, -1);
}
static void choose(int level, int idx)
{
    plevel *L = &T.lv[level];
    if (idx < 0) return;
    mitem *it = &L->m->it[idx];
    if (it->state & (MF_GRAYED | MF_DISABLED)) return;
    if (it->sub) { set_hot(level, idx); open_sub(level); return; }
    T.result = it->id;
    T.done = 1;
}
static void bar_open(int idx)
{
    if (!T.bar || idx < 0 || idx >= T.bar->n) return;
    close_from(0);
    T.bar_index = idx;
    SYS(NtMenuBar, T.owner, MB_HILITE, KA((s64)idx));
    mitem *it = &T.bar->it[idx];
    if (!it->sub) return;
    RECT r;
    if (!SYS(NtMenuBar, T.owner, MB_ITEMRECT, idx, 0, &r)) return;
    open_level(0, it->sub, r.left, r.bottom, &r, idx);
}
static int bar_hit(int sx, int sy) { return T.bar ? (int)SYS(NtMenuBar, T.owner, MB_HIT, KA((s64)sx), KA((s64)sy)) - 1 : -1; }
/* the bar index of item i of the menu (separators are not on the bar) */
static int bar_item(int pos)
{
    int k = 0;
    for (int i = 0; T.bar && i < T.bar->n; i++) {
        if (T.bar->it[i].type & MF_SEPARATOR) continue;
        if (k == pos) return i;
        k++;
    }
    return -1;
}

static void key(UINT vk)
{
    int lvl = T.nlv - 1;
    if (vk == VK_ESCAPE) {
        if (T.nlv > 1) close_from(T.nlv - 1);
        else T.done = 1;
        return;
    }
    if (lvl < 0) { if (vk == VK_ESCAPE || vk == VK_RETURN) T.done = 1; return; }
    plevel *L = &T.lv[lvl];
    if (vk == VK_DOWN || vk == VK_UP) {
        int n = L->m->n, i = L->hot;
        for (int k = 0; k < n; k++) {
            i = vk == VK_DOWN ? (i + 1) % n : (i <= 0 ? n - 1 : i - 1);
            if (!(L->m->it[i].type & MF_SEPARATOR)) { set_hot(lvl, i); break; }
        }
    } else if (vk == VK_RIGHT) {
        if (L->hot >= 0 && L->m->it[L->hot].sub) open_sub(lvl);
        else if (T.bar) { int k = 0; for (int i = 0; i < T.bar_index; i++) if (!(T.bar->it[i].type & MF_SEPARATOR)) k++;
                          int nb = bar_item(k + 1); bar_open(nb >= 0 ? nb : bar_item(0)); }
    } else if (vk == VK_LEFT) {
        if (T.nlv > 1) close_from(T.nlv - 1);
        else if (T.bar) { int k = 0; for (int i = 0; i < T.bar_index; i++) if (!(T.bar->it[i].type & MF_SEPARATOR)) k++;
                          int cnt = 0; for (int i = 0; i < T.bar->n; i++) if (!(T.bar->it[i].type & MF_SEPARATOR)) cnt++;
                          bar_open(bar_item(k > 0 ? k - 1 : cnt - 1)); }
    } else if (vk == VK_RETURN || vk == VK_SPACE) {
        choose(lvl, L->hot);
    }
}

/* a letter: the item of the innermost menu that has it after '&', else the first that begins with it, else the owner is asked (WM_MENUCHAR) */
static int has_mnem(const mitem *it, wchar c)
{
    for (int x = 0; it->text && it->text[x] && it->text[x] != '\t'; x++) if (it->text[x] == '&') { if (it->text[x + 1] == '&') { x++; continue; } const wchar q = it->text[x + 1]; return (q >= 'a' && q <= 'z' ? q - 32 : q) == c; }
    return 0;
}
static int find_mnem(const umenu *m, wchar c)
{
    if (c >= 'a' && c <= 'z') c = (wchar)(c - 32);
    for (int i = 0; i < m->n; i++) if (!(m->it[i].type & MF_SEPARATOR) && has_mnem(&m->it[i], c)) return i;
    for (int i = 0; i < m->n; i++) { const wchar *t = m->it[i].text; if (!(m->it[i].type & MF_SEPARATOR) && t && t[0] != '&' && (t[0] >= 'a' && t[0] <= 'z' ? t[0] - 32 : t[0]) == c) { int amp = 0; for (int x = 0; t[x]; x++) if (t[x] == '&') amp = 1; if (!amp) return i; } }
    return -1;
}
static void letter(wchar c)
{
    if (T.nlv < 1 || c < ' ') return;
    const int lvl = T.nlv - 1;
    umenu *m = T.lv[lvl].m;
    int i = find_mnem(m, c);
    if (i >= 0) { set_hot(lvl, i); choose(lvl, i); return; }
    const LRESULT r = send_msg(T.owner, 0x120, (WPARAM)c | (WPARAM)MF_POPUP << 16, (LPARAM)m);
    i = (int)(r & 0xFFFF);
    if (r >> 16 == 1) T.done = 1; else if (r >> 16 == 2 && i < m->n) choose(lvl, i); else if (r >> 16 == 3 && i < m->n) set_hot(lvl, i);          /* MNC_CLOSE, EXECUTE, SELECT */
}

/* the menu loop: returns the chosen command id, 0 if none */
static UINT_PTR track(HWND owner, umenu *bar, int bar_index, umenu *popup, int x, int y, UINT flags)
{
    if (T.active) return 0;
    memset(&T, 0, sizeof T);
    T.active = 1; T.owner = owner; T.flags = flags; T.bar = bar; T.bar_index = -1;
    if (!(flags & TPM_NONOTIFY)) { send_msg(owner, WM_ENTERMENULOOP, bar ? 0 : 1, 0); send_msg(owner, WM_INITMENU, (WPARAM)(bar ? bar : popup), 0); }
    SetCapture(owner);
    HWND caret = GetFocus();                                      /* the caret would show through the popups */
    if (caret) SYS(NtCaret, 3, caret);
    if (bar) bar_open(bar_index);
    else open_level(0, popup, x, y, NULL, -1);
    POINT o;
    int ignore_up = bar != NULL;                                  /* the button that opened the bar menu */
    while (!T.done && T.nlv > 0 && IsWindow(owner)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { SYS(NtPostMessage, 0, WM_QUIT, m.wParam, 0, 2); break; }
        if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST && m.message != WM_MOUSEWHEEL) {
            o.x = (short)(m.lParam & 0xFFFF); o.y = (short)(m.lParam >> 16);
            ClientToScreen_(m.hwnd, &o);
            int lvl = level_at(o.x, o.y);
            int bi = lvl < 0 ? bar_hit(o.x, o.y) : -1;
            switch (m.message) {
            case WM_MOUSEMOVE:
                if (lvl >= 0) {
                    int it = item_at(&T.lv[lvl], o.x, o.y);
                    if (lvl < T.nlv - 1 && (it < 0 || T.lv[lvl].m->it[it].sub != T.lv[lvl + 1].m)) { if (it >= 0) close_from(lvl + 1); }
                    if (it >= 0) { set_hot(lvl, it); open_sub(lvl); }
                } else if (bi >= 0 && bi != T.bar_index) bar_open(bi);
                break;
            case WM_LBUTTONDOWN: case WM_RBUTTONDOWN:
                ignore_up = 0;
                if (lvl >= 0) { int it = item_at(&T.lv[lvl], o.x, o.y); if (it >= 0 && T.lv[lvl].m->it[it].sub) choose(lvl, it); }
                else if (bi >= 0) { if (bi == T.bar_index) T.done = 1; else bar_open(bi); }
                else T.done = 1;                                  /* a click outside: close */
                break;
            case WM_LBUTTONUP: case WM_RBUTTONUP:
                if (lvl >= 0) { int it = item_at(&T.lv[lvl], o.x, o.y); if (it >= 0 && !T.lv[lvl].m->it[it].sub) choose(lvl, it); }
                ignore_up = 0;
                break;
            }
            continue;
        }
        if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
            const UINT v = (UINT)m.wParam;
            if (v == VK_MENU || v == 0x79) { if (!(m.lParam & 1 << 30)) T.done = 1; }          /* Alt or F10 again (not held down) */
            else if (v == VK_ESCAPE || v == VK_RETURN || v == VK_LEFT || v == VK_RIGHT || v == VK_UP || v == VK_DOWN) key(v);
            else TranslateMessage(&m);                            /* a letter: WM_CHAR follows */
            continue;
        }
        if (m.message == WM_CHAR || m.message == WM_SYSCHAR) { letter((wchar)m.wParam); continue; }
        if (m.message == WM_KEYUP || m.message == WM_SYSKEYUP) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    (void)ignore_up;
    close_from(0);
    ReleaseCapture();
    if (caret && IsWindow(caret)) SYS(NtCaret, 2, caret);
    if (bar) SYS(NtMenuBar, owner, MB_HILITE, KA((s64)-1));
    if (!(flags & TPM_NONOTIFY)) send_msg(owner, WM_EXITMENULOOP, bar ? 0 : 1, 0);
    UINT_PTR r = T.done ? T.result : 0;
    T.active = 0;
    if (r) gui_log("[gui] menu command %u chosen\n", (unsigned)r);
    return r;
}

static void command(HWND h, umenu *top, UINT_PTR id)            /* MNS_NOTIFYBYPOS: WM_MENUCOMMAND with the place instead */
{
    umenu *o; int pos;
    if (top->style & 0x08000000 && find(top, (UINT)id, 0, &o, &pos)) SYS(NtPostMessage, h, 0x126, KA(pos), o, 0); else SYS(NtPostMessage, h, WM_COMMAND, KA((u16)id), 0, 0);
}
static void bar_run(HWND h, umenu *m, int idx);
/* DefWindowProc: a click on the menu bar */
void menu_nc_click(HWND h, LPARAM lp)
{
    umenu *m = bar_of(h);
    if (!m) return;
    int sx = (short)(lp & 0xFFFF), sy = (short)(lp >> 16);
    int vis = (int)SYS(NtMenuBar, h, MB_HIT, KA((s64)sx), KA((s64)sy)) - 1;
    if (vis < 0) return;
    int k = 0, idx = -1;
    for (int i = 0; i < m->n; i++) { if (m->it[i].type & MF_SEPARATOR) continue; if (k++ == vis) { idx = i; break; } }
    if (idx >= 0) bar_run(h, m, idx);
}
/* DefWindowProc: WM_SYSCOMMAND SC_KEYMENU. c: the letter pressed with Alt, 0 for F10 or Alt alone. 0: there is no such menu */
int menu_key(HWND h, wchar c)
{
    umenu *m = bar_of(h);
    if (!m || T.active) return 0;
    int i = c ? find_mnem(m, c) : 0;
    if (!c) while (i < m->n && m->it[i].type & MF_SEPARATOR) i++;
    if (i < 0 || i >= m->n) return 0;
    bar_run(h, m, i);
    return 1;
}
static void bar_run(HWND h, umenu *m, int idx)
{
    mitem *it = &m->it[idx];
    if (it->state & (MF_GRAYED | MF_DISABLED)) return;
    if (!it->sub) {                                               /* a command right on the bar */
        send_msg(h, WM_INITMENU, (WPARAM)m, 0);
        SYS(NtPostMessage, h, WM_COMMAND, KA((u16)it->id), 0, 0);
        return;
    }
    UINT_PTR id = track(h, m, idx, NULL, 0, 0, 0);
    if (id) command(h, m, id);
}

static BOOL WINAPI TrackPopupMenuEx(HMENU hm, UINT flags, int x, int y, HWND owner, void *params)
{
    (void)params;
    umenu *m = M(hm);
    if (!m || !owner) return FALSE;
    /* alignment: measure first by opening at (x, y) and moving if needed */
    UINT_PTR id;
    if (flags & (TPM_RIGHTALIGN | TPM_CENTERALIGN | TPM_BOTTOMALIGN | TPM_VCENTERALIGN)) {
        HDC sdc = GetDC(NULL);
        int tw = 0, kw = 0, hgt = 8;
        for (int i = 0; i < m->n; i++) {
            hgt += item_h(&m->it[i]);
            wchar left[256], right[64];
            split_text(m->it[i].text, left, right);
            int a = text_w(sdc, left), b = right[0] ? text_w(sdc, right) : 0;
            if (a > tw) tw = a;
            if (b > kw) kw = b;
        }
        ReleaseDC(NULL, sdc);
        int w = 32 + tw + (kw ? kw + 32 : 0) + 36;
        if (w < 140) w = 140;
        w += 2; hgt += 2;
        if (flags & TPM_RIGHTALIGN) x -= w; else if (flags & TPM_CENTERALIGN) x -= w / 2;
        if (flags & TPM_BOTTOMALIGN) y -= hgt; else if (flags & TPM_VCENTERALIGN) y -= hgt / 2;
    }
    id = track(owner, NULL, -1, m, x, y, flags);
    if (flags & TPM_RETURNCMD) return (BOOL)id;
    if (id && !(flags & TPM_NONOTIFY)) command(owner, m, id);
    return TRUE;
}
static BOOL WINAPI TrackPopupMenu(HMENU hm, UINT flags, int x, int y, int res, HWND owner, const RECT *r)
{
    (void)res; (void)r;
    return TrackPopupMenuEx(hm, flags, x, y, owner, NULL);
}
static BOOL WINAPI EndMenu(void) { if (T.active) T.done = 1; return TRUE; }

/* ---- accelerators ------------------------------------------------------------------------- */
typedef struct { u8 fVirt; u8 pad; u16 key, cmd; } ACCEL_;          /* 6 bytes in the API, padded to 6 */
typedef struct accel_tab { u32 magic; int n; struct { u16 flags, key, cmd; } e[1]; } accel_tab;
#define ACCEL_MAGIC 0x4C434341u
static HANDLE make_accel(int n)
{
    if (n <= 0 || n > 4096) return NULL;
    accel_tab *t = proc_alloc(sizeof *t + (size_t)n * 6);
    if (!t) return NULL;
    t->magic = ACCEL_MAGIC; t->n = n;
    return (HANDLE)t;
}
static HANDLE WINAPI LoadAcceleratorsW(HINSTANCE inst, const wchar *name)
{
    u32 size;
    const u16 *r = rsrc_find(inst, (const wchar *)9, name, 0, &size);   /* RT_ACCELERATOR: 8-byte entries */
    if (!r) { set_err(1814); return NULL; }
    int n = (int)(size / 8);
    accel_tab *t = (void *)make_accel(n);
    if (!t) return NULL;
    for (int i = 0; i < n; i++) { t->e[i].flags = r[i * 4]; t->e[i].key = r[i * 4 + 1]; t->e[i].cmd = r[i * 4 + 2]; }
    return (HANDLE)t;
}
static HANDLE WINAPI LoadAcceleratorsA(HINSTANCE inst, const char *name)
{
    if (IS_INTRES(name)) return LoadAcceleratorsW(inst, (const wchar *)name);
    wchar *w = a2w_dup(name);
    HANDLE r = LoadAcceleratorsW(inst, w);
    proc_free(w);
    return r;
}
static HANDLE WINAPI CreateAcceleratorTableW(const u8 *a, int n)
{
    accel_tab *t = (void *)make_accel(n);
    if (!t || !a) return (void *)t;
    for (int i = 0; i < n; i++) { const u8 *p = a + 6 * i; t->e[i].flags = p[0]; t->e[i].key = *(const u16 *)(p + 2); t->e[i].cmd = *(const u16 *)(p + 4); }
    return (HANDLE)t;
}
static BOOL WINAPI DestroyAcceleratorTable(HANDLE h)
{
    accel_tab *t = (void *)h;
    if (!t || t->magic != ACCEL_MAGIC) return FALSE;
    t->magic = 0;
    proc_free(t);
    return TRUE;
}
static int WINAPI CopyAcceleratorTableW(HANDLE h, u8 *out, int n)
{
    accel_tab *t = (void *)h;
    if (!t || t->magic != ACCEL_MAGIC) return 0;
    if (!out) return t->n;
    int k = n < t->n ? n : t->n;
    for (int i = 0; i < k; i++) { u8 *p = out + 6 * i; p[0] = (u8)(t->e[i].flags & 0x7F); p[1] = 0; *(u16 *)(p + 2) = t->e[i].key; *(u16 *)(p + 4) = t->e[i].cmd; }
    return k;
}
static int WINAPI TranslateAcceleratorW(HWND h, HANDLE ha, MSG *m)
{
    accel_tab *t = (void *)ha;
    if (!t || t->magic != ACCEL_MAGIC || !m || !h) return 0;
    int down = m->message == WM_KEYDOWN || m->message == WM_SYSKEYDOWN, chr = m->message == WM_CHAR || m->message == WM_SYSCHAR;
    if (!down && !chr) return 0;
    int shift = (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0, ctrl = (SYS(NtKeyState, 0, VK_CONTROL) & 0x8000) != 0,
        alt = (SYS(NtKeyState, 0, VK_MENU) & 0x8000) != 0;
    for (int i = 0; i < t->n; i++) {
        u16 f = t->e[i].flags;
        if (f & 1) {                                              /* FVIRTKEY */
            if (!down || t->e[i].key != (u16)m->wParam) continue;
            if (!!(f & 4) != shift || !!(f & 8) != ctrl || !!(f & 0x10) != alt) continue;
        } else {
            if (!chr || t->e[i].key != (u16)m->wParam) continue;
            if (!!(f & 0x10) != (m->message == WM_SYSCHAR)) continue;
        }
        send_msg(h, WM_COMMAND, ((WPARAM)1 << 16) | t->e[i].cmd, 0);
        return 1;
    }
    return 0;
}

#define E(n) { #n, (void *)n }
static const export_t menu_exports[] = {
    E(AppendMenuA), E(AppendMenuW), E(CheckMenuItem), E(CheckMenuRadioItem), E(CopyAcceleratorTableW),
    { "CopyAcceleratorTableA", (void *)CopyAcceleratorTableW }, E(CreateAcceleratorTableW),
    { "CreateAcceleratorTableA", (void *)CreateAcceleratorTableW }, E(CreateMenu), E(CreatePopupMenu), E(DeleteMenu),
    E(DestroyAcceleratorTable), E(DestroyMenu), E(DrawMenuBar), E(EnableMenuItem), E(EndMenu), E(GetMenu),
    E(GetMenuCheckMarkDimensions), E(GetMenuDefaultItem), E(GetMenuInfo), E(GetMenuItemCount), E(GetMenuItemID),
    { "SetMenuItemBitmaps", (void *)SetMenuItemBitmaps_ }, E(GetMenuItemInfoA), E(GetMenuItemInfoW), E(GetMenuItemRect), E(GetMenuState), E(GetMenuStringA), E(GetMenuStringW),
    E(GetSubMenu), E(GetSystemMenu), E(HiliteMenuItem), E(InsertMenuA), E(InsertMenuItemA), E(InsertMenuItemW),
    E(InsertMenuW), E(IsMenu), E(LoadAcceleratorsA), E(LoadAcceleratorsW), E(LoadMenuA), { "LoadMenuIndirectA", (void *)LoadMenuIndirectW },
    E(LoadMenuIndirectW), E(LoadMenuW), E(ModifyMenuA), E(ModifyMenuW), E(RemoveMenu), E(SetMenu), E(SetMenuDefaultItem),
    E(SetMenuInfo), E(SetMenuItemInfoA), E(SetMenuItemInfoW), E(TrackPopupMenu), E(TrackPopupMenuEx),
    { "TranslateAccelerator", (void *)TranslateAcceleratorW }, { "TranslateAcceleratorA", (void *)TranslateAcceleratorW },
    E(TranslateAcceleratorW),
    { NULL, NULL }
};
USER_DLL(user32_menu, "user32.dll", menu_exports);
