/*
 * uxtheme.c - uxtheme.dll: visual styles. Portals has one style, drawn by code and not from a .msstyles file: the look of its
 * own controls, as the parts and states of the classes that programs draw themselves (BUTTON, EDIT, COMBOBOX, TAB, HEADER,
 * SCROLLBAR, TOOLBAR, TREEVIEW, MENU, WINDOW ...). Classes that are not in the table give no theme (ERROR_NOT_FOUND), properties
 * that the style does not have give ERROR_NOT_FOUND as an HRESULT: programs then use their own values, as documented.
 * SetWindowTheme is accepted; the controls have one look. Buffered painting works; its animations do not run (no BeginBufferedAnimation).
 */
#include "../../gui/user/u.h"
#define E_HANDLE_ ((int)0x80070006)
#define E_INVALIDARG_ ((int)0x80070057)
typedef struct { DWORD size, flags; RECT clip; } THDRAW;                                                       /* DTBGOPTS */
typedef struct { DWORD size, flags; COLORREF text, border, shadow; int stype; POINT off; int bsize, fontprop, colorprop, stateid; BOOL overlay; int glow; } THTEXT;      /* DTTOPTS */
typedef struct { DWORD cb, flags; const RECT *excl; const DWORD *bf; } BPPARAM;                                 /* BP_PAINTPARAMS */
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void *gdi(const char *n) { return find_export(find_dll("gdi32.dll"), n); }
static void *usr(const char *n) { return find_export(find_dll("user32.dll"), n); }

static BOOL WINAPI off(void) { return FALSE; }
static HANDLE WINAPI no_anim(void) { set_err(50); return NULL; }            /* no animations */
static int WINAPI bad_handle(void) { return E_HANDLE_; }
static int WINAPI ok(void) { return 0; }
static DWORD WINAPI GetThemeAppProperties(void) { return 7; }
static COLORREF WINAPI GetThemeSysColor(HANDLE t, int i) { (void)t; COLORREF (WINAPI *f)(int) = usr("GetSysColor"); return f(i); }
static HBRUSH WINAPI GetThemeSysColorBrush(HANDLE t, int i) { (void)t; return GetSysColorBrush(i); }
static int WINAPI GetThemeSysSize(HANDLE t, int i) { (void)t; return GetSystemMetrics(i); }
/* TMT_CAPTIONFONT 801, SMALLCAPTIONFONT, MENUFONT, STATUSFONT, MSGBOXFONT, ICONTITLEFONT 806 */
static int WINAPI GetThemeSysFont(HANDLE t, int i, LOGFONTW *lf)
{
    (void)t;
    if (!lf || i < 801 || i > 806) return E_INVALIDARG_;
    BOOL (WINAPI *spi)(UINT, UINT, void *, UINT) = usr("SystemParametersInfoW");
    return spi(0x1F, sizeof *lf, lf, 0) ? 0 : (int)0x80004005;
}
/* ==== the parts and states =================================================
 * The look of Portals' own controls, for programs that draw controls themselves (wxWidgets, Qt's Windows style, dialogs of
 * big applications). A theme handle names a class; parts and states have the numbers of vssym32.h. */
enum { C_BUTTON = 1, C_EDIT, C_COMBO, C_TAB, C_HEADER, C_PROGRESS, C_SCROLL, C_SPIN, C_STATUS, C_TOOLBAR, C_TREE, C_LIST, C_TRACK, C_WINDOW, C_MENU, C_TIP, C_REBAR, C_TEXT, C_TASKDLG };
static const struct { const char *n; int c; } classes[] = { { "BUTTON", C_BUTTON }, { "EDIT", C_EDIT }, { "COMBOBOX", C_COMBO }, { "TAB", C_TAB }, { "HEADER", C_HEADER }, { "PROGRESS", C_PROGRESS }, { "SCROLLBAR", C_SCROLL },
    { "SPIN", C_SPIN }, { "STATUS", C_STATUS }, { "TOOLBAR", C_TOOLBAR }, { "TREEVIEW", C_TREE }, { "LISTVIEW", C_LIST }, { "LISTBOX", C_LIST }, { "TRACKBAR", C_TRACK }, { "WINDOW", C_WINDOW }, { "MENU", C_MENU }, { "TOOLTIP", C_TIP },
    { "REBAR", C_REBAR }, { "TEXTSTYLE", C_TEXT }, { "TASKDIALOG", C_TASKDLG } };
#define THEME_TAG 0x54480000u                                 /* the handle: tag | class */
static int cls(HANDLE t) { const ULONG_PTR v = (ULONG_PTR)t; return (v & ~0xFFull) == THEME_TAG ? (int)(v & 0xFF) : 0; }
static HANDLE WINAPI OpenThemeData(HWND h, const wchar *list)
{
    if (!list) { set_err(87); return NULL; }
    for (const wchar *p = list; *p; ) {                       /* "Explorer::TreeView;TreeView": the first that exists */
        char a[64]; int n = 0;
        while (*p && *p != ';') { if (*p == ':' && p[1] == ':') { p += 2; n = 0; continue; } if (n < 63) a[n++] = *p < 128 ? (char)*p : '?'; p++; }
        a[n] = 0; if (*p) p++;
        for (unsigned i = 0; i < sizeof classes / sizeof *classes; i++) if (!stricmp_(a, classes[i].n)) { const HANDLE t = (HANDLE)(ULONG_PTR)(THEME_TAG | (u32)classes[i].c); if (h && IsWindow(h)) { BOOL (WINAPI *sp)(HWND, const wchar *, HANDLE) = usr("SetPropW"); if (sp) sp(h, (const wchar *)L"PortalsTheme", t); } return t; }
    }
    set_err(1168);
    return NULL;
}
static HANDLE WINAPI OpenThemeDataEx(HWND h, const wchar *l, DWORD f) { (void)f; return OpenThemeData(h, l); }
static HANDLE WINAPI GetWindowTheme(HWND h) { HANDLE (WINAPI *gp)(HWND, const wchar *) = usr("GetPropW"); return gp ? gp(h, (const wchar *)L"PortalsTheme") : NULL; }
static int WINAPI CloseThemeData(HANDLE t) { return cls(t) ? 0 : E_HANDLE_; }

static void chev(HDC dc, float x, float y, int dir, u32 c) { static const signed char v[4][6] = { { -4, 2, 0, -2, 4, 2 }, { -4, -2, 0, 2, 4, -2 }, { 2, -4, -2, 0, 2, 4 }, { -2, -4, 2, 0, -2, 4 } }; const signed char *p = v[dir & 3]; pd_line(dc, x + p[0], y + p[1], x + p[2], y + p[3], c); pd_line(dc, x + p[2], y + p[3], x + p[4], y + p[5], c); }    /* 0 up, 1 down, 2 left, 3 right */
static void item_back(HDC dc, const RECT *r, int st)          /* a list's or tree's row: 2 hot, 3 selected, 5 selected without focus, 6 both */
{
    const u32 c = st == 3 || st == 6 ? 0xF8DCC4 : st == 5 ? 0xEDE6DF : st == 2 ? 0xF5F0EB : 0;
    if (c) pd_round(dc, PD_FILL_ROUND, r->left, r->top, r->right, r->bottom, 4, c);
}
static int part_draw(int c, HDC dc, int part, int st, const RECT *r)
{
    const int l = r->left, t = r->top, R = r->right, b = r->bottom, w = R - l, h = b - t;
    const float cx = (float)(l + R) / 2, cy = (float)(t + b) / 2;
    const u32 dis = 0xC8BCB0, fg = 0x5A4A3E;
    if (w <= 0 || h <= 0) return 0;
    switch (c) {
    case C_BUTTON:
        if (part == 1 || part == 6) {
            const u32 fill = st == 5 ? 0xC45F15 : st == 4 ? 0xF3F0ED : st == 3 ? 0xECE6E0 : st == 2 ? 0xF5F1ED : 0xFDFCFB;
            if (part == 6 && st <= 1) return 0;
            pd_round(dc, PD_FILL_ROUND, l, t, R, b, 5, st == 5 ? 0xA9500F : st == 4 ? 0xE0D8D0 : TH_CTRL_BORDER); pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b - 1, 4, fill);
            return 0;
        }
        if (part == 2 || part == 3) {
            const int s = w < h ? w : h, x = l + (w - s) / 2, y = t + (h - s) / 2, k = (st - 1) % 4, on = (st - 1) / 4, en = k != 3;       /* k: normal, hot, pressed, disabled */
            const u32 line = en ? 0x8F8277 : dis, in = k == 2 ? 0xE6DED6 : k == 1 ? 0xF3EEE9 : 0xFDFCFB, acc = en ? k == 2 ? TH_ACCENT_DARK : TH_ACCENT : dis;
            const float q = (float)s / 18;
            if (part == 2) { const float mx = x + s / 2.f, my = y + s / 2.f; pd_circle(dc, mx, my, s / 2.f, on ? acc : line); pd_circle(dc, mx, my, on ? 4 * q : s / 2.f - 1, on ? 0xFFFFFF : in); return 0; }
            const int rad = s < 16 ? 2 : 4;
            pd_round(dc, PD_FILL_ROUND, x, y, x + s, y + s, rad, on ? acc : line);
            if (!on) pd_round(dc, PD_FILL_ROUND, x + 1, y + 1, x + s - 1, y + s - 1, rad - 1, in);
            else if (on == 1) for (int i = 0; i < 2; i++) { pd_line(dc, x + 4.5f * q, y + 9 * q + i * .7f, x + 7.5f * q, y + 12.5f * q + i * .7f, 0xFFFFFF); pd_line(dc, x + 7.5f * q, y + 12.5f * q + i * .7f, x + 13.5f * q, y + 5 * q + i * .7f, 0xFFFFFF); }
            else pd_fill(dc, x + s / 4 + 1, y + s / 2 - 1, x + s - s / 4 - 1, y + s / 2 + 1, 0xFFFFFF);
            return 0;
        }
        if (part == 4) { pd_round(dc, PD_FRAME_ROUND, l, t, R, b, 6, TH_CTRL_BORDER); return 0; }
        return 0;
    case C_EDIT:
        if (part == 3 || part == 1 || part == 6) pd_round(dc, PD_FILL_ROUND, l, t, R, b, 3, st == 4 ? 0xF6F1EC : 0xFFFFFF);
        if (part != 3) pd_round(dc, PD_FRAME_ROUND, l, t, R, b, 3, st == 3 || st == 5 ? TH_ACCENT : TH_CTRL_BORDER);
        return 0;
    case C_COMBO:
        if (part == 4 || part == 5) { pd_round(dc, PD_FILL_ROUND, l, t, R, b, 4, part == 5 && st == 2 ? 0xF5F1ED : 0xFFFFFF); pd_round(dc, PD_FRAME_ROUND, l, t, R, b, 4, part == 4 && st == 3 ? TH_ACCENT : TH_CTRL_BORDER); return 0; }
        if (part == 1 || part == 6 || part == 7) { if (part == 1 && st == 2) pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b - 1, 3, 0xF1E9E0); chev(dc, cx, cy, 1, st == 4 ? dis : fg); }
        return 0;
    case C_TAB:
        if (part >= 1 && part <= 8) {
            if (st == 3 || st == 5) { pd_round(dc, PD_FILL_ROUND, l, t, R, b + 6, 6, TH_CTRL_BORDER); pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b + 6, 5, 0xFFFFFF); pd_fill(dc, l + w / 2 - 8, b - 4, l + w / 2 + 8, b - 2, TH_ACCENT); }
            else if (st == 2) pd_round(dc, PD_FILL_ROUND, l + 2, t + 2, R - 2, b - 2, 5, 0xEDE6DF);
            return 0;
        }
        if (part == 9) { pd_round(dc, PD_FILL_ROUND, l, t, R, b, 6, TH_CTRL_BORDER); pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b - 1, 5, 0xFFFFFF); } else pd_fill(dc, l, t, R, b, 0xFFFFFF);
        return 0;
    case C_HEADER:
        if (part == 4) { chev(dc, cx, cy, st == 1 ? 0 : 1, fg); return 0; }
        pd_fill(dc, l, t, R, b, st == 3 ? 0xEFE4DA : st == 2 ? 0xF7F0E9 : 0xFFFFFF); pd_fill(dc, l, b - 1, R, b, 0xE0D6CB);
        if (part) pd_fill(dc, R - 1, t + 4, R, b - 4, 0xE0D6CB);
        return 0;
    case C_PROGRESS: {
        const int v = part == 2 || part == 4 || part == 12;
        if (part == 1 || part == 2 || part == 11 || part == 12) { if (v) pd_round(dc, PD_FILL_ROUND, (int)cx - 1, t, (int)cx + 1, b, 1, 0x8F8277); else pd_round(dc, PD_FILL_ROUND, l, (int)cy - 1, R, (int)cy + 1, 1, 0x8F8277); }
        else if (v) pd_round(dc, PD_FILL_ROUND, (int)cx - 2, t, (int)cx + 2, b, 2, TH_ACCENT); else pd_round(dc, PD_FILL_ROUND, l, (int)cy - 2, R, (int)cy + 2, 2, st == 2 ? 0xC42B1C : st == 3 ? 0xE0A000 : TH_ACCENT);
        return 0;
    }
    case C_SCROLL:
        if (part == 1) { const int k = (st - 1) & 3; pd_fill(dc, l, t, R, b, 0xF9F6F3); chev(dc, cx, cy, (st - 1) / 4 < 4 ? (st - 1) / 4 : 1, k == 3 ? 0xCFC5BB : k ? 0x4E3A2C : 0x8F8277); }
        else if (part == 2 || part == 3) pd_round(dc, PD_FILL_ROUND, part == 3 ? l + w / 4 : l, part == 3 ? t : t + h / 4, part == 3 ? R - w / 4 : R, part == 3 ? b : b - h / 4, 4, st == 3 ? 0x6B5D52 : 0xA89C90);
        else if (part != 8 && part != 9) pd_fill(dc, l, t, R, b, 0xF9F6F3);
        return 0;
    case C_SPIN: if (st == 2 || st == 3) pd_fill(dc, l, t, R, b, st == 3 ? 0xE9DFD5 : 0xF5F0EB); chev(dc, cx, cy, part == 1 ? 0 : part == 2 ? 1 : part == 3 ? 3 : 2, st == 4 ? dis : fg); return 0;
    case C_STATUS: if (part == 3) { for (int i = 0; i < 3; i++) for (int j = 0; j <= i; j++) pd_fill(dc, R - 3 - 4 * j, b - 3 - 4 * (2 - i) , R - 1 - 4 * j, b - 1 - 4 * (2 - i), 0xB9AB9C); } else { pd_fill(dc, l, t, R, b, 0xF3EEE9); if (!part) pd_fill(dc, l, t, R, t + 1, 0xE0D8D0); else if (part == 1) pd_fill(dc, R - 1, t + 3, R, b - 3, 0xD3C7BA); } return 0;
    case C_TOOLBAR:
        if (part == 5) { pd_fill(dc, (int)cx, t + 3, (int)cx + 1, b - 3, TH_CTRL_BORDER); return 0; }
        if (part == 6) { pd_fill(dc, l + 3, (int)cy, R - 3, (int)cy + 1, TH_CTRL_BORDER); return 0; }
        if (!part) { pd_fill(dc, l, t, R, b, TH_FACE); return 0; }
        if (st == 2 || st == 3 || st == 5 || st == 6) pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b - 1, 4, st == 3 ? 0xDDD2C6 : st == 5 || st == 6 ? 0xEFD9C6 : 0xEAE1D8);
        if (part == 4) chev(dc, cx, cy, 1, st == 4 ? dis : fg);
        return 0;
    case C_TREE: if (part == 1) item_back(dc, r, st); else if (part == 2 || part == 4) chev(dc, cx, cy, st == 2 ? 1 : 3, fg); return 0;
    case C_LIST: if (part == 1 || part == 5) item_back(dc, r, st); else if (part == 7) pd_fill(dc, l, b - 1, R, b, 0xE0D6CB); return 0;
    case C_TRACK:
        if (part == 1) pd_round(dc, PD_FILL_ROUND, l, (int)cy - 2, R, (int)cy + 2, 2, 0x8F8277);
        else if (part == 2) pd_round(dc, PD_FILL_ROUND, (int)cx - 2, t, (int)cx + 2, b, 2, 0x8F8277);
        else if (part <= 8) { const float s = (w < h ? w : h) / 2.f; pd_circle(dc, cx, cy, s, TH_CTRL_BORDER); pd_circle(dc, cx, cy, s - 1, 0xFFFFFF); pd_circle(dc, cx, cy, s * (st == 2 ? .6f : .5f), st == 5 ? dis : TH_ACCENT); }
        return 0;
    case C_WINDOW: {
        const int k = part == 18 || part == 19 ? 0 : part == 17 ? 1 : part == 21 || part == 22 ? 2 : part == 15 || part == 16 ? 3 : -1;
        if (k < 0) { if (part >= 1 && part <= 6) pd_fill(dc, l, t, R, b, st == 2 ? TH_BAR_INACTIVE : TH_BAR); return 0; }
        const u32 c0 = st == 4 ? 0x7A6656 : TH_TEXT; const int hot = st == 2 || st == 3;
        if (hot) pd_fill(dc, l, t, R, b, k ? 0x4E3A2C : TH_CLOSE_HOVER);
        if (!k) { pd_line(dc, cx - 5, cy - 5, cx + 5, cy + 5, c0); pd_line(dc, cx + 5, cy - 5, cx - 5, cy + 5, c0); } else if (k == 3) pd_fill(dc, (int)cx - 5, (int)cy, (int)cx + 6, (int)cy + 1, c0); else pd_round(dc, PD_FRAME_ROUND, (int)cx - 5, (int)cy - 5, (int)cx + 6, (int)cy + 6, 2, c0);
        return 0;
    }
    case C_MENU:
        if (part == 7) pd_fill(dc, l, t, R, b, 0xFAF6F2);
        else if (part == 8) { if (st == 2 || st == 3) pd_round(dc, PD_FILL_ROUND, l, t + 2, R, b - 2, 4, 0xE9DDD1); }
        else if (part == 9 || part == 13) pd_fill(dc, l, t, R, b, 0xFAF6F2);
        else if (part == 10) pd_frame(dc, l, t, R, b, TH_CTRL_BORDER);
        else if (part == 14) { if (st == 2) pd_round(dc, PD_FILL_ROUND, l + 2, t, R - 2, b, 4, 0xE9DDD1); }
        else if (part == 15) pd_fill(dc, l, (int)cy, R, (int)cy + 1, TH_CTRL_BORDER);
        else if (part == 16) chev(dc, cx, cy, 3, st == 2 ? dis : fg);
        else if (part == 11) { const u32 k = st == 2 || st == 4 ? dis : TH_CTRL_TEXT; if (st > 2) pd_circle(dc, cx, cy, 3, k); else { pd_line(dc, cx - 4, cy, cx - 1, cy + 4, k); pd_line(dc, cx - 1, cy + 4, cx + 5, cy - 4, k); } }
        return 0;
    case C_TIP: pd_round(dc, PD_FILL_ROUND, l, t, R, b, 4, TH_CTRL_BORDER); pd_round(dc, PD_FILL_ROUND, l + 1, t + 1, R - 1, b - 1, 3, 0xFFFFFF); return 0;
    case C_REBAR: if (part == 1) { for (int y = t + 2; y < b - 2; y += 4) pd_fill(dc, (int)cx - 1, y, (int)cx + 1, y + 2, TH_CTRL_BORDER); } else if (part != 3) pd_fill(dc, l, t, R, b, TH_FACE); return 0;
    case C_TASKDLG: pd_fill(dc, l, t, R, b, part == 8 || part == 14 ? 0xF3EEE9 : 0xFFFFFF); return 0;
    }
    return 0;
}
static int WINAPI DrawThemeBackground(HANDLE t, HDC dc, int part, int st, const RECT *r, const RECT *clip)
{
    if (!cls(t)) return E_HANDLE_;
    if (!r) return E_INVALIDARG_;
    if (!clip) return part_draw(cls(t), dc, part, st, r);
    int (WINAPI *sv)(HDC) = gdi("SaveDC"), (WINAPI *ic)(HDC, int, int, int, int) = gdi("IntersectClipRect"); BOOL (WINAPI *rs)(HDC, int) = gdi("RestoreDC");
    const int s = sv(dc); ic(dc, clip->left, clip->top, clip->right, clip->bottom);
    const int k = part_draw(cls(t), dc, part, st, r);
    rs(dc, s);
    return k;
}
static int WINAPI DrawThemeBackgroundEx(HANDLE t, HDC dc, int part, int st, const RECT *r, const THDRAW *o) { return DrawThemeBackground(t, dc, part, st, r, o && o->flags & 1 ? &o->clip : NULL); }
static u32 text_color(int c, int part, int st)
{
    switch (c) {
    case C_BUTTON: return part == 1 ? st == 4 ? 0xA89C90 : st == 5 ? 0xFFFFFF : TH_CTRL_TEXT : part == 2 || part == 3 ? (st - 1) % 4 == 3 ? 0xA89C90 : TH_CTRL_TEXT : st == 2 && part == 4 ? 0xA89C90 : TH_CTRL_TEXT;
    case C_TAB: return st == 4 ? 0xA89C90 : st == 3 || st == 5 ? TH_CTRL_TEXT : 0x5A4A3E;
    case C_MENU: return (part == 14 && st >= 3) || (part == 8 && st >= 4) ? 0xA89C90 : TH_CTRL_TEXT;
    case C_WINDOW: return st == 2 && part < 7 ? TH_TEXT_INACTIVE : TH_TEXT;
    case C_TEXT: return part == 1 || part == 2 ? 0x7A3C0C : TH_CTRL_TEXT;
    case C_EDIT: case C_COMBO: case C_TOOLBAR: case C_TREE: case C_LIST: return st == 4 ? 0xA89C90 : TH_CTRL_TEXT;
    }
    return TH_CTRL_TEXT;
}
static int WINAPI DrawThemeTextEx(HANDLE t, HDC dc, int part, int st, const wchar *s, int n, DWORD f, RECT *r, const THTEXT *o)
{
    if (!cls(t)) return E_HANDLE_;
    if (!r || !s) return E_INVALIDARG_;
    const COLORREF old = SetTextColor(dc, o && o->flags & 1 ? o->text : px2cref(text_color(cls(t), part, st)));
    const int bm = SetBkMode(dc, 1);
    DrawTextW(dc, s, n, r, f | (o && o->flags & 0x200 ? 0x400u : 0));                               /* DTT_CALCRECT */
    SetBkMode(dc, bm); SetTextColor(dc, old);
    return 0;
}
static int WINAPI DrawThemeText(HANDLE t, HDC dc, int part, int st, const wchar *s, int n, DWORD f, DWORD f2, const RECT *r) { if (!r) return E_INVALIDARG_; RECT q = *r; (void)f2; return DrawThemeTextEx(t, dc, part, st, s, n, f, &q, NULL); }
static int WINAPI GetThemeTextExtent(HANDLE t, HDC dc, int part, int st, const wchar *s, int n, DWORD f, const RECT *b, RECT *o)
{ (void)part; (void)st; if (!cls(t)) return E_HANDLE_; if (!o || !s) return E_INVALIDARG_; RECT q = { 0, 0, 0, 0 }; if (b) q = *b; const int x = q.left, y = q.top; DrawTextW(dc, s, n, &q, f | 0x400); o->left = x; o->top = y; o->right = q.right; o->bottom = q.bottom; return 0; }
static int WINAPI GetThemeTextMetrics(HANDLE t, HDC dc, int p, int s, void *tm) { (void)p; (void)s; BOOL (WINAPI *g)(HDC, void *) = gdi("GetTextMetricsW"); return !cls(t) ? E_HANDLE_ : g(dc, tm) ? 0 : (int)0x80004005; }
static int WINAPI GetThemePartSize(HANDLE t, HDC dc, int part, int st, const RECT *r, int what, SIZE *s)
{
    (void)dc; (void)st;
    const int c = cls(t); int w = 0, h = 0;
    if (!c) return E_HANDLE_;
    if (!s) return E_INVALIDARG_;
    if (c == C_BUTTON && (part == 2 || part == 3)) w = h = 13;
    else if (c == C_SCROLL) w = h = part == 2 || part == 3 ? 17 : SB_SIZE;
    else if (c == C_HEADER && part == 4) { w = 13; h = 7; }
    else if (c == C_TREE) w = h = 16;
    else if (c == C_TRACK) { w = part == 1 ? 1 : part == 2 ? 4 : 18; h = part == 1 ? 4 : part == 2 ? 1 : 18; }
    else if (c == C_SPIN) { w = 15; h = 10; }
    else if (c == C_COMBO && part != 4 && part != 5) { w = 17; h = 20; }
    else if (c == C_WINDOW && part >= 15) { w = 45; h = 29; }
    else if (c == C_STATUS && part == 3) w = h = 13;
    else if (c == C_TOOLBAR && part == 5) { w = 6; h = 16; } else if (c == C_TOOLBAR && part == 6) { w = 16; h = 6; }
    else if (c == C_MENU) { if (part == 11) w = h = 16; else if (part == 12) w = h = 22; else if (part == 13) { w = 3; h = 1; } else if (part == 15) { w = 1; h = 7; } else if (part == 16) w = h = 16; else if (part == 10) w = h = 3; else w = h = 1; }
    else if (c == C_PROGRESS) { w = part == 2 || part == 4 ? 6 : 1; h = part == 2 || part == 4 ? 1 : 6; }
    else if (c == C_REBAR && part == 1) { w = 6; h = 16; }
    else w = h = c == C_BUTTON ? 11 : 3;
    if (what == 2 && r && r->right > r->left) { w = r->right - r->left; h = r->bottom - r->top; }          /* TS_DRAW: as large as it is drawn */
    s->cx = w; s->cy = h;
    return 0;
}
static void insets(int c, int part, RECT *m)                  /* left, right, top, bottom of the content */
{
    int x = 1, y = 1;
    if (c == C_BUTTON && part == 1) x = y = 3; else if (c == C_EDIT || c == C_COMBO) x = y = 2; else if (c == C_TAB && part < 9) { x = 6; y = 2; } else if (c == C_TAB) x = y = 2; else if (c == C_TOOLBAR) x = y = 3; else if (c == C_HEADER) { x = 3; y = 0; }
    else if (c == C_MENU && part == 14) { x = 0; y = 2; } else if (c == C_MENU && part == 11) x = y = 3; else if (c == C_MENU) x = y = 0; else if (c == C_TIP) x = y = 4;
    m->left = m->top = x; m->right = m->bottom = y;           /* MARGINS: cxLeftWidth, cxRightWidth, cyTopHeight, cyBottomHeight */
}
static int WINAPI GetThemeMargins(HANDLE t, HDC dc, int part, int st, int prop, const RECT *r, RECT *m) { (void)dc; (void)st; (void)prop; (void)r; if (!cls(t)) return E_HANDLE_; if (!m) return E_INVALIDARG_; insets(cls(t), part, m); return 0; }
static int WINAPI GetThemeBackgroundContentRect(HANDLE t, HDC dc, int part, int st, const RECT *r, RECT *o) { (void)dc; (void)st; if (!cls(t)) return E_HANDLE_; if (!r || !o) return E_INVALIDARG_; RECT m; insets(cls(t), part, &m); const RECT q = *r; o->left = q.left + m.left; o->right = q.right - m.top; o->top = q.top + m.right; o->bottom = q.bottom - m.bottom; return 0; }
static int WINAPI GetThemeBackgroundExtent(HANDLE t, HDC dc, int part, int st, const RECT *r, RECT *o) { (void)dc; (void)st; if (!cls(t)) return E_HANDLE_; if (!r || !o) return E_INVALIDARG_; RECT m; insets(cls(t), part, &m); const RECT q = *r; o->left = q.left - m.left; o->right = q.right + m.top; o->top = q.top - m.right; o->bottom = q.bottom + m.bottom; return 0; }
static int WINAPI GetThemeBackgroundRegion(HANDLE t, HDC dc, int part, int st, const RECT *r, HRGN *o) { (void)dc; (void)part; (void)st; HRGN (WINAPI *mk)(const RECT *) = gdi("CreateRectRgnIndirect"); if (!cls(t)) return E_HANDLE_; if (!r || !o) return E_INVALIDARG_; *o = mk(r); return *o ? 0 : (int)0x80004005; }
static int WINAPI GetThemeColor(HANDLE t, int part, int st, int prop, COLORREF *o)
{
    const int c = cls(t);
    if (!c) return E_HANDLE_;
    if (!o) return E_INVALIDARG_;
    if (prop == 3803) *o = px2cref(text_color(c, part, st));                                             /* TMT_TEXTCOLOR */
    else if (prop == 3802 || prop == 3821) *o = px2cref(c == C_TAB || c == C_EDIT || c == C_TREE || c == C_LIST || c == C_TIP || c == C_HEADER ? 0xFFFFFF : c == C_MENU ? 0xFAF6F2 : c == C_WINDOW ? TH_BAR : TH_FACE);    /* TMT_FILLCOLOR(HINT) */
    else if (prop == 3801 || prop == 3822) *o = px2cref(TH_CTRL_BORDER);                                  /* TMT_BORDERCOLOR(HINT) */
    else return (int)0x80070490;
    return 0;
}
static int WINAPI no_prop(HANDLE t) { return cls(t) ? (int)0x80070490 : E_HANDLE_; }                    /* E_PROP_ID_UNSUPPORTED: ERROR_NOT_FOUND */
static int WINAPI GetThemeFont(HANDLE t, HDC dc, int part, int st, int prop, LOGFONTW *lf) { (void)dc; (void)st; if (prop != 210) return no_prop(t); if (!cls(t)) return E_HANDLE_; if (cls(t) != C_TEXT || part != 1) return (int)0x80070490; const int r = GetThemeSysFont(t, 805, lf); if (!r) lf->lfHeight = lf->lfHeight * 4 / 3; return r; }
static int WINAPI GetThemeInt(HANDLE t, int part, int st, int prop, int *o) { (void)st; if (!o) return E_INVALIDARG_; if (cls(t) == C_PROGRESS && (prop == 2411 || prop == 2412) && part) { *o = prop == 2411 ? 8 : 0; return 0; } if (cls(t) == C_MENU && prop == 2403) { *o = 1; return 0; } return no_prop(t); }
static int WINAPI GetThemeMetric(HANDLE t, HDC dc, int part, int st, int prop, int *o) { (void)dc; return GetThemeInt(t, part, st, prop, o); }
static int WINAPI GetThemeTransitionDuration(HANDLE t, int part, int a, int b, int prop, DWORD *o) { (void)part; (void)a; (void)b; (void)prop; if (!cls(t)) return E_HANDLE_; if (o) *o = 0; return 0; }
static BOOL WINAPI IsThemePartDefined(HANDLE t, int part, int st) { return cls(t) && part > 0 && part < 40 && st == 0; }
static BOOL WINAPI IsThemeBackgroundPartiallyTransparent(HANDLE t, int part, int st) { (void)st; const int c = cls(t); return c && !(c == C_TAB && part >= 9) && !(c == C_MENU && (part == 7 || part == 9)); }     /* round corners */
static BOOL WINAPI IsThemeActive(void) { return TRUE; }
static int WINAPI DrawThemeIcon(HANDLE t, HDC dc, int part, int st, const RECT *r, HANDLE il, int i) { (void)part; (void)st; BOOL (WINAPI *d)(HANDLE, int, HDC, int, int, UINT) = (void *)find_export(find_dll("comctl32.dll"), "ImageList_Draw"); if (!cls(t)) return E_HANDLE_; if (!r || !d) return E_INVALIDARG_; return d(il, i, dc, r->left, r->top, 1) ? 0 : (int)0x80004005; }
static int WINAPI DrawThemeEdge(HANDLE t, HDC dc, int part, int st, const RECT *r, UINT e, UINT f, RECT *o) { (void)part; (void)st; BOOL (WINAPI *d)(HDC, RECT *, UINT, UINT) = usr("DrawEdge"); if (!cls(t)) return E_HANDLE_; if (!r) return E_INVALIDARG_; RECT q = *r; d(dc, &q, e, f); if (o) *o = q; return 0; }
static int WINAPI HitTestThemeBackground(HANDLE t, HDC dc, int part, int st, DWORD f, const RECT *r, HRGN g, POINT p, WORD *o)
{ (void)dc; (void)part; (void)st; (void)g; if (!cls(t)) return E_HANDLE_; if (!r || !o) return E_INVALIDARG_; if (p.x < r->left || p.x >= r->right || p.y < r->top || p.y >= r->bottom) { *o = 0; return 0; } const int k = f & 0xE ? 4 : 0, x = p.x < r->left + k ? 0 : p.x >= r->right - k ? 2 : 1, y = p.y < r->top + k ? 0 : p.y >= r->bottom - k ? 2 : 1; static const BYTE ht[3][3] = { { 13, 12, 14 }, { 10, 1, 11 }, { 16, 15, 17 } }; *o = ht[y][x]; return 0; }
static int WINAPI GetCurrentThemeName(wchar *f, int nf, wchar *c, int nc, wchar *s, int ns) { if (f && nf) wcpy(f, (const wchar *)L"Portals", nf); if (c && nc) wcpy(c, (const wchar *)L"NormalColor", nc); if (s && ns) wcpy(s, (const wchar *)L"NormalSize", ns); return 0; }

static int WINAPI EnableThemeDialogTexture(HWND h, DWORD f) { (void)f; return IsWindow(h) ? 0 : E_HANDLE_; }
static int WINAPI SetWindowTheme(HWND h, const wchar *a, const wchar *b) { (void)a; (void)b; return IsWindow(h) ? 0 : E_HANDLE_; }      /* accepted: the controls have one look */
/* the parent paints its background into the child's DC */
static int WINAPI DrawThemeParentBackground(HWND h, HDC dc, const RECT *r)
{
    (void)r;
    HWND p = GetParent(h);
    if (!p) return E_HANDLE_;
    POINT o = { 0, 0 }, old;
    SYS(NtMapPoints, h, p, &o, 1);
    BOOL (WINAPI *org)(HDC, int, int, POINT *) = gdi("OffsetViewportOrgEx"), (WINAPI *set)(HDC, int, int, POINT *) = gdi("SetViewportOrgEx");
    org(dc, -o.x, -o.y, &old);
    send_msg(p, WM_ERASEBKGND, (WPARAM)dc, 0);
    send_msg(p, 0x318, (WPARAM)dc, 4);                     /* WM_PRINTCLIENT, PRF_CLIENT */
    set(dc, old.x, old.y, NULL);
    return 0;
}
static int WINAPI DrawThemeParentBackgroundEx(HWND h, HDC dc, DWORD f, const RECT *r) { (void)f; return DrawThemeParentBackground(h, dc, r); }

/* ==== buffered painting: a DIB section of the rectangle's size =================================================== */
typedef struct { u32 magic; HDC to, dc; HBITMAP bmp; HGDIOBJ old; u32 *px; RECT r; int noclient; BYTE alpha; int blend; } bpaint;
static HANDLE WINAPI BeginBufferedPaint(HDC to, const RECT *r, int fmt, const BPPARAM *pp, HDC *out)
{
    (void)fmt;
    if (out) *out = NULL;
    if (!to || !r || !out || r->right <= r->left || r->bottom <= r->top) { set_err(87); return NULL; }
    bpaint *b = proc_alloc(sizeof *b);
    if (!b) return NULL;
    memset(b, 0, sizeof *b);
    b->magic = 0x54505542; b->to = to; b->r = *r; b->noclient = pp && (pp->flags & 2);
    if (pp && pp->bf) { b->blend = 1; b->alpha = (BYTE)(*pp->bf >> 16); }
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = r->right - r->left; bi.bmiHeader.biHeight = -(r->bottom - r->top); bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    HBITMAP (WINAPI *cds)(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD) = gdi("CreateDIBSection");
    HDC (WINAPI *ccdc)(HDC) = gdi("CreateCompatibleDC");
    BOOL (WINAPI *org)(HDC, int, int, POINT *) = gdi("SetViewportOrgEx"), (WINAPI *del)(HDC) = gdi("DeleteDC");
    b->bmp = cds(NULL, &bi, 0, (void **)&b->px, NULL, 0);
    b->dc = ccdc(to);
    if (!b->bmp || !b->dc) { if (b->dc) del(b->dc); proc_free(b); set_err(8); return NULL; }
    b->old = SelectObject(b->dc, b->bmp);
    SelectObject(b->dc, (HGDIOBJ)SYS(NtObjInfo, 1, to, 6));                 /* the font */
    SetTextColor(b->dc, GetTextColor(to)); SetBkColor(b->dc, GetBkColor(to));
    org(b->dc, -r->left, -r->top, NULL);
    *out = b->dc;
    return (void *)b;
}
static bpaint *bp(HANDLE h) { bpaint *b = (void *)h; return b && proc_owns(b) && b->magic == 0x54505542 ? b : NULL; }
static int WINAPI EndBufferedPaint(HANDLE h, BOOL update)
{
    bpaint *b = bp(h);
    if (!b) return E_INVALIDARG_;
    const int w = b->r.right - b->r.left, ht = b->r.bottom - b->r.top;
    BOOL (WINAPI *blt)(HDC, int, int, int, int, HDC, int, int, DWORD) = gdi("BitBlt"), (WINAPI *ab)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD) = gdi("GdiAlphaBlend");
    BOOL (WINAPI *del)(HDC) = gdi("DeleteDC"), (WINAPI *delo)(HGDIOBJ) = gdi("DeleteObject");
    if (update) { if (b->blend) ab(b->to, b->r.left, b->r.top, w, ht, b->dc, b->r.left, b->r.top, w, ht, 0x01000000u | (u32)b->alpha << 16); else blt(b->to, b->r.left, b->r.top, w, ht, b->dc, b->r.left, b->r.top, 0xCC0020); }
    SelectObject(b->dc, b->old);
    del(b->dc); delo(b->bmp);
    b->magic = 0;
    proc_free(b);
    return 0;
}
static int WINAPI GetBufferedPaintBits(HANDLE h, u32 **px, int *row) { bpaint *b = bp(h); if (!b || !px || !row) return E_INVALIDARG_; *px = b->px; *row = b->r.right - b->r.left; return 0; }
static HDC WINAPI GetBufferedPaintDC(HANDLE h) { bpaint *b = bp(h); return b ? b->dc : NULL; }
static HDC WINAPI GetBufferedPaintTargetDC(HANDLE h) { bpaint *b = bp(h); return b ? b->to : NULL; }
static int WINAPI GetBufferedPaintTargetRect(HANDLE h, RECT *r) { bpaint *b = bp(h); if (!b || !r) return E_INVALIDARG_; *r = b->r; return 0; }
static void each(bpaint *b, const RECT *r, int set, u32 v)
{
    const int w = b->r.right - b->r.left, h = b->r.bottom - b->r.top;
    RECT q = { 0, 0, w, h };
    if (r) { q.left = r->left - b->r.left; q.top = r->top - b->r.top; q.right = r->right - b->r.left; q.bottom = r->bottom - b->r.top; }
    for (int y = q.top < 0 ? 0 : q.top; y < q.bottom && y < h; y++) for (int x = q.left < 0 ? 0 : q.left; x < q.right && x < w; x++) { u32 *p = &b->px[y * w + x]; *p = set ? (*p & 0xFFFFFF) | v << 24 : 0; }
}
static int WINAPI BufferedPaintClear(HANDLE h, const RECT *r) { bpaint *b = bp(h); if (!b) return E_INVALIDARG_; each(b, r, 0, 0); return 0; }
static int WINAPI BufferedPaintSetAlpha(HANDLE h, const RECT *r, BYTE a) { bpaint *b = bp(h); if (!b) return E_INVALIDARG_; each(b, r, 1, a); return 0; }

/* DefDlgProc's and programs' ordinals: dark mode switches of Windows 10+, by number only (oleaut32's table asks here) */
const char *uxtheme_ordinal_name(u16 o);
const char *uxtheme_ordinal_name(u16 o) { return o == 47 ? "DrawThemeBackgroundEx" : NULL; }

#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const export_t ux[] = {
    E(IsThemeActive), S("IsAppThemed", IsThemeActive), S("IsCompositionActive", ok), E(OpenThemeData), E(OpenThemeDataEx), S("OpenThemeDataForDpi", OpenThemeDataEx), E(GetWindowTheme),
    E(CloseThemeData), E(DrawThemeBackground), E(DrawThemeBackgroundEx), E(DrawThemeText), E(DrawThemeTextEx), E(DrawThemeEdge), E(DrawThemeIcon),
    E(GetThemeBackgroundContentRect), E(GetThemeBackgroundExtent), E(GetThemeBackgroundRegion), E(GetThemePartSize), E(GetThemeTextExtent), E(GetThemeTextMetrics),
    S("GetThemeBool", no_prop), E(GetThemeColor), S("GetThemeEnumValue", no_prop), E(GetThemeInt), S("GetThemeIntList", no_prop), E(GetThemeFont), E(GetThemeMargins),
    E(GetThemeMetric), S("GetThemePosition", no_prop), S("GetThemePropertyOrigin", no_prop), S("GetThemeRect", no_prop), S("GetThemeString", no_prop), S("GetThemeStream", no_prop), S("GetThemeBitmap", no_prop),
    E(GetThemeTransitionDuration), S("GetThemeFilename", no_prop), S("GetThemeSysString", no_prop), S("GetThemeSysBool", off), S("GetThemeSysInt", no_prop), E(HitTestThemeBackground),
    E(IsThemePartDefined), E(IsThemeBackgroundPartiallyTransparent), S("IsThemeDialogTextureEnabled", off), S("EnableTheming", ok), S("SetThemeAppProperties", ok), S("SetWindowThemeAttribute", ok),
    E(GetThemeAppProperties), E(GetCurrentThemeName), E(GetThemeSysColor), E(GetThemeSysColorBrush), E(GetThemeSysSize), E(GetThemeSysFont), E(EnableThemeDialogTexture), E(SetWindowTheme), E(DrawThemeParentBackground), E(DrawThemeParentBackgroundEx),
    S("BufferedPaintInit", ok), S("BufferedPaintUnInit", ok), E(BeginBufferedPaint), E(EndBufferedPaint), E(GetBufferedPaintBits), E(GetBufferedPaintDC), E(GetBufferedPaintTargetDC), E(GetBufferedPaintTargetRect), E(BufferedPaintClear), E(BufferedPaintSetAlpha),
    S("BufferedPaintRenderAnimation", off), S("BufferedPaintStopAllAnimations", ok), S("BeginBufferedAnimation", no_anim), S("EndBufferedAnimation", bad_handle), S("BeginPanningFeedback", off), S("EndPanningFeedback", off), S("UpdatePanningFeedback", off),
    { NULL, NULL }
};
USER_DLL(uxtheme, "uxtheme.dll", ux);
