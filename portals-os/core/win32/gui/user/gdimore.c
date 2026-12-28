/*
 * gdimore.c - functions of gdi32 and user32 that ordinary programs (Tk, 7-Zip...) call
 * besides the common ones: arcs and pies, paths, regions as a whole, palettes (the screen has none),
 * SetParent, GetWindowPlacement, CreateIconIndirect, DrawFrameControl, (keyboard layouts: win32/nls/user/keys.c);
 * and small imm32, winspool, setupapi and cfgmgr32: no input method, no printer, no device lists.
 *
 * Regions, mapping modes and transforms are in gdix.c.
 */
#include "u.h"
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
int WINAPI FrameRect(HDC dc, const RECT *r, HBRUSH b);
BOOL WINAPI DrawEdge(HDC dc, RECT *r, UINT edge, UINT flags);
static void *u32f(const char *n) { return find_export(find_dll("user32.dll"), n); }
static void *g32(const char *n) { return find_export(find_dll("gdi32.dll"), n); }
#define G(name, ...) static __typeof__(__VA_ARGS__) name##_; if (!name##_) name##_ = (__VA_ARGS__)g32(#name)
#define W(name, ...) static __typeof__(__VA_ARGS__) name##_; if (!name##_) name##_ = (__VA_ARGS__)u32f(#name)
typedef BOOL (WINAPI *poly_fn)(HDC, const POINT *, int);
typedef BOOL (WINAPI *move_fn)(HDC, int, int, POINT *);

/* ==== paths ==================================================================== */
typedef struct { HDC dc; int rec, n, cap, nf; POINT *p; int fig[256]; u8 closed[256]; POINT cur; int have; } path;     /* fig[i]: the first point of figure i */
static path paths[16];
static ulock_t pl;
static path *path_of(HDC dc, int make)
{
    path *f = NULL;
    for (int i = 0; i < 16; i++) { if (paths[i].dc == dc) return &paths[i]; if (!paths[i].dc && !f) f = &paths[i]; }
    if (!make || !f) return NULL;
    f->dc = dc;
    return f;
}
static void path_free(path *p) { proc_free(p->p); memset(p, 0, sizeof *p); }
static void put(path *p, POINT q)
{
    if (p->n == p->cap) { int c = p->cap ? p->cap * 2 : 64; POINT *t = proc_realloc(p->p, (size_t)c * sizeof *t); if (!t) return; p->p = t; p->cap = c; }
    p->p[p->n++] = q;
}
static void figure(path *p) { if (p->nf && p->fig[p->nf - 1] == p->n) p->nf--; if (p->nf < 255) { p->closed[p->nf] = 0; p->fig[p->nf++] = p->n; } }
/* op 0: move, 1: lines from the current point, 2: a polyline of its own, 3: a polygon. 1 = recorded */
int gdi_path_add(HDC dc, int op, const POINT *q, int n)
{
    static volatile int any;
    if (op == -1) { any = 1; return 0; }
    if (!any || n < 1 || !q) return 0;
    ulock(&pl);
    path *p = path_of(dc, 0);
    int r = p && p->rec;
    if (r) {
        if (op == 0) { p->cur = q[0]; p->have = 0; }
        else {
            if (op >= 2 || !p->have) { figure(p); if (op == 1) put(p, p->cur); }
            for (int i = 0; i < n; i++) put(p, q[i]);
            p->cur = q[n - 1]; p->have = op == 1;
            if (op == 3) p->closed[p->nf - 1] = 1;
        }
    }
    uunlock(&pl);
    return r && op;
}
static BOOL WINAPI BeginPath(HDC dc)
{
    POINT c = { 0, 0 };
    G(GetCurrentPositionEx, BOOL (WINAPI *)(HDC, POINT *));
    GetCurrentPositionEx_(dc, &c);
    gdi_path_add(dc, -1, NULL, 0);
    ulock(&pl);
    path *p = path_of(dc, 0);
    if (p) path_free(p);
    p = path_of(dc, 1);
    if (p) { p->rec = 1; p->cur = c; }
    uunlock(&pl);
    return p != NULL;
}
static BOOL WINAPI EndPath(HDC dc) { ulock(&pl); path *p = path_of(dc, 0); BOOL r = p && p->rec; if (r) p->rec = 0; uunlock(&pl); if (!r) set_err(1003); return r; }
static BOOL WINAPI AbortPath(HDC dc) { ulock(&pl); path *p = path_of(dc, 0); if (p) path_free(p); uunlock(&pl); return TRUE; }
static BOOL WINAPI CloseFigure(HDC dc) { ulock(&pl); path *p = path_of(dc, 0); BOOL r = p && p->rec; if (r && p->nf) { p->closed[p->nf - 1] = 1; p->have = 0; } uunlock(&pl); return r; }
static BOOL draw_path(HDC dc, int fill, int stroke)
{
    path t;
    ulock(&pl);
    path *p = path_of(dc, 0);
    if (!p || p->rec) { uunlock(&pl); set_err(1003); return FALSE; }      /* ERROR_CAN_NOT_COMPLETE */
    t = *p;
    memset(p, 0, sizeof *p);
    uunlock(&pl);
    G(Polygon, poly_fn); G(Polyline, poly_fn);
    HGDIOBJ old = fill && stroke ? NULL : SelectObject(dc, GetStockObject(fill ? 8 : 5));       /* NULL_PEN, NULL_BRUSH */
    for (int i = 0; i < t.nf; i++) {
        int a = t.fig[i], n = (i + 1 < t.nf ? t.fig[i + 1] : t.n) - a;
        if (n < 2) continue;
        if (fill || t.closed[i]) Polygon_(dc, t.p + a, n); else Polyline_(dc, t.p + a, n);
    }
    if (old) SelectObject(dc, old);
    proc_free(t.p);
    return TRUE;
}
/* PathToRegion, SelectClipPath (gdix.c): the finished path leaves the DC. The counts of the figures' points are allocated too */
int gdi_path_take(HDC dc, POINT **pp, int **cnts, int *n)
{
    ulock(&pl);
    path *p = path_of(dc, 0);
    path t;
    const int ok = p && !p->rec;
    if (ok) { t = *p; memset(p, 0, sizeof *p); }
    uunlock(&pl);
    if (!ok) return 0;
    int *c = proc_alloc((size_t)(t.nf + 1) * sizeof *c);
    if (!c) { proc_free(t.p); return 0; }
    for (int i = 0; i < t.nf; i++) c[i] = (i + 1 < t.nf ? t.fig[i + 1] : t.n) - t.fig[i];
    *pp = t.p; *cnts = c; *n = t.nf;
    return 1;
}
static BOOL WINAPI StrokePath(HDC dc) { return draw_path(dc, 0, 1); }
static BOOL WINAPI FillPath(HDC dc) { return draw_path(dc, 1, 0); }
static BOOL WINAPI StrokeAndFillPath(HDC dc) { return draw_path(dc, 1, 1); }

/* ==== arcs ======================================================================= */
/* sine and cosine by series: enough for pixels */
static double sn(double x) { double r = x, t = x; for (int i = 1; i < 14; i++) { t = -t * x * x / ((2 * i) * (2 * i + 1)); r += t; } return r; }
#define PI 3.14159265358979323846
static double cs(double x) { return sn(PI / 2 - x); }
static double angle(double y, double x)                    /* atan2 by bisection of the turn */
{
    double lo, hi;
    if (x == 0 && y == 0) return 0;
    lo = y >= 0 ? 0 : -PI; hi = y >= 0 ? PI : 0;
    for (int i = 0; i < 40; i++) { double m = (lo + hi) / 2, c = cs(m) * y - sn(m) * x; if (c > 0) lo = m; else hi = m; }
    return (lo + hi) / 2;
}
static int iround(double v) { return (int)(v < 0 ? v - 0.5 : v + 0.5); }
static BOOL arc(HDC dc, int l, int t, int r, int b, int x1, int y1, int x2, int y2, int kind)          /* 0 arc, 1 chord, 2 pie; counter-clockwise from 1 to 2 */
{
    double cx = (l + r - 1) / 2.0, cy = (t + b - 1) / 2.0, rx = (r - l - 1) / 2.0, ry = (b - t - 1) / 2.0;
    if (rx < 0.5 || ry < 0.5) return TRUE;
    double a1 = angle(-(y1 - cy) / ry, (x1 - cx) / rx), a2 = angle(-(y2 - cy) / ry, (x2 - cx) / rx);
    if (a2 <= a1 + 1e-6) a2 += 2 * PI;
    int n = 8 + (int)((a2 - a1) * (rx > ry ? rx : ry) / 3);
    if (n > 500) n = 500;
    POINT *p = proc_alloc((size_t)(n + 3) * sizeof *p);
    if (!p) return FALSE;
    for (int i = 0; i <= n; i++) { double a = a1 + (a2 - a1) * i / n; while (a > PI) a -= 2 * PI; p[i].x = iround(cx + rx * cs(a)); p[i].y = iround(cy - ry * sn(a)); }
    int k = n + 1;
    if (kind == 2) { p[k].x = iround(cx); p[k++].y = iround(cy); }
    G(Polygon, poly_fn); G(Polyline, poly_fn);
    BOOL ok = kind ? Polygon_(dc, p, k) : Polyline_(dc, p, k);
    proc_free(p);
    return ok;
}
static BOOL WINAPI Arc(HDC dc, int l, int t, int r, int b, int x1, int y1, int x2, int y2) { return arc(dc, l, t, r, b, x1, y1, x2, y2, 0); }
static BOOL WINAPI Chord(HDC dc, int l, int t, int r, int b, int x1, int y1, int x2, int y2) { return arc(dc, l, t, r, b, x1, y1, x2, y2, 1); }
static BOOL WINAPI Pie(HDC dc, int l, int t, int r, int b, int x1, int y1, int x2, int y2) { return arc(dc, l, t, r, b, x1, y1, x2, y2, 2); }
static BOOL WINAPI PolyBezierTo(HDC dc, const POINT *q, DWORD n)
{
    POINT c, o[17];
    G(GetCurrentPositionEx, BOOL (WINAPI *)(HDC, POINT *)); G(PolylineTo, BOOL (WINAPI *)(HDC, const POINT *, DWORD));
    GetCurrentPositionEx_(dc, &c);
    for (DWORD i = 0; i + 3 <= n; i += 3) {
        for (int k = 1; k <= 16; k++) {
            double t = k / 16.0, u = 1 - t, a = u * u * u, b = 3 * u * u * t, d = 3 * u * t * t, e = t * t * t;
            o[k - 1].x = iround(a * c.x + b * q[i].x + d * q[i + 1].x + e * q[i + 2].x);
            o[k - 1].y = iround(a * c.y + b * q[i].y + d * q[i + 1].y + e * q[i + 2].y);
        }
        PolylineTo_(dc, o, 16);
        c = q[i + 2];
    }
    return TRUE;
}
static BOOL WINAPI PolyBezier(HDC dc, const POINT *q, DWORD n)
{
    POINT old;
    G(MoveToEx, move_fn);
    if (n < 4) { set_err(87); return FALSE; }
    MoveToEx_(dc, q[0].x, q[0].y, &old);
    PolyBezierTo(dc, q + 1, n - 1);
    MoveToEx_(dc, old.x, old.y, NULL);
    return TRUE;
}

/* ==== palettes: every colour is there ============================================== */
static HANDLE WINAPI CreatePalette(const void *lp) { (void)lp; return GetStockObject(15); }                       /* DEFAULT_PALETTE */
static HANDLE WINAPI CreateHalftonePalette(HDC dc) { (void)dc; return GetStockObject(15); }
static HANDLE WINAPI SelectPalette(HDC dc, HANDLE p, BOOL bg) { (void)dc; (void)p; (void)bg; return GetStockObject(15); }
static UINT WINAPI zero(void) { return 0; }
static BOOL WINAPI yes(void) { return TRUE; }
static BOOL WINAPI no(void) { set_err(50); return FALSE; }
static COLORREF WINAPI GetNearestColor(HDC dc, COLORREF c) { (void)dc; return c & 0xFFFFFF; }

/* ==== odds and ends of gdi32 ========================================================= */
static int WINAPI GetTextFaceA(HDC dc, int n, char *o)
{
    wchar w[64];
    G(GetTextFaceW, int (WINAPI *)(HDC, int, wchar *));
    GetTextFaceW_(dc, 64, w);
    char b[200];
    size_t k = utf16_to_utf8(w, wcslen(w), b, sizeof b - 1);
    b[k] = 0;
    if (!o) return (int)k + 1;
    fmt_snprintf(o, (size_t)n, "%s", b);
    return (int)strlen(o) + 1;
}
static BOOL WINAPI GetCharWidthA(HDC dc, UINT a, UINT b, int *o) { G(GetCharWidth32W, BOOL (WINAPI *)(HDC, UINT, UINT, int *)); return GetCharWidth32W_(dc, a, b, o); }
static int WINAPI GetTextCharset(HDC dc) { (void)dc; return 0; }
static BOOL WINAPI TranslateCharsetInfo(DWORD *src, DWORD *ci, DWORD fl)                                            /* CHARSETINFO: charset, code page, FONTSIGNATURE */
{
    static const struct { u8 cs; u16 cp; u8 bit; } t[] = { { 0, 1252, 0 }, { 238, 1250, 1 }, { 204, 1251, 2 }, { 161, 1253, 3 }, { 162, 1254, 4 }, { 177, 1255, 5 }, { 178, 1256, 6 }, { 186, 1257, 7 }, { 128, 932, 17 }, { 134, 936, 18 }, { 129, 949, 19 }, { 136, 950, 20 } };
    if (!ci) return FALSE;
    DWORD v = (DWORD)(uptr)src;
    if (fl == 2 && v == 65001) v = 1252;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (fl == 1 ? t[i].cs == v : fl == 2 ? t[i].cp == v : fl == 3 ? (src[0] >> t[i].bit) & 1 : 0) { memset(ci, 0, 32); ci[0] = t[i].cs; ci[1] = t[i].cp; ci[6] = 1u << t[i].bit; return TRUE; }
    set_err(87);
    return FALSE;
}
static int WINAPI sp_error(void) { set_err(50); return -1; }                                                      /* no printers */
static HBITMAP WINAPI CreateDIBitmap(HDC dc, const BITMAPINFOHEADER *bh, DWORD init, const void *bits, const BITMAPINFO *bi, UINT usage)
{
    if (!bh) return NULL;
    G(CreateCompatibleBitmap, HBITMAP (WINAPI *)(HDC, int, int)); G(SetDIBits, int (WINAPI *)(HDC, HBITMAP, UINT, UINT, const void *, const BITMAPINFO *, UINT));
    int h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight;
    HBITMAP b = CreateCompatibleBitmap_(dc, bh->biWidth, h);
    if (b && (init & 4) && bits && bi) SetDIBits_(dc, b, 0, (UINT)h, bits, bi, usage);                             /* CBM_INIT */
    return b;
}

/* ==== user32 ========================================================================== */
static HWND WINAPI SetParent(HWND h, HWND p)
{
    HWND r = (HWND)SYS(NtSetLong, h, KA((s64)GWLP_PORTALS_PARENT), p, 8, 1);
    if (!r) set_err(1400);
    return r;
}
typedef struct { UINT length, flags, show; POINT min, max; RECT normal; } WNDPL;
static BOOL WINAPI GetWindowPlacement(HWND h, WNDPL *p)
{
    W(GetWindowRect, BOOL (WINAPI *)(HWND, RECT *)); W(IsIconic, BOOL (WINAPI *)(HWND)); W(IsZoomed, BOOL (WINAPI *)(HWND)); W(MapWindowPoints, int (WINAPI *)(HWND, HWND, POINT *, UINT)); W(GetWindowLongW, LONG (WINAPI *)(HWND, int));
    if (!p) return FALSE;
    RECT r;
    if (!GetWindowRect_(h, &r)) return FALSE;
    p->length = sizeof *p; p->flags = 0;
    p->show = IsIconic_(h) ? 2 : IsZoomed_(h) ? 3 : 1;
    p->min.x = p->min.y = p->max.x = p->max.y = -1;
    W(GetParent, HWND (WINAPI *)(HWND));
    if (GetWindowLongW_(h, -16) & 0x40000000) MapWindowPoints_(NULL, GetParent_(h), (POINT *)&r, 2);
    p->normal = r;
    return TRUE;
}
static BOOL WINAPI SetWindowPlacement(HWND h, const WNDPL *p)
{
    W(SetWindowPos, BOOL (WINAPI *)(HWND, HWND, int, int, int, int, UINT)); W(ShowWindow, BOOL (WINAPI *)(HWND, int));
    if (!p) return FALSE;
    if (!SetWindowPos_(h, NULL, p->normal.left, p->normal.top, p->normal.right - p->normal.left, p->normal.bottom - p->normal.top, 0x14)) return FALSE;        /* SWP_NOZORDER | SWP_NOACTIVATE */
    ShowWindow_(h, (int)p->show);
    return TRUE;
}
typedef struct { BOOL icon; DWORD x, y; HBITMAP mask, color; } ICONINFO_;
static HICON WINAPI CreateIconIndirect(const ICONINFO_ *ii)
{
    BITMAP bm;
    HBITMAP main = ii ? ii->color ? ii->color : ii->mask : NULL;
    if (!main || GetObjectW(main, sizeof bm, &bm) != sizeof bm) { set_err(87); return NULL; }
    int w = bm.bmWidth, h = ii->color ? bm.bmHeight : bm.bmHeight / 2, mrow = (w + 31) / 32 * 4;
    size_t n = 4 + 40 + (size_t)w * h * 4 + (size_t)mrow * h;
    u8 *d = proc_alloc(n);
    u32 *m = proc_alloc((size_t)w * h * 8 + 16);
    HICON r = NULL;
    if (d && m) {
        memset(d, 0, n);
        ((u16 *)d)[0] = (u16)ii->x; ((u16 *)d)[1] = (u16)ii->y;
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        G(GetDIBits, int (WINAPI *)(HDC, HBITMAP, UINT, UINT, void *, BITMAPINFO *, UINT));
        HDC dc = GetDC(NULL);
        u32 *px = (u32 *)(d + 44);
        int two = !ii->color;                              /* no colour bitmap: the mask holds AND above XOR */
        if (two) { bi.bmiHeader.biHeight = 2 * h; GetDIBits_(dc, ii->mask, 0, (UINT)(2 * h), m, &bi, 0); memcpy(px, m, (size_t)w * h * 4); memmove(m, m + (size_t)w * h, (size_t)w * h * 4); }
        else { GetDIBits_(dc, ii->color, 0, (UINT)h, px, &bi, 0); if (ii->mask) GetDIBits_(dc, ii->mask, 0, (UINT)h, m, &bi, 0); else memset(m, 0, (size_t)w * h * 4); }
        ReleaseDC(NULL, dc);
        int alpha = 0;
        for (int i = 0; i < w * h; i++) if (px[i] >> 24) alpha = 1;
        for (int i = 0; i < w * h; i++) { int hidden = (m[i] & 0xFFFFFF) != 0; if (!alpha) px[i] = hidden ? 0 : px[i] | 0xFF000000u; }       /* the decoder takes the alpha channel */
        memcpy(d + 4, &bi.bmiHeader, 40);
        ((BITMAPINFOHEADER *)(d + 4))->biHeight = 2 * h;
        W(CreateIconFromResourceEx, HICON (WINAPI *)(const u8 *, DWORD, BOOL, DWORD, int, int, UINT));
        r = CreateIconFromResourceEx_(ii->icon ? d + 4 : d, (DWORD)(ii->icon ? n - 4 : n), ii->icon, 0x30000, 0, 0, 0);
    }
    proc_free(d); proc_free(m);
    return r;
}
static BOOL WINAPI DrawFrameControl(HDC dc, RECT *rc, UINT type, UINT st)
{
    if (!rc) return FALSE;
    RECT r = *rc;
    int w = r.right - r.left, h = r.bottom - r.top;
    HBRUSH black = GetStockObject(4), old;
    HGDIOBJ oldp;
    G(Polygon, poly_fn); G(Ellipse, BOOL (WINAPI *)(HDC, int, int, int, int));
    if (type == 4 && (st & 0x1F) != 0x10 && ((st & 0x1F) == 4 || (st & 0x1F) < 2)) {          /* a radio button or check box */
        int s = w < h ? w : h, x = r.left + (w - s) / 2, y = r.top + (h - s) / 2;
        RECT q = { x, y, x + s, y + s };
        int radio = (st & 0x1F) == 4;
        old = SelectObject(dc, GetStockObject(st & 0x300 ? 1 : 0));
        oldp = SelectObject(dc, GetStockObject(7));
        if (radio) Ellipse_(dc, q.left, q.top, q.right, q.bottom); else { FillRect(dc, &q, GetStockObject(st & 0x300 ? 1 : 0)); FrameRect(dc, &q, black); }
        if (st & 0x400) {
            SelectObject(dc, black);
            if (radio) Ellipse_(dc, x + s / 4, y + s / 4, x + s - s / 4, y + s - s / 4);
            else { POINT p[6] = { { x + s / 5, y + s / 2 }, { x + 2 * s / 5, y + 7 * s / 10 }, { x + 4 * s / 5, y + s / 4 }, { x + 4 * s / 5, y + s / 4 + 2 }, { x + 2 * s / 5, y + 7 * s / 10 + 2 }, { x + s / 5, y + s / 2 + 2 } }; Polygon_(dc, p, 6); }
        }
        SelectObject(dc, old); SelectObject(dc, oldp);
        return TRUE;
    }
    FillRect(dc, &r, GetSysColorBrush(15));
    DrawEdge(dc, &r, st & 0x200 ? 10 : 5, 15);             /* EDGE_SUNKEN, EDGE_RAISED; BF_RECT */
    if (type == 3 || type == 1 || type == 2) {             /* scroll arrows, caption buttons, menu glyphs */
        int s = (w < h ? w : h) / 4, x = r.left + w / 2, y = r.top + h / 2, k = (int)(st & 0xFF);
        if (s < 2) s = 2;
        POINT up[3] = { { x - s, y + s / 2 }, { x + s, y + s / 2 }, { x, y - s / 2 } }, dn[3] = { { x - s, y - s / 2 }, { x + s, y - s / 2 }, { x, y + s / 2 } };
        POINT lf[3] = { { x + s / 2, y - s }, { x + s / 2, y + s }, { x - s / 2, y } }, rg[3] = { { x - s / 2, y - s }, { x - s / 2, y + s }, { x + s / 2, y } };
        old = SelectObject(dc, black); oldp = SelectObject(dc, GetStockObject(7));
        if (type == 3) Polygon_(dc, k == 0 ? up : k == 2 ? lf : k == 3 ? rg : dn, 3);
        else if (type == 2) Polygon_(dc, rg, 3);
        else { RECT q = { x - s, k == 1 ? y + s - 1 : y - s, x + s, y + s }; if (k == 1) FillRect(dc, &q, black); else FrameRect(dc, &q, black); }
        SelectObject(dc, old); SelectObject(dc, oldp);
    }
    return TRUE;
}
static char *WINAPI CharPrevExA(u16 cp, const char *st, const char *s, DWORD f) { (void)f; if (s <= st) return (char *)st; s--; if (cp == 65001 || cp <= 1) while (s > st && ((u8)*s & 0xC0) == 0x80) s--; return (char *)s; }
static char *WINAPI CharNextExA(u16 cp, const char *s, DWORD f) { (void)f; if (*s) { s++; if (cp == 65001 || cp <= 1) while (((u8)*s & 0xC0) == 0x80) s++; } return (char *)s; }
static HANDLE WINAPI GetProcessWindowStation(void) { return (HANDLE)0x5C; }
static HANDLE WINAPI GetThreadDesktop(DWORD t) { (void)t; return (HANDLE)0x60; }
static BOOL WINAPI GetUserObjectInformationW(HANDLE h, int idx, void *b, DWORD n, DWORD *need)
{
    if (idx == 1) { if (need) *need = 12; if (n < 12) { set_err(122); return FALSE; } memset(b, 0, 12); ((DWORD *)b)[2] = 1; return TRUE; }       /* UOI_FLAGS: WSF_VISIBLE */
    const char *s = idx == 2 ? h == (HANDLE)0x60 ? "Default" : "WinSta0" : idx == 3 ? h == (HANDLE)0x60 ? "Desktop" : "WindowStation" : NULL;
    if (!s) { set_err(87); return FALSE; }
    DWORD k = (DWORD)(strlen(s) + 1) * 2;
    if (need) *need = k;
    if (n < k) { set_err(122); return FALSE; }
    for (DWORD i = 0; i < k / 2; i++) ((wchar *)b)[i] = (u8)s[i];
    return TRUE;
}
static HWND WINAPI GetLastActivePopup(HWND h) { return h; }
static DWORD WINAPI WaitForInputIdle(HANDLE p, DWORD ms) { (void)p; sys_sleep(ms < 200 ? ms : 200); return 0; }
static HCURSOR WINAPI LoadCursorFromFileW(const wchar *f) { W(LoadImageW, HANDLE (WINAPI *)(HINSTANCE, const wchar *, UINT, int, int, UINT)); return (HCURSOR)LoadImageW_(NULL, f, 2, 0, 0, 0x10); }
static HCURSOR WINAPI LoadCursorFromFileA(const char *f) { wchar w[300]; w[utf8_to_utf16(f, strlen(f), w, 299)] = 0; return LoadCursorFromFileW(w); }
static HANDLE WINAPI SetWinEventHook(DWORD a, DWORD b, HANDLE m, void *f, DWORD p, DWORD t, DWORD fl) { (void)a; (void)b; (void)m; (void)f; (void)p; (void)t; (void)fl; return (HANDLE)1; }       /* never called back */

#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const export_t gdimore[] = {
    E(BeginPath), E(EndPath), E(AbortPath), E(CloseFigure), E(StrokePath), E(FillPath), E(StrokeAndFillPath), E(Arc), E(Chord), E(Pie), E(PolyBezier), E(PolyBezierTo),
    E(CreatePalette), E(CreateHalftonePalette), E(SelectPalette), S("RealizePalette", zero), S("ResizePalette", yes), S("SetPaletteEntries", zero), S("GetPaletteEntries", zero), S("GetNearestPaletteIndex", zero),
    S("GetSystemPaletteEntries", zero), S("UpdateColors", yes), E(GetNearestColor),
    E(GetTextFaceA), E(GetCharWidthA), S("GetCharWidth32A", GetCharWidthA), S("GetCharWidthW", GetCharWidthA), E(GetTextCharset), E(TranslateCharsetInfo), E(CreateDIBitmap),
    S("StartDocW", sp_error), S("StartDocA", sp_error), S("EndDoc", sp_error), S("StartPage", sp_error), S("EndPage", sp_error), S("AbortDoc", sp_error), S("Escape", zero),
    { NULL, NULL }
};
USER_DLL(gdimore, "gdi32.dll", gdimore);
static const export_t usermore[] = {
    E(SetParent), E(GetWindowPlacement), E(SetWindowPlacement), E(CreateIconIndirect), E(DrawFrameControl),
    E(CharPrevExA), E(CharNextExA), E(GetProcessWindowStation), E(GetThreadDesktop), E(GetUserObjectInformationW),
    E(GetLastActivePopup), E(WaitForInputIdle), E(LoadCursorFromFileW), E(LoadCursorFromFileA), E(SetWinEventHook), S("UnhookWinEvent", yes),
    { NULL, NULL }
};
USER_DLL(usermore, "user32.dll", usermore);
/* imm32: there is no input method */
static const export_t imm[] = {
    S("ImmGetCandidateListW", zero), S("ImmGetCandidateListA", zero), S("ImmGetIMEFileNameA", zero), S("ImmGetIMEFileNameW", zero), S("ImmSetCompositionStringW", zero), S("ImmSetCompositionStringA", zero),
    S("ImmGetContext", zero), S("ImmReleaseContext", yes), S("ImmCreateContext", zero), S("ImmDestroyContext", yes), S("ImmAssociateContext", zero), S("ImmAssociateContextEx", yes),
    S("ImmGetCompositionStringW", zero), S("ImmGetCompositionStringA", zero), S("ImmSetCompositionWindow", yes), S("ImmSetCandidateWindow", yes), S("ImmSetCompositionFontW", yes),
    S("ImmNotifyIME", zero), S("ImmGetOpenStatus", zero), S("ImmSetOpenStatus", yes), S("ImmIsIME", zero), S("ImmGetVirtualKey", zero), S("ImmGetDefaultIMEWnd", zero), S("ImmDisableIME", yes), S("ImmEscapeW", zero), S("ImmEscapeA", zero), { NULL, NULL }
};
USER_DLL(imm32, "imm32.dll", imm);
static BOOL WINAPI OpenPrinterW(void *n, HANDLE *h, void *d) { (void)n; (void)d; if (h) *h = NULL; set_err(1801); return FALSE; }        /* ERROR_INVALID_PRINTER_NAME */
static BOOL WINAPI EnumPrintersW(DWORD f, void *n, DWORD l, void *b, DWORD c, DWORD *need, DWORD *got) { (void)f; (void)n; (void)l; (void)b; (void)c; if (need) *need = 0; if (got) *got = 0; return TRUE; }
static BOOL WINAPI GetDefaultPrinterW(void *b, DWORD *n) { (void)b; (void)n; set_err(2); return FALSE; }
static const export_t spool[] = { E(OpenPrinterW), S("OpenPrinterA", OpenPrinterW), S("ClosePrinter", yes), E(EnumPrintersW), S("EnumPrintersA", EnumPrintersW), E(GetDefaultPrinterW), S("GetDefaultPrinterA", GetDefaultPrinterW),
    S("DocumentPropertiesW", sp_error), S("DocumentPropertiesA", sp_error), S("GetPrinterW", no), S("StartDocPrinterW", zero), S("WritePrinter", no), S("EndDocPrinter", no), S("StartPagePrinter", no), S("EndPagePrinter", no), { NULL, NULL } };
USER_DLL(winspool, "winspool.drv", spool);
/* setupapi, cfgmgr32: device lists are empty */
static HANDLE WINAPI SetupDiGetClassDevsW(const void *g, const wchar *e, HWND h, DWORD f) { (void)g; (void)e; (void)h; (void)f; return (HANDLE)0x5E70; }
static BOOL WINAPI none(void) { set_err(259); return FALSE; }
static DWORD WINAPI CM_Get_Device_ID_List_SizeW(DWORD *n, const wchar *f, DWORD fl) { (void)f; (void)fl; if (n) *n = 1; return 0; }
static DWORD WINAPI CM_Get_Device_ID_ListW(const wchar *f, wchar *b, DWORD n, DWORD fl) { (void)f; (void)fl; if (b && n) b[0] = 0; return 0; }
static DWORD WINAPI cm_none(void) { return 13; }                /* CR_NO_SUCH_DEVNODE */
static HANDLE WINAPI no_key(void) { set_err(0xE0000204u); return (HANDLE)(LONG_PTR)-1; }          /* ERROR_KEY_DOES_NOT_EXIST */
static const export_t setupapi[] = { S("CM_Get_Device_IDA", cm_none), S("CM_Get_Device_IDW", cm_none), S("CM_Get_Parent", cm_none), S("CM_Locate_DevNodeA", cm_none), S("CM_Locate_DevNodeW", cm_none), S("SetupDiOpenDevRegKey", no_key), S("SetupDiOpenDeviceInterfaceW", none),
    E(SetupDiGetClassDevsW), S("SetupDiGetClassDevsA", SetupDiGetClassDevsW), S("SetupDiDestroyDeviceInfoList", yes), S("SetupDiEnumDeviceInfo", none), S("SetupDiEnumDeviceInterfaces", none),
    S("SetupDiGetDeviceInterfaceDetailW", none), S("SetupDiGetDeviceInterfaceDetailA", none), S("SetupDiGetDeviceRegistryPropertyW", none), S("SetupDiGetDeviceRegistryPropertyA", none), S("SetupDiGetDeviceInstanceIdW", none), { NULL, NULL } };
USER_DLL(setupapi, "setupapi.dll", setupapi);
static const export_t cfgmgr[] = { E(CM_Get_Device_ID_ListW), E(CM_Get_Device_ID_List_SizeW), { NULL, NULL } };
USER_DLL(cfgmgr32, "cfgmgr32.dll", cfgmgr);
/* propsys: only what stands on its own */
static int WINAPI VariantToString(const u16 *v, wchar *o, UINT n)
{
    if (!v || !o || !n) return (int)0x80070057;
    o[0] = 0;
    if (v[0] == 8) { const wchar *b = *(const wchar *const *)(v + 4); if (b && wlen(b) >= (int)n) return (int)0x8007007A; wcpy(o, b ? b : (const wchar *)L"", (int)n); return 0; }          /* VT_BSTR */
    return v[0] <= 1 ? 0 : (int)0x80070057;
}
static const export_t propsys[] = { E(VariantToString), { NULL, NULL } };
USER_DLL(propsys, "propsys.dll", propsys);
