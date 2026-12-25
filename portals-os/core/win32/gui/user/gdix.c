/*
 * gdix.c - gdi32: regions, clip regions, mapping modes and world transforms, polygons of several parts, paths as clip
 * regions; enhanced metafiles, colour management and printing escapes answer that they are not there. The user32
 * functions on regions of windows are in winmore.c.
 */
#include "u.h"
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static int iround(double v) { return (int)(v < 0 ? v - 0.5 : v + 0.5); }

/* ==== regions ===================================================================== */
#define RGN_DIFF_ 4
static HRGN rects_rgn(const RECT *r, int n) { return (HRGN)SYS(NtRegion, RG_FROMRECTS, r, n); }
static int WINAPI CombineRgn(HRGN d, HRGN a, HRGN b, int mode) { return (int)SYS(NtRegion, RG_COMBINE, d, a, b, mode); }
static int WINAPI OffsetRgn(HRGN h, int x, int y) { return (int)SYS(NtRegion, RG_OFFSET, h, (u64)(s64)x, (u64)(s64)y); }
static int WINAPI GetRgnBox(HRGN h, RECT *r) { return r ? (int)SYS(NtRegion, RG_BOX, h, r) : 0; }
static BOOL WINAPI SetRectRgn(HRGN h, int l, int t, int r, int b) { RECT rc = { l < r ? l : r, t < b ? t : b, l < r ? r : l, t < b ? b : t }; return (BOOL)SYS(NtRegion, RG_SETRECT, h, &rc); }
static BOOL WINAPI EqualRgn(HRGN a, HRGN b) { return (BOOL)SYS(NtRegion, RG_EQUAL, a, b); }
static BOOL WINAPI PtInRegion(HRGN h, int x, int y) { return (BOOL)SYS(NtRegion, RG_PTIN, h, (u64)(s64)x, (u64)(s64)y); }
static BOOL WINAPI RectInRegion(HRGN h, const RECT *q)
{
    if (!q) return FALSE;
    RECT r = { q->left < q->right ? q->left : q->right, q->top < q->bottom ? q->top : q->bottom, q->left < q->right ? q->right : q->left, q->top < q->bottom ? q->bottom : q->top };
    return (BOOL)SYS(NtRegion, RG_RECTIN, h, &r);
}
/* RGNDATA: size of the header 32, RDH_RECTANGLES, count, size of the rectangles, bounding rectangle, rectangles */
static DWORD WINAPI GetRegionData(HRGN h, DWORD n, u32 *o)
{
    const u64 c = SYS(NtRegion, RG_DATA, h, 0, 0);
    if (!c) { set_err(6); return 0; }
    const u32 size = 32 + (u32)(c - 1) * 16;
    if (!o) return size;
    if (n < size) { set_err(122); return 0; }
    RECT box;
    memset(&box, 0, sizeof box);
    GetRgnBox(h, &box);
    o[0] = 32; o[1] = 1; o[2] = (u32)(c - 1); o[3] = (u32)(c - 1) * 16;
    memcpy(o + 4, &box, 16);
    if (c > 1 && !SYS(NtRegion, RG_DATA, h, o + 8, c - 1)) return 0;
    return size;
}
typedef struct { float m11, m12, m21, m22, dx, dy; } XFORM_;
static HRGN WINAPI ExtCreateRegion(const XFORM_ *x, DWORD n, const u32 *d)
{
    if (!d || n < 32 || d[0] < 32 || d[1] != 1 || (u64)d[0] + (u64)d[2] * 16 > n) { set_err(87); return NULL; }
    const RECT *r = (const RECT *)((const u8 *)d + d[0]);
    if (!x) return rects_rgn(r, (int)d[2]);
    if (x->m12 != 0 || x->m21 != 0) { set_err(50); return NULL; }         /* rotated rectangles are not rectangles */
    RECT *t = proc_alloc((size_t)d[2] * sizeof *t + 1);
    if (!t) { set_err(8); return NULL; }
    for (u32 i = 0; i < d[2]; i++) {
        const int a = iround(r[i].left * x->m11 + x->dx), b = iround(r[i].right * x->m11 + x->dx), c = iround(r[i].top * x->m22 + x->dy), e = iround(r[i].bottom * x->m22 + x->dy);
        t[i].left = a < b ? a : b; t[i].right = a < b ? b : a; t[i].top = c < e ? c : e; t[i].bottom = c < e ? e : c;
    }
    HRGN h = rects_rgn(t, (int)d[2]);
    proc_free(t);
    return h;
}

/* figures of cnts[i] points: the lines of pixels whose middle is inside */
static HRGN poly_rgn(const POINT *p, const int *cnts, int cnt, int winding)
{
    int n = 0, lo = 0x7FFFFFFF, hi = -0x7FFFFFFF;
    for (int i = 0; i < cnt; i++) { if (cnts[i] < 2) { set_err(87); return NULL; } n += cnts[i]; }
    for (int i = 0; i < n; i++) { if (p[i].y < lo) lo = p[i].y; if (p[i].y > hi) hi = p[i].y; }
    if (!n || hi - (long long)lo > 65536) { set_err(87); return NULL; }
    typedef struct { int x, w; } edge;
    edge *xs = proc_alloc((size_t)n * sizeof *xs);
    int cap = 256, k = 0;
    RECT *r = proc_alloc((size_t)cap * sizeof *r);
    for (int y = lo; y < hi && xs && r; y++) {
        int m = 0;
        const double yy = y + 0.5;
        for (int f = 0, at = 0; f < cnt; at += cnts[f++]) for (int i = 0; i < cnts[f]; i++) {
            const POINT *a = &p[at + i], *b = &p[at + (i + 1) % cnts[f]];
            const int dn = a->y <= yy && b->y > yy, up = b->y <= yy && a->y > yy;
            if (!dn && !up) continue;
            const edge e = { iround(a->x + (yy - a->y) * (b->x - a->x) / (b->y - a->y)), dn ? 1 : -1 };
            int j = m++;
            for (; j > 0 && xs[j - 1].x > e.x; j--) xs[j] = xs[j - 1];
            xs[j] = e;
        }
        for (int i = 0, wind = 0; i + 1 < m; i++) {
            wind += winding ? xs[i].w : 1;
            if (!(winding ? wind : wind & 1) || xs[i].x == xs[i + 1].x) continue;
            if (k == cap) { RECT *q = proc_realloc(r, (size_t)(cap *= 2) * sizeof *r); if (!q) { proc_free(r); r = NULL; break; } r = q; }
            const RECT q = { xs[i].x, y, xs[i + 1].x, y + 1 };
            r[k++] = q;
        }
    }
    HRGN h = xs && r ? rects_rgn(r, k) : NULL;
    proc_free(xs); proc_free(r);
    return h;
}
static HRGN WINAPI CreatePolygonRgn(const POINT *p, int n, int mode) { return p ? poly_rgn(p, &n, 1, mode == 2) : NULL; }
static HRGN WINAPI CreatePolyPolygonRgn(const POINT *p, const int *c, int n, int mode) { return p && c && n > 0 ? poly_rgn(p, c, n, mode == 2) : NULL; }
/* a rectangle with corners of w x h (the whole of it: an ellipse) */
static double root(double v) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(v)); return r; }
static HRGN WINAPI CreateRoundRectRgn(int l, int t, int r, int b, int w, int h)
{
    if (l > r) { int k = l; l = r; r = k; }
    if (t > b) { int k = t; t = b; b = k; }
    if (w < 0) w = -w;
    if (h < 0) h = -h;
    if (w > r - l) w = r - l;
    if (h > b - t) h = b - t;
    if (b - t > 65536) { set_err(87); return NULL; }
    RECT *q = proc_alloc((size_t)(b - t + 1) * sizeof *q);
    int k = 0;
    if (!q) return NULL;
    for (int y = t; y < b; y++) {
        const double c = y < t + h / 2.0 ? t + h / 2.0 : y >= b - h / 2.0 ? b - h / 2.0 : y + 0.5, v = h ? (y + 0.5 - c) / (h / 2.0) : 0;
        const int in = v * v < 1 ? iround(w / 2.0 * (1 - root(1 - v * v))) : w / 2;
        const RECT e = { l + in, y, r - in, y + 1 };
        if (e.right > e.left) q[k++] = e;
    }
    HRGN g = rects_rgn(q, k);
    proc_free(q);
    return g;
}
static HRGN WINAPI CreateEllipticRgn(int l, int t, int r, int b) { return CreateRoundRectRgn(l, t, r, b, r - l, b - t); }
static HRGN WINAPI CreateEllipticRgnIndirect(const RECT *r) { return r ? CreateEllipticRgn(r->left, r->top, r->right, r->bottom) : NULL; }
static BOOL WINAPI FillRgn(HDC dc, HRGN h, HBRUSH b) { return (BOOL)SYS(NtRegion, RG_FILL, dc, h, b); }
static BOOL WINAPI PaintRgn(HDC dc, HRGN h) { return FillRgn(dc, h, (HBRUSH)SYS(NtObjInfo, 1, dc, 2)); }
static BOOL WINAPI InvertRgn(HDC dc, HRGN h) { return (BOOL)SYS(NtRegion, RG_INVERT, dc, h); }
static BOOL WINAPI FrameRgn(HDC dc, HRGN h, HBRUSH b, int w, int ht)
{
    HRGN in = rects_rgn(NULL, 0), t = rects_rgn(NULL, 0);
    BOOL ok = in && t && CombineRgn(in, h, NULL, 5);
    for (int i = 0; i < 4 && ok; i++) {                                    /* inside: what stays when it is moved each way */
        CombineRgn(t, h, NULL, 5);
        OffsetRgn(t, i == 0 ? w : i == 1 ? -w : 0, i == 2 ? ht : i == 3 ? -ht : 0);
        ok = CombineRgn(in, in, t, 1) != 0;
    }
    if (ok) { CombineRgn(in, h, in, RGN_DIFF_); ok = FillRgn(dc, in, b); }
    SYS(NtDeleteObject, in); SYS(NtDeleteObject, t);
    return ok;
}

/* ==== clip regions ================================================================ */
static int WINAPI ExtSelectClipRgn(HDC dc, HRGN h, int mode)
{
    if (!h && mode != 5) return 0;
    return (int)SYS(NtRegion, RG_EXTSELECT, dc, h, mode);
}
static int WINAPI OffsetClipRgn(HDC dc, int x, int y) { return (int)SYS(NtRegion, RG_OFFSETCLIP, dc, (u64)(s64)x, (u64)(s64)y); }
static int WINAPI GetClipRgn(HDC dc, HRGN h) { return (int)SYS(NtRegion, RG_GETCLIP, dc, h, 1); }
static int WINAPI GetRandomRgn(HDC dc, HRGN h, int which) { return which == 1 || which == 4 ? (int)SYS(NtRegion, RG_GETCLIP, dc, h, which) : which == 2 || which == 3 ? GetClipRgn(dc, h) : -1; }
static BOOL WINAPI PtVisible(HDC dc, int x, int y) { return (BOOL)SYS(NtRegion, RG_PTVISIBLE, dc, (u64)(s64)x, (u64)(s64)y); }
static BOOL WINAPI RectVisible(HDC dc, const RECT *r) { return r && (BOOL)SYS(NtRegion, RG_RECTVISIBLE, dc, r); }

/* ==== mapping modes and transforms ================================================= */
static BOOL orgext(HDC dc, int i, void *o) { int v[8]; if (!o || !SYS(NtDCAttr, dc, DA_GET_ORGEXT, 0, 0, v)) return FALSE; memcpy(o, v + 2 * i, 8); return TRUE; }
static BOOL WINAPI GetWindowOrgEx(HDC dc, POINT *p) { return orgext(dc, 0, p); }
static BOOL WINAPI GetWindowExtEx(HDC dc, SIZE *p) { return orgext(dc, 1, p); }
static BOOL WINAPI GetViewportOrgEx(HDC dc, POINT *p) { return orgext(dc, 2, p); }
static BOOL WINAPI GetViewportExtEx(HDC dc, SIZE *p) { return orgext(dc, 3, p); }
static BOOL WINAPI SetWindowExtEx(HDC dc, int x, int y, SIZE *o) { return (BOOL)SYS(NtDCAttr, dc, DA_WINDOWEXT, (u64)(s64)x, (u64)(s64)y, o); }
static BOOL WINAPI SetViewportExtEx(HDC dc, int x, int y, SIZE *o) { return (BOOL)SYS(NtDCAttr, dc, DA_VIEWPORTEXT, (u64)(s64)x, (u64)(s64)y, o); }
static BOOL WINAPI OffsetWindowOrgEx(HDC dc, int x, int y, POINT *o) { POINT p; if (!GetWindowOrgEx(dc, &p)) return FALSE; if (o) *o = p; return (BOOL)SYS(NtDCAttr, dc, DA_WINDOWORG, (u64)(s64)(p.x + x), (u64)(s64)(p.y + y)); }
static BOOL scale(HDC dc, int i, int op, int xn, int xd, int yn, int yd, SIZE *o)
{
    SIZE s;
    if (!xd || !yd || !orgext(dc, i, &s)) return FALSE;
    if (o) *o = s;
    return (BOOL)SYS(NtDCAttr, dc, op, (u64)((s64)s.cx * xn / xd), (u64)((s64)s.cy * yn / yd));
}
static BOOL WINAPI ScaleWindowExtEx(HDC dc, int xn, int xd, int yn, int yd, SIZE *o) { return scale(dc, 1, DA_WINDOWEXT, xn, xd, yn, yd, o); }
static BOOL WINAPI ScaleViewportExtEx(HDC dc, int xn, int xd, int yn, int yd, SIZE *o) { return scale(dc, 3, DA_VIEWPORTEXT, xn, xd, yn, yd, o); }
static BOOL WINAPI SetWorldTransform(HDC dc, const XFORM_ *x) { return x && (BOOL)SYS(NtDCAttr, dc, DA_WORLD, x, 4); }
static BOOL WINAPI ModifyWorldTransform(HDC dc, const XFORM_ *x, DWORD m) { return m >= 1 && m <= 3 && (x || m == 1) && (BOOL)SYS(NtDCAttr, dc, DA_WORLD, x, m); }
static BOOL WINAPI GetWorldTransform(HDC dc, XFORM_ *x) { return x && (BOOL)SYS(NtDCAttr, dc, DA_GET_WORLD, 0, 0, x); }
static BOOL WINAPI CombineTransform(XFORM_ *o, const XFORM_ *a, const XFORM_ *b)
{
    if (!o || !a || !b) return FALSE;
    const XFORM_ r = { a->m11 * b->m11 + a->m12 * b->m21, a->m11 * b->m12 + a->m12 * b->m22, a->m21 * b->m11 + a->m22 * b->m21, a->m21 * b->m12 + a->m22 * b->m22,
                       a->dx * b->m11 + a->dy * b->m21 + b->dx, a->dx * b->m12 + a->dy * b->m22 + b->dy };
    *o = r;
    return TRUE;
}
static BOOL WINAPI LPtoDP(HDC dc, POINT *p, int n)
{
    XFORM_ m;
    if (!p || !SYS(NtDCAttr, dc, DA_GET_XFORM, 0, 0, &m)) return FALSE;
    for (int i = 0; i < n; i++) { const double x = p[i].x, y = p[i].y; p[i].x = iround(x * m.m11 + y * m.m21 + m.dx); p[i].y = iround(x * m.m12 + y * m.m22 + m.dy); }
    return TRUE;
}
static BOOL WINAPI DPtoLP(HDC dc, POINT *p, int n)
{
    XFORM_ m;
    if (!p || !SYS(NtDCAttr, dc, DA_GET_XFORM, 0, 0, &m)) return FALSE;
    const double d = (double)m.m11 * m.m22 - (double)m.m12 * m.m21;
    if (d == 0) return FALSE;
    for (int i = 0; i < n; i++) { const double x = p[i].x - (double)m.dx, y = p[i].y - (double)m.dy; p[i].x = iround((x * m.m22 - y * m.m21) / d); p[i].y = iround((y * m.m11 - x * m.m12) / d); }
    return TRUE;
}
static DWORD WINAPI SetLayout(HDC dc, DWORD l) { (void)dc; return l & 1 ? 0xFFFFFFFF : 0; }          /* LAYOUT_RTL: mirrored DCs are not there: GDI_ERROR */
static DWORD WINAPI GetLayout(HDC dc) { (void)dc; return 0; }

/* ==== polygons of several parts, paths ============================================== */
static BOOL WINAPI PolyPolygon(HDC dc, const POINT *p, const int *c, int n)
{
    long long sum = 0;
    if (!p || !c || n < 1) return FALSE;
    for (int i = 0; i < n; i++) { if (c[i] < 2) { set_err(87); return FALSE; } sum += c[i]; }
    if (sum * 2 + n > 16384) { set_err(87); return FALSE; }
    int *a = proc_alloc((size_t)(sum * 2 + n) * 4);
    if (!a) return FALSE;
    memcpy(a, c, (size_t)n * 4); memcpy(a + n, p, (size_t)sum * 8);
    BOOL r = (BOOL)SYS(NtDraw, dc, DR_POLYPOLYGON, a, (u64)(sum * 2 + n), n);
    proc_free(a);
    return r;
}
static BOOL WINAPI PolyPolyline(HDC dc, const POINT *p, const DWORD *c, DWORD n)
{
    if (!p || !c) return FALSE;
    for (DWORD i = 0; i < n; p += c[i++]) if (c[i] < 2 || !SYS(NtDraw, dc, DR_POLYLINE, p, (u64)c[i] * 2)) return FALSE;
    return TRUE;
}
/* gdimore.c keeps the path: a copy of its points (device coordinates are not needed: they are mapped here) */
int gdi_path_take(HDC dc, POINT **p, int **cnts, int *n);
static HRGN WINAPI PathToRegion(HDC dc)
{
    POINT *p; int *c, n;
    if (!gdi_path_take(dc, &p, &c, &n)) { set_err(1003); return NULL; }
    int total = 0, k = 0;
    for (int i = 0; i < n; i++) total += c[i];
    LPtoDP(dc, p, total);
    POINT *out = p;                                                        /* figures of one point go */
    for (int i = 0, at = 0; i < n; at += c[i++]) if (c[i] >= 2) { const int m = c[i]; memmove(out, p + at, (size_t)m * sizeof *p); out += m; c[k++] = m; }
    HRGN h = k ? poly_rgn(p, c, k, SYS(NtDCAttr, dc, DA_GET_POLYFILL) == 2) : rects_rgn(NULL, 0);
    proc_free(p); proc_free(c);
    return h;
}
static BOOL WINAPI SelectClipPath(HDC dc, int mode)
{
    HRGN h = PathToRegion(dc);
    if (!h) return FALSE;
    const int r = ExtSelectClipRgn(dc, h, mode);
    SYS(NtDeleteObject, h);
    return r != 0;
}

/* ==== bitmaps' bits, colour tables, information DCs ================================== */
static LONG bits(HBITMAP b, DWORD n, void *p, int set)
{
    BITMAP bm;
    if (GetObjectW(b, sizeof bm, &bm) != sizeof bm) return 0;
    const DWORD full = (DWORD)(bm.bmWidthBytes * bm.bmHeight);
    if (!p) return (LONG)full;
    if (n > full) n = full;
    const int rows = (int)n / bm.bmWidthBytes, dw = ((bm.bmWidth * bm.bmBitsPixel + 31) / 32) * 4;
    struct { BITMAPINFOHEADER h; RGBQUAD c[256]; } bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = 40; bi.h.biWidth = bm.bmWidth; bi.h.biHeight = -bm.bmHeight; bi.h.biPlanes = 1; bi.h.biBitCount = bm.bmBitsPixel;
    bi.c[1].r = bi.c[1].g = bi.c[1].b = 255;
    u8 *t = proc_alloc((size_t)dw * (size_t)bm.bmHeight + 1);
    if (!t) return 0;
    dib_args a;
    memset(&a, 0, sizeof a);
    a.bmp = b; a.lines = (UINT)bm.bmHeight; a.bits = t; a.bi = (const BITMAPINFO *)&bi;
    LONG r = 0;
    if (SYS(NtDIB, DIB_GETBITS, &a)) {
        for (int y = 0; y < rows; y++) if (set) memcpy(t + y * dw, (u8 *)p + y * bm.bmWidthBytes, (size_t)bm.bmWidthBytes); else memcpy((u8 *)p + y * bm.bmWidthBytes, t + y * dw, (size_t)bm.bmWidthBytes);
        r = rows * bm.bmWidthBytes;
        if (set && !SYS(NtDIB, DIB_SETBITS, &a)) r = 0;
    }
    proc_free(t);
    return r;
}
static LONG WINAPI GetBitmapBits(HBITMAP b, LONG n, void *p) { return bits(b, (DWORD)n, p, 0); }
static LONG WINAPI SetBitmapBits(HBITMAP b, DWORD n, const void *p) { return p ? bits(b, n, (void *)p, 1) : 0; }
static UINT WINAPI GetDIBColorTable(HDC dc, UINT first, UINT n, RGBQUAD *c)
{
    HBITMAP b = (HBITMAP)SYS(NtObjInfo, 1, dc, 7);
    BITMAP bm;
    if (!c || GetObjectW(b, sizeof bm, &bm) != sizeof bm || bm.bmBitsPixel > 8) return 0;
    struct { BITMAPINFOHEADER h; RGBQUAD c[256]; } bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = 40; bi.h.biWidth = bm.bmWidth; bi.h.biHeight = -bm.bmHeight; bi.h.biPlanes = 1; bi.h.biBitCount = bm.bmBitsPixel;
    dib_args a;
    memset(&a, 0, sizeof a);
    a.bmp = b; a.lines = 1; a.bi = (const BITMAPINFO *)&bi;
    if (!SYS(NtDIB, DIB_GETBITS, &a)) return 0;
    UINT k = 0;
    for (; k < n && first + k < 1u << bm.bmBitsPixel; k++) c[k] = bi.c[first + k];
    return k;
}
static UINT WINAPI SetDIBColorTable(HDC dc, UINT first, UINT n, const RGBQUAD *c) { return c ? (UINT)SYS(NtObjInfo, 5, dc, first | n << 16, c) : 0; }
static HDC WINAPI CreateICW(const wchar *a, const wchar *b, const wchar *c, const void *d) { (void)b; (void)c; (void)d; if (a && a[0] != 'D' && a[0] != 'd') { set_err(1801); return NULL; } return (HDC)SYS(NtGetDC, 0, 2); }       /* "DISPLAY" */

/* ==== what is not there ============================================================== */
static HANDLE WINAPI none(void) { set_err(50); return NULL; }              /* ERROR_NOT_SUPPORTED: metafiles */
static BOOL WINAPI no(void) { set_err(50); return FALSE; }
static BOOL WINAPI yes(void) { return TRUE; }
static BOOL WINAPI GetDeviceGammaRamp(HDC dc, u16 *r) { (void)dc; if (!r) return FALSE; for (int i = 0; i < 768; i++) r[i] = (u16)((i & 255) * 257); return TRUE; }          /* the identity; it cannot be changed */
static BOOL WINAPI GetICMProfileW(HDC dc, DWORD *n, wchar *f) { (void)dc; (void)f; if (n) *n = 0; set_err(2); return FALSE; }
static int WINAPI icm(HDC dc, int m) { (void)dc; return m == 3 ? 1 : 1; }                      /* SetICMMode: ICM_QUERY -> ICM_OFF */
static int WINAPI ExtEscape(HDC dc, int e, int ni, const char *i, int no_, char *o) { (void)dc; (void)e; (void)ni; (void)i; (void)no_; (void)o; return 0; }        /* no escape is supported */

#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const export_t gdix[] = {
    E(CombineRgn), E(OffsetRgn), E(GetRgnBox), E(SetRectRgn), E(EqualRgn), E(PtInRegion), E(RectInRegion), E(GetRegionData), E(ExtCreateRegion), E(CreatePolygonRgn), E(CreatePolyPolygonRgn),
    E(CreateRoundRectRgn), E(CreateEllipticRgn), E(CreateEllipticRgnIndirect), E(FillRgn), E(PaintRgn), E(InvertRgn), E(FrameRgn), E(ExtSelectClipRgn), E(OffsetClipRgn), E(GetClipRgn), E(GetRandomRgn),
    E(PtVisible), E(RectVisible), E(GetWindowOrgEx), E(GetWindowExtEx), E(GetViewportOrgEx), E(GetViewportExtEx), E(SetWindowExtEx), E(SetViewportExtEx), E(OffsetWindowOrgEx), E(ScaleWindowExtEx),
    E(ScaleViewportExtEx), E(SetWorldTransform), E(ModifyWorldTransform), E(GetWorldTransform), E(CombineTransform), E(LPtoDP), E(DPtoLP), E(SetLayout), E(GetLayout), E(PolyPolygon), E(PolyPolyline),
    E(GetBitmapBits), E(SetBitmapBits), E(GetDIBColorTable), E(SetDIBColorTable), E(CreateICW), S("CreateICA", CreateICW),
    E(PathToRegion), E(SelectClipPath), S("WidenPath", no), S("SetMiterLimit", yes), S("UnrealizeObject", yes), S("ExtFloodFill", no), S("FloodFill", no), S("SetAbortProc", no),
    S("CreateEnhMetaFileW", none), S("CreateEnhMetaFileA", none), S("CloseEnhMetaFile", none), S("CopyEnhMetaFileW", none), S("DeleteEnhMetaFile", no), S("GetEnhMetaFileW", none), S("GetEnhMetaFileHeader", no),
    S("GetEnhMetaFileBits", no), S("SetEnhMetaFileBits", none), S("PlayEnhMetaFile", no), S("SetWinMetaFileBits", none), S("GetWinMetaFileBits", no), S("SetMetaFileBitsEx", none), S("GetMetaFileBitsEx", no),
    S("DeleteMetaFile", no), S("PlayMetaFile", no), S("CreateMetaFileW", none), S("CloseMetaFile", none),
    E(GetDeviceGammaRamp), S("SetDeviceGammaRamp", no), E(GetICMProfileW), S("SetICMMode", icm), S("SetColorSpace", none), S("GetColorSpace", none), E(ExtEscape),
    { NULL, NULL }
};
USER_DLL(gdix, "gdi32.dll", gdix);
