/*
 * gdi32.c - the user-mode half of gdi32.dll (inside portals.dll), plus the
 * drawing functions user32.dll exports (FillRect, DrawText, DrawEdge...).
 *
 * Drawing happens in the kernel (../kernel/gdi.c), on the window's or
 * bitmap's pixels; these functions pack their arguments into system calls.
 * ANSI variants convert to UTF-16 here. DIB sections get their pixels from
 * this process's memory (VirtualAlloc), so the program reads and writes them
 * directly, as on Windows.
 */
#include "u.h"

GUI_SYSCALL(NtGetDC, 0x1080);
GUI_SYSCALL(NtReleaseDC, 0x1081);
GUI_SYSCALL(NtCreateCompatibleDC, 0x1082);
GUI_SYSCALL(NtDeleteDC, 0x1083);
GUI_SYSCALL(NtSaveRestoreDC, 0x1084);
GUI_SYSCALL(NtStock, 0x1085);
GUI_SYSCALL(NtCreateObj, 0x1086);
GUI_SYSCALL(NtDeleteObject, 0x1087);
GUI_SYSCALL(NtSelectObject, 0x1088);
GUI_SYSCALL(NtGetObject, 0x1089);
GUI_SYSCALL(NtObjInfo, 0x108A);
GUI_SYSCALL(NtDCAttr, 0x108B);
GUI_SYSCALL(NtClip, 0x108C);
GUI_SYSCALL(NtDraw, 0x108D);
GUI_SYSCALL(NtBlt, 0x108E);
GUI_SYSCALL(NtDIB, 0x108F);
GUI_SYSCALL(NtTextOut, 0x1090);
GUI_SYSCALL(NtDrawText, 0x1091);
GUI_SYSCALL(NtTextExtent, 0x1092);
GUI_SYSCALL(NtTextMetrics, 0x1093);
GUI_SYSCALL(NtDeviceCaps, 0x1094);
GUI_SYSCALL(NtScrollWindow, 0x1095);
GUI_SYSCALL(NtPortalsDraw, 0x1096);
GUI_SYSCALL(NtRegion, 0x10D5);
_Static_assert(NR_PortalsDraw == 0x1096, "gdi32 system call numbers");

/* ==== DCs ================================================================ */
HDC WINAPI GetDC(HWND h) { return (HDC)SYS(NtGetDC, h, h ? 0 : 2); }
HDC WINAPI GetWindowDC(HWND h) { return (HDC)SYS(NtGetDC, h, h ? 1 : 2); }
HDC WINAPI GetDCEx(HWND h, HRGN rgn, DWORD flags) { (void)rgn; return (flags & 1) ? GetWindowDC(h) : GetDC(h); }
int WINAPI ReleaseDC(HWND h, HDC dc) { (void)h; return (int)SYS(NtReleaseDC, dc); }
static HDC WINAPI CreateCompatibleDC(HDC dc) { return (HDC)SYS(NtCreateCompatibleDC, dc); }
static HDC WINAPI CreateDCW(const wchar *a, const wchar *b, const wchar *c, const void *d) { (void)a; (void)b; (void)c; (void)d; return (HDC)SYS(NtGetDC, 0, 2); }
static HDC WINAPI CreateDCA(const char *a, const char *b, const char *c, const void *d) { (void)a; (void)b; (void)c; (void)d; return (HDC)SYS(NtGetDC, 0, 2); }
static BOOL WINAPI DeleteDC(HDC dc) { return (BOOL)SYS(NtDeleteDC, dc); }
static int WINAPI SaveDC(HDC dc) { return (int)SYS(NtSaveRestoreDC, dc, 0); }
static BOOL WINAPI RestoreDC(HDC dc, int n) { return (BOOL)SYS(NtSaveRestoreDC, dc, 1, KA((s64)n)); }

/* ==== objects ============================================================ */
HGDIOBJ WINAPI GetStockObject(int i) { return (HGDIOBJ)SYS(NtStock, 0, i); }
HBRUSH WINAPI GetSysColorBrush(int i) { return (HBRUSH)SYS(NtStock, 1, i); }
static HBRUSH WINAPI CreateSolidBrush(COLORREF c) { return (HBRUSH)SYS(NtCreateObj, CO_BRUSH, 0, c); }
static HBRUSH WINAPI CreateHatchBrush(int hatch, COLORREF c) { return (HBRUSH)SYS(NtCreateObj, CO_BRUSH, 2, c, hatch); }
static HBRUSH WINAPI CreatePatternBrush(HBITMAP b) { return (HBRUSH)SYS(NtCreateObj, CO_BRUSH, 3, 0, b); }
static HBITMAP WINAPI CreateCompatibleBitmap(HDC dc, int w, int h);
static int WINAPI SetDIBits(HDC dc, HBITMAP b, UINT start, UINT lines, const void *bits, const BITMAPINFO *bi, UINT usage);
static BOOL WINAPI DeleteObject(HGDIOBJ h);
static HBRUSH WINAPI CreateDIBPatternBrushPt(const BITMAPINFO *bi, UINT usage)       /* a packed DIB: the pixels follow the colours */
{
    if (!bi) return NULL;
    const BITMAPINFOHEADER *h = &bi->bmiHeader;
    const int ht = h->biHeight < 0 ? -h->biHeight : h->biHeight;
    const u8 *px = (const u8 *)bi + h->biSize + (h->biBitCount <= 8 ? (h->biClrUsed ? h->biClrUsed : 1u << h->biBitCount) * (usage ? 2 : 4) : h->biCompression == 3 && h->biSize == 40 ? 12 : 0);
    HDC dc = GetDC(NULL);
    HBITMAP b = CreateCompatibleBitmap(dc, h->biWidth, ht);
    HBRUSH r = b && SetDIBits(dc, b, 0, (UINT)ht, px, bi, usage) ? CreatePatternBrush(b) : NULL;
    ReleaseDC(NULL, dc);
    DeleteObject(b);
    return r;
}
static HBRUSH WINAPI CreateBrushIndirect(const LOGBRUSH *lb)
{
    if (!lb) return NULL;
    switch (lb->lbStyle) {
    case 0: return CreateSolidBrush(lb->lbColor);
    case 1: return (HBRUSH)GetStockObject(5);
    case 2: return CreateHatchBrush((int)lb->lbHatch, lb->lbColor);
    case 3: return CreatePatternBrush((HBITMAP)lb->lbHatch);
    case 6: return CreateDIBPatternBrushPt((const BITMAPINFO *)lb->lbHatch, lb->lbColor);       /* BS_DIBPATTERNPT */
    }
    return NULL;
}
static HPEN WINAPI CreatePen(int style, int width, COLORREF c) { return (HPEN)SYS(NtCreateObj, CO_PEN, style, width, c); }
static HPEN WINAPI CreatePenIndirect(const LOGPEN *lp) { return lp ? CreatePen((int)lp->lopnStyle, lp->lopnWidth.x, lp->lopnColor) : NULL; }
static HPEN WINAPI ExtCreatePen(DWORD style, DWORD width, const LOGBRUSH *lb, DWORD n, const DWORD *st)
{
    (void)n; (void)st;
    return CreatePen((int)(style & 0xF), (int)width, lb ? lb->lbColor : 0);
}
void font_subst_sync(void);                       /* fonts.c: HKLM\...\FontSubstitutes -> the kernel, once */
static HFONT WINAPI CreateFontIndirectW(const LOGFONTW *lf) { if (!lf) return NULL; font_subst_sync(); return (HFONT)SYS(NtCreateObj, CO_FONT, lf); }
static HFONT WINAPI CreateFontIndirectA(const LOGFONTA *lf)
{
    if (!lf) return NULL;
    LOGFONTW w;
    memcpy(&w, lf, 28);
    a2w(lf->lfFaceName, w.lfFaceName, 32);
    return CreateFontIndirectW(&w);
}
static HFONT WINAPI CreateFontW(int h, int w, int esc, int orient, int weight, DWORD italic, DWORD underline, DWORD strike,
                                DWORD charset, DWORD outp, DWORD clipp, DWORD quality, DWORD pitch, const wchar *face)
{
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = h; lf.lfWidth = w; lf.lfEscapement = esc; lf.lfOrientation = orient; lf.lfWeight = weight;
    lf.lfItalic = (BYTE)italic; lf.lfUnderline = (BYTE)underline; lf.lfStrikeOut = (BYTE)strike; lf.lfCharSet = (BYTE)charset;
    lf.lfOutPrecision = (BYTE)outp; lf.lfClipPrecision = (BYTE)clipp; lf.lfQuality = (BYTE)quality; lf.lfPitchAndFamily = (BYTE)pitch;
    if (face) wcpy(lf.lfFaceName, face, 32);
    return CreateFontIndirectW(&lf);
}
static HFONT WINAPI CreateFontA(int h, int w, int esc, int orient, int weight, DWORD italic, DWORD underline, DWORD strike,
                                DWORD charset, DWORD outp, DWORD clipp, DWORD quality, DWORD pitch, const char *face)
{
    wchar f[32];
    a2w(face ? face : "", f, 32);
    return CreateFontW(h, w, esc, orient, weight, italic, underline, strike, charset, outp, clipp, quality, pitch, f);
}
static HBITMAP WINAPI CreateBitmap(int w, int h, UINT planes, UINT bpp, const void *bits) { (void)planes; return (HBITMAP)SYS(NtCreateObj, CO_BITMAP, w, h, bpp, bits); }
static HBITMAP WINAPI CreateCompatibleBitmap(HDC dc, int w, int h) { return (HBITMAP)SYS(NtCreateObj, CO_COMPAT_BITMAP, w, h, dc); }
static HBITMAP WINAPI CreateBitmapIndirect(const BITMAP *b) { return b ? CreateBitmap(b->bmWidth, b->bmHeight, b->bmPlanes, b->bmBitsPixel, b->bmBits) : NULL; }
static HBITMAP WINAPI CreateDIBSection(HDC dc, const BITMAPINFO *bi, UINT usage, void **bits, HANDLE sec, DWORD off)
{
    (void)dc; (void)off;
    if (bits) *bits = NULL;
    if (!bi) return NULL;
    const BITMAPINFOHEADER *bh = &bi->bmiHeader;
    const int bpp = bh->biBitCount;
    if (sec) { gui_log("[gui] CreateDIBSection: pixels in a file mapping are not supported yet\n"); return NULL; }
    if ((usage && bpp <= 8) || (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) || (bh->biCompression != 0 && bh->biCompression != 3)) { TEB_LAST_ERROR(teb()) = 87; return NULL; }
    int w = bh->biWidth, h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight;
    if (w <= 0 || h <= 0 || (u64)w * (u64)h > 64ull * 1024 * 1024) { TEB_LAST_ERROR(teb()) = 87; return NULL; }
    u64 size = (((u64)w * (u64)bpp + 31) / 32 * 4 * (u64)h + 4095) & ~4095ull;
    void *mem = (void *)sys_vm_alloc(0, size, 0x3000, 0x04);           /* MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE */
    if (!mem) { TEB_LAST_ERROR(teb()) = 8; return NULL; }
    HBITMAP b = (HBITMAP)SYS(NtCreateObj, CO_DIB, bi, mem);
    if (!b) { sys_vm_free(KA(mem), 0, 0x8000); return NULL; }
    if (bits) *bits = mem;
    return b;
}
static HRGN WINAPI CreateRectRgn(int l, int t, int r, int b) { RECT rc = { l, t, r, b }; return (HRGN)SYS(NtCreateObj, CO_RGN, &rc); }
static HRGN WINAPI CreateRectRgnIndirect(const RECT *r) { return r ? CreateRectRgn(r->left, r->top, r->right, r->bottom) : NULL; }

#ifdef __i386__
int WINAPI GetObjectW(HGDIOBJ h, int size, void *out) { return gui_get_object(h, size, out); }
#else
int WINAPI GetObjectW(HGDIOBJ h, int size, void *out) { return (int)SYS(NtGetObject, h, size, out, 0); }
#endif
static BOOL WINAPI DeleteObject(HGDIOBJ h)
{
    BITMAP bm;
    void *dib = NULL;
    if (SYS(NtObjInfo, 0, h) == 7 && GetObjectW(h, sizeof bm, &bm) == sizeof bm) dib = bm.bmBits;   /* OBJ_BITMAP */
    BOOL r = (BOOL)SYS(NtDeleteObject, h);
    if (r && dib) sys_vm_free(KA(dib), 0, 0x8000);                     /* the DIB section's pixels */
    return r;
}
HGDIOBJ WINAPI SelectObject(HDC dc, HGDIOBJ h) { return (HGDIOBJ)SYS(NtSelectObject, dc, h); }
static int WINAPI GetObjectA(HGDIOBJ h, int size, void *out)
{
    if (SYS(NtObjInfo, 0, h) == 6) {                                    /* OBJ_FONT */
        LOGFONTW w;
        if (!out) return sizeof(LOGFONTA);
        if (!GetObjectW(h, sizeof w, &w)) return 0;
        LOGFONTA a;
        memcpy(&a, &w, 28);
        w2a(w.lfFaceName, a.lfFaceName, 32);
        memcpy(out, &a, (size_t)(size < (int)sizeof a ? size : (int)sizeof a));
        return sizeof a;
    }
    return GetObjectW(h, size, out);
}
static DWORD WINAPI GetObjectType(HGDIOBJ h) { return (DWORD)SYS(NtObjInfo, 0, h); }
static HGDIOBJ WINAPI GetCurrentObject(HDC dc, UINT kind) { return (HGDIOBJ)SYS(NtObjInfo, 1, dc, kind); }

/* ==== DC attributes ======================================================= */
COLORREF WINAPI SetTextColor(HDC dc, COLORREF c) { return (COLORREF)SYS(NtDCAttr, dc, DA_TEXTCOLOR, c); }
COLORREF WINAPI SetBkColor(HDC dc, COLORREF c) { return (COLORREF)SYS(NtDCAttr, dc, DA_BKCOLOR, c); }
COLORREF WINAPI GetTextColor(HDC dc) { return (COLORREF)SYS(NtDCAttr, dc, DA_GET_TEXTCOLOR); }
COLORREF WINAPI GetBkColor(HDC dc) { return (COLORREF)SYS(NtDCAttr, dc, DA_GET_BKCOLOR); }
int WINAPI SetBkMode(HDC dc, int m) { return (int)SYS(NtDCAttr, dc, DA_BKMODE, m); }
static int WINAPI GetBkMode(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_BKMODE); }
static UINT WINAPI SetTextAlign(HDC dc, UINT a) { return (UINT)SYS(NtDCAttr, dc, DA_TEXTALIGN, a); }
static UINT WINAPI GetTextAlign(HDC dc) { return (UINT)SYS(NtDCAttr, dc, DA_GET_TEXTALIGN); }
static COLORREF WINAPI SetDCBrushColor(HDC dc, COLORREF c) { return (COLORREF)SYS(NtDCAttr, dc, DA_DCBRUSH, c); }
static COLORREF WINAPI SetDCPenColor(HDC dc, COLORREF c) { return (COLORREF)SYS(NtDCAttr, dc, DA_DCPEN, c); }
static int WINAPI SetROP2(HDC dc, int r) { return (int)SYS(NtDCAttr, dc, DA_ROP2, r); }
static int WINAPI GetROP2(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_ROP2); }
static BOOL WINAPI SetViewportOrgEx(HDC dc, int x, int y, POINT *old) { return (BOOL)SYS(NtDCAttr, dc, DA_VIEWPORT, KA((s64)x), KA((s64)y), old); }
static BOOL WINAPI SetWindowOrgEx(HDC dc, int x, int y, POINT *old) { return (BOOL)SYS(NtDCAttr, dc, DA_WINDOWORG, KA((s64)x), KA((s64)y), old); }
static BOOL WINAPI OffsetViewportOrgEx(HDC dc, int x, int y, POINT *old) { return (BOOL)SYS(NtDCAttr, dc, DA_OFFSETVIEWPORT, KA((s64)x), KA((s64)y), old); }
static BOOL WINAPI GetCurrentPositionEx(HDC dc, POINT *p) { return (BOOL)SYS(NtDCAttr, dc, DA_GETPOS, 0, 0, p); }
int gdi_path_add(HDC dc, int op, const POINT *p, int n);
static BOOL WINAPI MoveToEx(HDC dc, int x, int y, POINT *old) { POINT p_ = { x, y }; gdi_path_add(dc, 0, &p_, 1); return (BOOL)SYS(NtDCAttr, dc, DA_MOVETO, KA((s64)x), KA((s64)y), old); }
static int WINAPI SetStretchBltMode(HDC dc, int m) { return (int)SYS(NtDCAttr, dc, DA_STRETCHMODE, m); }
static int WINAPI GetStretchBltMode(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_STRETCHMODE); }
static int WINAPI SetMapMode(HDC dc, int m) { return (int)SYS(NtDCAttr, dc, DA_MAPMODE, KA((s64)m)); }
static int WINAPI GetMapMode(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_MAPMODE); }
static int WINAPI SetGraphicsMode(HDC dc, int m) { return (int)SYS(NtDCAttr, dc, DA_GRAPHICSMODE, KA((s64)m)); }
static int WINAPI GetGraphicsMode(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_GRAPHICSMODE); }
static BOOL WINAPI SetBrushOrgEx(HDC dc, int x, int y, POINT *p) { return (BOOL)SYS(NtDCAttr, dc, DA_BRUSHORG, KA((s64)x), KA((s64)y), p); }
static BOOL WINAPI GetBrushOrgEx(HDC dc, POINT *p) { return p && (BOOL)SYS(NtDCAttr, dc, DA_GET_BRUSHORG, 0, 0, p); }
static int WINAPI SetPolyFillMode(HDC dc, int m) { return (int)SYS(NtDCAttr, dc, DA_POLYFILL, KA((s64)m)); }
static int WINAPI GetPolyFillMode(HDC dc) { return (int)SYS(NtDCAttr, dc, DA_GET_POLYFILL); }
static COLORREF WINAPI GetDCBrushColor(HDC dc) { return (COLORREF)SYS(NtDCAttr, dc, DA_GET_DCBRUSH); }
static COLORREF WINAPI GetDCPenColor(HDC dc) { return (COLORREF)SYS(NtDCAttr, dc, DA_GET_DCPEN); }
static int WINAPI GetDeviceCaps(HDC dc, int i) { return (int)SYS(NtDeviceCaps, dc, i); }
static BOOL WINAPI GdiFlush(void) { return TRUE; }

/* ==== clipping ============================================================ */
static int WINAPI SelectClipRgn(HDC dc, HRGN r) { return (int)SYS(NtClip, dc, 0, r); }
static int WINAPI IntersectClipRect(HDC dc, int l, int t, int r, int b) { RECT rc = { l, t, r, b }; return (int)SYS(NtClip, dc, 1, 0, 0, &rc); }
static int WINAPI ExcludeClipRect(HDC dc, int l, int t, int r, int b) { RECT rc = { l, t, r, b }; return (int)SYS(NtClip, dc, 2, 0, 0, &rc); }
static int WINAPI GetClipBox(HDC dc, RECT *r) { return (int)SYS(NtClip, dc, 3, 0, 0, r); }

/* ==== drawing ============================================================= */
int WINAPI FillRect(HDC dc, const RECT *r, HBRUSH b) { return r ? (int)SYS(NtDraw, dc, DR_FILLRECT, r, 4, b) : 0; }
int WINAPI FrameRect(HDC dc, const RECT *r, HBRUSH b) { return r ? (int)SYS(NtDraw, dc, DR_FRAMERECT, r, 4, b) : 0; }
BOOL WINAPI InvertRect(HDC dc, const RECT *r) { return r ? (BOOL)SYS(NtDraw, dc, DR_INVERTRECT, r, 4) : FALSE; }
BOOL WINAPI DrawFocusRect(HDC dc, const RECT *r) { return r ? (BOOL)SYS(NtDraw, dc, DR_FOCUSRECT, r, 4) : FALSE; }
BOOL WINAPI DrawEdge(HDC dc, RECT *r, UINT edge, UINT flags)
{
    if (!r) return FALSE;
    int a[6] = { r->left, r->top, r->right, r->bottom, (int)edge, (int)flags };
    BOOL ok = (BOOL)SYS(NtDraw, dc, DR_EDGE, a, 6);
    if (flags & 0x2000) { r->left = a[0]; r->top = a[1]; r->right = a[2]; r->bottom = a[3]; }
    return ok;
}
/* between BeginPath and EndPath the figures are recorded instead of drawn (gdimore.c) */
int gdi_path_add(HDC dc, int op, const POINT *p, int n);
static BOOL WINAPI LineTo(HDC dc, int x, int y) { int a[2] = { x, y }; if (gdi_path_add(dc, 1, (const POINT *)a, 1)) return TRUE; return (BOOL)SYS(NtDraw, dc, DR_LINETO, a, 2); }
static BOOL WINAPI Polyline(HDC dc, const POINT *p, int n) { if (gdi_path_add(dc, 2, p, n)) return TRUE; return (BOOL)SYS(NtDraw, dc, DR_POLYLINE, p, KA((s64)n) * 2); }
static BOOL WINAPI PolylineTo(HDC dc, const POINT *p, DWORD n) { if (gdi_path_add(dc, 1, p, (int)n)) return TRUE; return (BOOL)SYS(NtDraw, dc, DR_POLYLINETO, p, KA(n) * 2); }
static BOOL WINAPI Polygon(HDC dc, const POINT *p, int n) { if (gdi_path_add(dc, 3, p, n)) return TRUE; return (BOOL)SYS(NtDraw, dc, DR_POLYGON, p, KA((s64)n) * 2); }
static BOOL WINAPI Rectangle(HDC dc, int l, int t, int r, int b) { int a[4] = { l, t, r, b }; return (BOOL)SYS(NtDraw, dc, DR_RECTANGLE, a, 4); }
static BOOL WINAPI RoundRect(HDC dc, int l, int t, int r, int b, int w, int h) { int a[6] = { l, t, r, b, w, h }; return (BOOL)SYS(NtDraw, dc, DR_ROUNDRECT, a, 6); }
static BOOL WINAPI Ellipse(HDC dc, int l, int t, int r, int b) { int a[4] = { l, t, r, b }; return (BOOL)SYS(NtDraw, dc, DR_ELLIPSE, a, 4); }
static COLORREF WINAPI SetPixel(HDC dc, int x, int y, COLORREF c) { int a[2] = { x, y }; return (COLORREF)SYS(NtDraw, dc, DR_SETPIXEL, a, 2, c); }
static BOOL WINAPI SetPixelV(HDC dc, int x, int y, COLORREF c) { return SetPixel(dc, x, y, c) != (COLORREF)-1; }
static COLORREF WINAPI GetPixel(HDC dc, int x, int y) { int a[2] = { x, y }; return (COLORREF)SYS(NtDraw, dc, DR_GETPIXEL, a, 2); }
static BOOL WINAPI PatBlt(HDC dc, int x, int y, int w, int h, DWORD rop) { int a[4] = { x, y, w, h }; return (BOOL)SYS(NtDraw, dc, DR_PATBLT, a, 4, rop); }
BOOL WINAPI DrawIconEx(HDC dc, int x, int y, HICON icon, int cx, int cy, UINT step, HBRUSH bg, UINT flags)
{
    (void)step; (void)bg;
    if (!cx && !cy && (flags & 8)) cx = cy = 32;                  /* DI_DEFAULTSIZE */
    if (uicon_draw_ex(dc, x, y, icon, cx, cy, flags)) return TRUE;          /* an icon with pixels of its own (image.c) */
    int a[3] = { x, y, cx > 0 ? cx : 32 };
    return (BOOL)SYS(NtDraw, dc, DR_ICON, a, 3, icon);
}
BOOL WINAPI DrawIcon(HDC dc, int x, int y, HICON icon) { return DrawIconEx(dc, x, y, icon, 32, 32, 0, NULL, 3); }

static BOOL WINAPI BitBlt(HDC d, int x, int y, int w, int h, HDC s, int sx, int sy, DWORD rop)
{
    blt_args a = { d, x, y, w, h, s, sx, sy, w, h, rop, BLT_COPY, NULL, 0, 0 };
    return (BOOL)SYS(NtBlt, &a);
}
static BOOL WINAPI StretchBlt(HDC d, int x, int y, int w, int h, HDC s, int sx, int sy, int sw, int sh, DWORD rop)
{
    blt_args a = { d, x, y, w, h, s, sx, sy, sw, sh, rop, BLT_STRETCH, NULL, 0, 0 };
    return (BOOL)SYS(NtBlt, &a);
}
static BOOL WINAPI TransparentBlt(HDC d, int x, int y, int w, int h, HDC s, int sx, int sy, int sw, int sh, UINT key)
{
    blt_args a = { d, x, y, w, h, s, sx, sy, sw, sh, key, BLT_KEY, NULL, 0, 0 };
    return (BOOL)SYS(NtBlt, &a);
}
static BOOL WINAPI AlphaBlend(HDC d, int x, int y, int w, int h, HDC s, int sx, int sy, int sw, int sh, DWORD bf)
{
    blt_args a = { d, x, y, w, h, s, sx, sy, sw, sh, bf, BLT_ALPHA, NULL, 0, 0 };
    BOOL r = (BOOL)SYS(NtBlt, &a);
    if (!r) TEB_LAST_ERROR(teb()) = 87;
    return r;
}
static BOOL WINAPI MaskBlt(HDC d, int x, int y, int w, int h, HDC s, int sx, int sy, HBITMAP mask, int mx, int my, DWORD rop)
{
    blt_args a = { d, x, y, w, h, s, sx, sy, w, h, rop, BLT_MASK, mask, mx, my };
    return (BOOL)SYS(NtBlt, &a);
}
/* rectangles only: GRADIENT_FILL_TRIANGLE is refused */
typedef struct { LONG x, y; u16 r, g, b, a; } TRIVERTEX_;
typedef u32 ULONG;
static BOOL WINAPI GradientFill(HDC dc, const TRIVERTEX_ *v, ULONG nv, const ULONG *mesh, ULONG n, ULONG mode)
{
    if (!v || !mesh || mode > 1) { TEB_LAST_ERROR(teb()) = mode == 2 ? 50 : 87; return FALSE; }
    for (ULONG i = 0; i < n; i++) {
        if (mesh[2 * i] >= nv || mesh[2 * i + 1] >= nv) { TEB_LAST_ERROR(teb()) = 87; return FALSE; }
        const TRIVERTEX_ *p = &v[mesh[2 * i]], *q = &v[mesh[2 * i + 1]], *t;
        if (mode ? p->y > q->y : p->x > q->x) { t = p; p = q; q = t; }
        int a[11] = { p->x < q->x ? p->x : q->x, p->y < q->y ? p->y : q->y, p->x < q->x ? q->x : p->x, p->y < q->y ? q->y : p->y, p->r, p->g, p->b, q->r, q->g, q->b, (int)mode };
        if (!SYS(NtDraw, dc, DR_GRADRECT, a, 11)) return FALSE;
    }
    return TRUE;
}
static int WINAPI StretchDIBits(HDC dc, int x, int y, int w, int h, int sx, int sy, int sw, int sh,
                                const void *bits, const BITMAPINFO *bi, UINT usage, DWORD rop)
{
    dib_args a;
    memset(&a, 0, sizeof a);
    a.hdc = dc; a.x = x; a.y = y; a.w = w; a.h = h; a.sx = sx; a.sy = sy; a.sw = sw; a.sh = sh;
    a.bits = bits; a.bi = bi; a.usage = usage; a.rop = rop;
    return (int)SYS(NtDIB, DIB_STRETCH, &a);
}
static int WINAPI SetDIBitsToDevice(HDC dc, int x, int y, DWORD w, DWORD h, int sx, int sy, UINT start, UINT lines,
                                    const void *bits, const BITMAPINFO *bi, UINT usage)
{
    dib_args a;
    memset(&a, 0, sizeof a);
    a.hdc = dc; a.x = x; a.y = y; a.w = (int)w; a.h = (int)h; a.sx = sx; a.sy = sy; a.start = start; a.lines = lines;
    a.bits = bits; a.bi = bi; a.usage = usage;
    return (int)SYS(NtDIB, DIB_TODEVICE, &a);
}
static int WINAPI GetDIBits(HDC dc, HBITMAP b, UINT start, UINT lines, void *bits, BITMAPINFO *bi, UINT usage)
{
    dib_args a;
    memset(&a, 0, sizeof a);
    a.hdc = dc; a.bmp = b; a.start = start; a.lines = lines; a.bits = bits; a.bi = bi; a.usage = usage;
    return (int)SYS(NtDIB, DIB_GETBITS, &a);
}
static int WINAPI SetDIBits(HDC dc, HBITMAP b, UINT start, UINT lines, const void *bits, const BITMAPINFO *bi, UINT usage)
{
    dib_args a;
    memset(&a, 0, sizeof a);
    a.hdc = dc; a.bmp = b; a.start = start; a.lines = lines; a.bits = bits; a.bi = bi; a.usage = usage;
    return (int)SYS(NtDIB, DIB_SETBITS, &a);
}

/* ==== text ================================================================ */
static BOOL WINAPI ExtTextOutW(HDC dc, int x, int y, UINT opts, const RECT *rc, const wchar *s, UINT n, const int *dx)
{
    int *sum = NULL;
    if (dx && (opts & 0x2000)) {                                                    /* ETO_PDY: pairs of x and y advances; the y ones are not used */
        if (!(sum = proc_alloc((size_t)n * 4 + 4))) return FALSE;
        for (UINT i = 0; i < n; i++) sum[i] = dx[2 * i];
        dx = sum;
    }
    text_args a = { dc, x, y, opts, rc, s, s ? (int)n : 0, dx };
    BOOL r = (BOOL)SYS(NtTextOut, &a);
    proc_free(sum);
    return r;
}
GUI_SYSCALL(NtTextLayout, 0x10D4);
_Static_assert(NR_TextLayout == 0x10D4, "text layout system call number");
static DWORD WINAPI GetGlyphIndicesW(HDC dc, const wchar *s, int n, u16 *out, DWORD flags)
{
    if (!s || n < 0 || (n && !out)) return (DWORD)-1;
    tl_args a = { .hdc = dc, .s = s, .n = n, .flags = (int)(flags & 1), .out = out };        /* GGI_MARK_NONEXISTING_GLYPHS */
    const u64 r = SYS(NtTextLayout, TL_GIDX, &a);
    return r ? (DWORD)(r - 1) : (DWORD)-1;
}
static BOOL WINAPI TextOutW(HDC dc, int x, int y, const wchar *s, int n) { return s ? ExtTextOutW(dc, x, y, 0, NULL, s, (UINT)n, NULL) : FALSE; }
static wchar *a2w_n(const char *s, int n, int *outn)
{
    if (!s || n < 0) { *outn = 0; return NULL; }
    wchar *w = proc_alloc((size_t)n * 2 + 2);
    if (!w) { *outn = 0; return NULL; }
    *outn = (int)utf8_to_utf16(s, (size_t)n, w, (size_t)n);
    w[*outn] = 0;
    return w;
}
static BOOL WINAPI ExtTextOutA(HDC dc, int x, int y, UINT opts, const RECT *rc, const char *s, UINT n, const int *dx)
{
    int wn;
    wchar *w = a2w_n(s, (int)n, &wn);
    BOOL r = ExtTextOutW(dc, x, y, opts, rc, w, (UINT)wn, dx);
    proc_free(w);
    return r;
}
static BOOL WINAPI TextOutA(HDC dc, int x, int y, const char *s, int n) { return ExtTextOutA(dc, x, y, 0, NULL, s, (UINT)n, NULL); }

int WINAPI DrawTextW(HDC dc, const wchar *s, int n, RECT *r, UINT fmt) { return (s && r) ? (int)SYS(NtDrawText, dc, s, KA((s64)n), r, fmt) : 0; }
int WINAPI DrawTextA(HDC dc, const char *s, int n, RECT *r, UINT fmt)
{
    if (!s) return 0;
    if (n < 0) n = (int)strlen(s);
    int wn;
    wchar *w = a2w_n(s, n, &wn);
    int res = DrawTextW(dc, w, wn, r, fmt);
    proc_free(w);
    return res;
}
int WINAPI DrawTextExW(HDC dc, wchar *s, int n, RECT *r, UINT fmt, void *p) { (void)p; return DrawTextW(dc, s, n, r, fmt); }

static BOOL WINAPI GetTextExtentPoint32W(HDC dc, const wchar *s, int n, SIZE *sz) { return sz && (BOOL)SYS(NtTextExtent, dc, s, KA((s64)n), sz); }
static BOOL WINAPI GetTextExtentPoint32A(HDC dc, const char *s, int n, SIZE *sz)
{
    int wn;
    wchar *w = a2w_n(s, n, &wn);
    BOOL r = GetTextExtentPoint32W(dc, w, wn, sz);
    proc_free(w);
    return r;
}
static BOOL WINAPI GetTextExtentExPointW(HDC dc, const wchar *s, int n, int maxw, int *fit, int *dx, SIZE *sz)
{
    const int *wd = pd_widths(dc);
    if (!s || n < 0) return FALSE;
    int x = 0, k = 0, *uw = proc_alloc((size_t)n * 4 + 4);
    if (!uw) return FALSE;
    pd_unit_widths(dc, s, n, uw);
    for (int i = 0; i < n; i++) {
        x += uw[i];
        if (dx) dx[i] = x;
        if (x <= maxw && !(i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)) k = i + 1;
    }
    proc_free(uw);
    if (fit) *fit = k;
    if (sz) { sz->cx = x; sz->cy = wd[95]; }
    return TRUE;
}
static BOOL WINAPI GetTextMetricsW(HDC dc, TEXTMETRICW *tm) { return tm && (BOOL)SYS(NtTextMetrics, dc, tm, 0); }
static BOOL WINAPI GetTextMetricsA(HDC dc, void *tm)
{
    TEXTMETRICW w;
    if (!tm || !GetTextMetricsW(dc, &w)) return FALSE;
    u8 *o = tm;
    memcpy(o, &w, 44);
    o[44] = 32; o[45] = 126; o[46] = '?'; o[47] = ' ';
    o[48] = w.tmItalic; o[49] = w.tmUnderlined; o[50] = w.tmStruckOut; o[51] = w.tmPitchAndFamily; o[52] = 0;
    return TRUE;
}
static int WINAPI GetTextFaceW(HDC dc, int n, wchar *out)
{
    wchar f[32];
    int r = (int)SYS(NtTextMetrics, dc, f, 1);
    if (out && n > 0) wcpy(out, f, n);
    return r;
}
static BOOL WINAPI GetCharWidth32W(HDC dc, UINT first, UINT last, int *out) { return out && (BOOL)SYS(NtTextMetrics, dc, out, 2, first, last); }

int WINAPI ScrollWindowEx(HWND h, int dx, int dy, const RECT *r, const RECT *clip, HRGN upd, RECT *ur, UINT fl)
{
    scroll_args a = { h, NULL, dx, dy, r, clip, upd, ur, fl };
    const int t = (int)SYS(NtScrollWindow, &a);
    deliver_sent();
    return t;
}
BOOL WINAPI ScrollWindow(HWND h, int dx, int dy, const RECT *r, const RECT *clip) { return ScrollWindowEx(h, dx, dy, r, clip, NULL, NULL, r ? 6 : 7) != 0; }     /* SW_INVALIDATE | SW_ERASE, and SW_SCROLLCHILDREN for a whole window */
BOOL WINAPI ScrollDC(HDC dc, int dx, int dy, const RECT *r, const RECT *clip, HRGN upd, RECT *ur)
{
    scroll_args a = { NULL, dc, dx, dy, r, clip, upd, ur, 0 };
    return dc && SYS(NtScrollWindow, &a) != 0;
}

/* ==== Portals drawing for the built-in controls =========================== */
void pd_fill(HDC dc, int l, int t, int r, int b, u32 c) { int a[16] = { l, t, r, b, (int)c }; SYS(NtPortalsDraw, dc, PD_FILL, a); }
void pd_round(HDC dc, int op, int l, int t, int r, int b, int rad, u32 c) { int a[16] = { l, t, r, b, rad, (int)c }; SYS(NtPortalsDraw, dc, op, a); }
void pd_frame(HDC dc, int l, int t, int r, int b, u32 c) { int a[16] = { l, t, r, b, (int)c }; SYS(NtPortalsDraw, dc, PD_FRAME, a); }
void pd_circle(HDC dc, float cx, float cy, float rad, u32 c)
{
    int a[16] = { (int)(cx * 16), (int)(cy * 16), (int)(rad * 16), (int)c };
    SYS(NtPortalsDraw, dc, PD_CIRCLE16, a);
}
void pd_line(HDC dc, float x0, float y0, float x1, float y1, u32 c)
{
    int a[16] = { (int)(x0 * 16), (int)(y0 * 16), (int)(x1 * 16), (int)(y1 * 16), (int)c };
    SYS(NtPortalsDraw, dc, PD_LINE16, a);
}
void pd_icon(HDC dc, int x, int y, int size, int kind, const char *name)
{
    int a[16] = { x, y, size, kind };
    wchar w[40];
    a2w(name ? name : "A", w, 40);
    SYS(NtPortalsDraw, dc, PD_ICON, a, w, wlen(w));
}
void pd_text(HDC dc, int x, int y, u32 c, const wchar *t, int n) { int a[16] = { x, y, (int)c }; SYS(NtPortalsDraw, dc, PD_TEXT, a, t, KA((s64)n)); }
void pd_text_ex(HDC dc, int x, int y, u32 c, const wchar *t, int n, int flags) { int a[16] = { x, y, (int)c, flags }; SYS(NtPortalsDraw, dc, PD_TEXT, a, t, KA((s64)n)); }
int pd_layout(HDC dc, const wchar *t, int n, int flags, int *out)
{
    tl_args a = { .hdc = dc, .s = t, .n = n, .flags = flags, .out = out };
    return n > 0 ? (int)SYS(NtTextLayout, TL_CARETS, &a) - 1 : -1;
}
int pd_unit_widths(HDC dc, const wchar *t, int n, int *out)
{
    if (n > 0 && n <= 8192 && w32_text_complex(t, n)) {                         /* laid out as a whole */
        int *l = proc_alloc((size_t)n * 12);
        const int ok = l && pd_layout(dc, t, n, 0, l) >= 0;
        if (ok) for (int i = 0; i < n; i++) out[i] = l[n + i] - l[i];
        proc_free(l);
        if (ok) return n;
    }
    for (int i = 0; i < n; i += 256) {
        int k = n - i < 256 ? n - i : 256;
        if (!SYS(NtTextMetrics, dc, out + i, 3, t + i, k)) { for (int j = 0; j < k; j++) out[i + j] = 7; }
    }
    return n;
}
const int *pd_widths(HDC dc)
{
    static int w[100];          /* per process; the controls use one font at a time */
    if (!SYS(NtPortalsDraw, dc, PD_WIDTHS, w)) { for (int i = 0; i < 95; i++) w[i] = 7; w[95] = 16; w[96] = 12; }
    return w;
}

/* ==== OpenGL (../../opengl): pixel formats and SwapBuffers ================
 * As on Windows these gdi32 functions belong to the OpenGL implementation:
 * they forward to opengl32.dll (C:\PORTALS\SYSTEM), loaded on first use. */
void *WINAPI LoadLibraryA(const char *name);
void *WINAPI GetProcAddress(void *h, const char *name);
static void *ogl_proc(const char *name)
{
    static void *dll;
    if (!dll) dll = LoadLibraryA("opengl32.dll");
    return dll ? GetProcAddress(dll, name) : NULL;
}
static int WINAPI ChoosePixelFormat(HDC dc, const void *pfd) { int (WINAPI *f)(HDC, const void *) = ogl_proc("wglChoosePixelFormat"); return f ? f(dc, pfd) : 0; }
static int WINAPI DescribePixelFormat(HDC dc, int fmt, UINT size, void *pfd) { int (WINAPI *f)(HDC, int, UINT, void *) = ogl_proc("wglDescribePixelFormat"); return f ? f(dc, fmt, size, pfd) : 0; }
static int WINAPI GetPixelFormat(HDC dc) { int (WINAPI *f)(HDC) = ogl_proc("wglGetPixelFormat"); return f ? f(dc) : 0; }
static BOOL WINAPI SetPixelFormat(HDC dc, int fmt, const void *pfd) { BOOL (WINAPI *f)(HDC, int, const void *) = ogl_proc("wglSetPixelFormat"); return f ? f(dc, fmt, pfd) : FALSE; }
static BOOL WINAPI SwapBuffers(HDC dc) { BOOL (WINAPI *f)(HDC) = ogl_proc("wglSwapBuffers"); return f ? f(dc) : FALSE; }
static HWND WINAPI WindowFromDC(HDC dc) { return (HWND)SYS(NtObjInfo, 2, dc); }

/* ==== shared window surfaces (kernel/share.c) =============================
 * Portals' own gdi32 exports for opengl32.dll, d3d9.dll and dxgi.dll (they look them up with GetProcAddress and
 * fall back to SetDIBitsToDevice): a window's present buffers, rendered into by the process and read by the
 * compositor. GdiSurfaceCreate returns w * h u32 pixels (0xAARRGGBB) or NULL; GdiSurfaceFlip shows buffer
 * `index` (flags: 1 = row 0 is the bottom line, 2 = copy into the window's surface) and returns 1 when the
 * compositor now reads the buffer, 2 when it was copied, 0 on failure. GdiSurfaceFree unmaps and frees a
 * buffer; one whose window was destroyed stays valid memory until then. */
GUI_SYSCALL(NtSurface, 0x10D3);
static void *WINAPI GdiSurfaceCreate(HWND hwnd, int index, int w, int h) { return (void *)SYS(NtSurface, SF_CREATE, hwnd, index, w, h); }
static int WINAPI GdiSurfaceFlip(HWND hwnd, int index, DWORD flags) { return (int)SYS(NtSurface, SF_FLIP, hwnd, index, flags); }
static BOOL WINAPI GdiSurfaceFree(void *pixels) { return (BOOL)SYS(NtSurface, SF_FREE, 0, pixels); }
static DWORD WINAPI GdiSurfaceStats(int which) { return (DWORD)SYS(NtSurface, SF_STATS, 0, which); }

#define E(n) { #n, (void *)n }
static const export_t gdi32_exports[] = {
    E(ChoosePixelFormat), E(DescribePixelFormat), E(GetPixelFormat), E(SetPixelFormat), E(SwapBuffers),
    E(GdiSurfaceCreate), E(GdiSurfaceFlip), E(GdiSurfaceFree), E(GdiSurfaceStats),
    E(BitBlt), E(CreateBitmap), E(CreateBitmapIndirect), E(CreateDIBPatternBrushPt), E(MaskBlt), E(GetGraphicsMode), E(GetBrushOrgEx), E(GetPolyFillMode), E(GetDCBrushColor), E(GetDCPenColor),
    { "GdiAlphaBlend", (void *)AlphaBlend }, { "GdiTransparentBlt", (void *)TransparentBlt }, { "GdiGradientFill", (void *)GradientFill }, E(CreateBrushIndirect), E(CreateCompatibleBitmap), E(CreateCompatibleDC), E(CreateDCA),
    E(CreateDCW), E(CreateDIBSection), E(CreateFontA), E(CreateFontIndirectA), E(CreateFontIndirectW), E(CreateFontW),
    E(CreateHatchBrush), E(CreatePatternBrush), E(CreatePen), E(CreatePenIndirect), E(CreateRectRgn),
    E(CreateRectRgnIndirect), E(CreateSolidBrush), E(DeleteDC), E(DeleteObject), E(Ellipse), E(ExcludeClipRect),
    E(ExtCreatePen), E(ExtTextOutA), E(ExtTextOutW), E(GdiFlush), E(GetBkColor), E(GetBkMode), E(GetCharWidth32W),
    { "GetCharWidthW", (void *)GetCharWidth32W }, E(GetClipBox), E(GetCurrentObject), E(GetCurrentPositionEx),
    E(GetDIBits), E(GetDeviceCaps), E(GetGlyphIndicesW), E(GetMapMode), E(GetObjectA), E(GetObjectType), E(GetObjectW), E(GetPixel),
    E(GetROP2), E(GetStockObject), E(GetStretchBltMode), E(GetTextAlign), E(GetTextColor), E(GetTextExtentExPointW),
    E(GetTextExtentPoint32A), E(GetTextExtentPoint32W), { "GetTextExtentPointA", (void *)GetTextExtentPoint32A },
    { "GetTextExtentPointW", (void *)GetTextExtentPoint32W }, E(GetTextFaceW), E(GetTextMetricsA), E(GetTextMetricsW),
    E(IntersectClipRect), E(LineTo), E(MoveToEx), E(OffsetViewportOrgEx), E(PatBlt), E(Polygon), E(Polyline),
    E(PolylineTo), E(Rectangle), E(RestoreDC), E(RoundRect), E(SaveDC), E(SelectClipRgn), E(SelectObject),
    E(SetBkColor), E(SetBkMode), E(SetBrushOrgEx), E(SetDCBrushColor), E(SetDCPenColor), E(SetDIBits),
    E(SetDIBitsToDevice), E(SetGraphicsMode), E(SetMapMode), E(SetPixel), E(SetPixelV), E(SetPolyFillMode),
    E(SetROP2), E(SetStretchBltMode), E(SetTextAlign), E(SetTextColor), E(SetViewportOrgEx), E(SetWindowOrgEx),
    E(StretchBlt), E(StretchDIBits), E(TextOutA), E(TextOutW),
    { NULL, NULL }
};
USER_DLL(gdi32, "gdi32.dll", gdi32_exports);

/* user32.dll: WindowFromDC (the DC is a GDI object, so it lives here) */
static const export_t user32_dc_exports[] = { E(ScrollDC), E(WindowFromDC), { NULL, NULL } };
USER_DLL(user32_dc, "user32.dll", user32_dc_exports);

/* msimg32.dll */
static const export_t msimg32_exports[] = { E(AlphaBlend), E(GradientFill), E(TransparentBlt), { NULL, NULL } };
USER_DLL(msimg32, "msimg32.dll", msimg32_exports);
