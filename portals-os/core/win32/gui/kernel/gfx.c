/*
 * gfx.c - software drawing on 32-bit surfaces (0x00RRGGBB pixels).
 *
 * Everything the desktop and GDI draw goes through here: rectangles
 * (plain, blended, rounded with anti-aliased corners), lines, ellipses,
 * blits, stretching, text, icons and mouse pointers. Every function takes a
 * clip rectangle and never writes outside it or outside the surface.
 *
 * Text uses the console's 8x16 Portals font (src/font.c) in four sizes:
 * 1x, 2x and 4x (smoothed with the EPX/Scale2x rule, so diagonals do not
 * turn into stairs) and 3x. The UI font is proportional: each glyph's
 * advance comes from its inked columns. A fixed-pitch variant serves
 * Courier/Consolas-style requests.
 */
#include "gui.h"

/* the window manager's fonts: Segoe UI 13 px (substituted by a shipped face), bold, Consolas */
gfont g_font_ui    = { .scale = 1, .face = { 'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I' } };
gfont g_font_bold  = { .scale = 1, .bold = 1, .face = { 'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I' } };
gfont g_font_fixed = { .scale = 1, .fixed = 1, .face = { 'C', 'o', 'n', 's', 'o', 'l', 'a', 's' } };
gfont g_font_title = { .scale = 1, .face = { 'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I' } };

static u8  glyph_l[95], glyph_w[95];      /* first inked column, inked width */
static u16 g2[95][32];                    /* 16x32, bit 15 = left */
static u32 g4[95][64];                    /* 32x64, bit 31 = left */
static int gfx_ready;

/* EPX / Scale2x: each pixel becomes 2x2, corners take a neighbour's colour
 * where two neighbours agree, which rounds off diagonals. */
static void epx(const u8 *src, int w, int h, u8 *dst)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u8 P = src[y * w + x];
            u8 A = y > 0 ? src[(y - 1) * w + x] : 0, D = y < h - 1 ? src[(y + 1) * w + x] : 0;
            u8 C = x > 0 ? src[y * w + x - 1] : 0, B = x < w - 1 ? src[y * w + x + 1] : 0;
            u8 o1 = P, o2 = P, o3 = P, o4 = P;
            if (C == A && C != D && A != B) o1 = A;
            if (A == B && A != C && B != D) o2 = B;
            if (D == C && D != B && C != A) o3 = C;
            if (B == D && B != A && D != C) o4 = D;
            int W2 = w * 2;
            dst[(2 * y) * W2 + 2 * x] = o1;     dst[(2 * y) * W2 + 2 * x + 1] = o2;
            dst[(2 * y + 1) * W2 + 2 * x] = o3; dst[(2 * y + 1) * W2 + 2 * x + 1] = o4;
        }
}

/* ---- cursors: ' ' transparent, 'X' black, 'o' white -------------------- */
static const char *cur_arrow[] = {
    "X           ", "XX          ", "XoX         ", "XooX        ", "XoooX       ", "XooooX      ",
    "XoooooX     ", "XooooooX    ", "XoooooooX   ", "XooooooooX  ", "XoooooooooX ", "XooooooXXXXX",
    "XoooXooX    ", "XooX XooX   ", "XoX  XooX   ", "XX    XooX  ", "X     XooX  ", "       XooX ",
    "       XXX  ", NULL };
static const char *cur_ibeam[] = {
    "XXXX XXXX", "XoooXoooX", "XXXXoXXXX", "   XoX   ", "   XoX   ", "   XoX   ", "   XoX   ",
    "   XoX   ", "   XoX   ", "   XoX   ", "   XoX   ", "   XoX   ", "   XoX   ", "   XoX   ",
    "XXXXoXXXX", "XoooXoooX", "XXXX XXXX", NULL };
static const char *cur_hand[] = {
    "     XX          ", "    XooX         ", "    XooX         ", "    XooX         ",
    "    XooXXX       ", "    XooXooXXX    ", "    XooXooXooXX  ", " XX XooXooXooXoX ",
    "XooXXoooooooooooX", "XoooXoooooooooooX", " XooXoooooooooooX", "  XoXoooooooooooX",
    "  XooooooooooooX ", "   XoooooooooooX ", "   XooooooooooX  ", "    XoooooooooX  ",
    "    XoooooooooX  ", "     XXXXXXXXX   ", NULL };
static const char *cur_we[] = {
    "    X         X    ", "   XX         XX   ", "  XoX         XoX  ", " XooXXXXXXXXXXXooX ",
    "XoooooooooooooooooX", " XooXXXXXXXXXXXooX ", "  XoX         XoX  ", "   XX         XX   ",
    "    X         X    ", NULL };
static const char *cur_cross[] = {
    "    XoX    ", "    XoX    ", "    XoX    ", "    XoX    ", "XXXXXoXXXXX", "ooooooooooo",
    "XXXXXoXXXXX", "    XoX    ", "    XoX    ", "    XoX    ", "    XoX    ", NULL };

#define CW 24
static u8 cur_bits[CUR_COUNT][CW][CW];   /* 0 transparent, 1 black, 2 white */
static int cur_w[CUR_COUNT], cur_h[CUR_COUNT], cur_hx[CUR_COUNT], cur_hy[CUR_COUNT];

static void cur_from(int k, const char **rows, int hx, int hy)
{
    int h = 0, w = 0;
    for (; rows[h]; h++) { int n = (int)strlen(rows[h]); if (n > w) w = n; }
    for (int y = 0; y < h && y < CW; y++)
        for (int x = 0; rows[y][x] && x < CW; x++)
            cur_bits[k][y][x] = rows[y][x] == 'X' ? 1 : rows[y][x] == 'o' ? 2 : 0;
    cur_w[k] = w; cur_h[k] = h; cur_hx[k] = hx; cur_hy[k] = hy;
}

/* rotate cursor `src` by 90 or +-45 degrees around its centre into `k` */
static void cur_rotate(int k, int src, int deg)
{
    int S = 21;
    float c = 0, s = 0;
    if (deg == 90) { c = 0; s = 1; } else if (deg == 45) { c = 0.7071f; s = 0.7071f; } else { c = 0.7071f; s = -0.7071f; }
    float scx = cur_w[src] / 2.0f, scy = cur_h[src] / 2.0f;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f;
            float sx = dx * c + dy * s + scx, sy = -dx * s + dy * c + scy;
            int ix = (int)(sx + 100) - 100, iy = (int)(sy + 100) - 100;
            cur_bits[k][y][x] = (ix >= 0 && iy >= 0 && ix < cur_w[src] && iy < cur_h[src]) ? cur_bits[src][iy][ix] : 0;
        }
    cur_w[k] = S; cur_h[k] = S; cur_hx[k] = S / 2; cur_hy[k] = S / 2;
}

static void cur_circle(int k, int slash)
{
    int S = 19;
    float r = 8.5f, cx = 9.5f;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cx, d = __builtin_sqrtf(dx * dx + dy * dy);
            u8 v = 0;
            if (d <= r) v = (d >= r - 1.2f) ? 1 : (d >= r - 3.5f) ? 2 : 0;
            if (d <= r - 3.5f) v = slash ? 0 : 0;
            if (slash && d < r - 1.2f) {
                float dist = (dx - dy) * 0.7071f;
                if (dist > -1.6f && dist < 1.6f) v = 2;
            }
            if (!slash && d < r - 3.5f && d > r - 5) v = 1;
            cur_bits[k][y][x] = v;
        }
    cur_w[k] = S; cur_h[k] = S; cur_hx[k] = 9; cur_hy[k] = 9;
}

void gfx_init(void)
{
    if (gfx_ready) return;
    for (int g = 0; g < 95; g++) {
        u8 or = 0;
        for (int r = 0; r < 16; r++) or |= font8x16[g][r];
        int l = 0, rr = 7;
        if (or) { while (!(or & (0x80 >> l))) l++; while (!(or & (0x80 >> rr))) rr--; }
        glyph_l[g] = (u8)(or ? l : 0);
        glyph_w[g] = (u8)(or ? rr - l + 1 : 3);
        u8 a[16 * 8], b[32 * 16], c[64 * 32];
        for (int y = 0; y < 16; y++) for (int x = 0; x < 8; x++) a[y * 8 + x] = (font8x16[g][y] >> (7 - x)) & 1;
        epx(a, 8, 16, b);
        epx(b, 16, 32, c);
        for (int y = 0; y < 32; y++) { u16 v = 0; for (int x = 0; x < 16; x++) if (b[y * 16 + x]) v |= (u16)(0x8000 >> x); g2[g][y] = v; }
        for (int y = 0; y < 64; y++) { u32 v = 0; for (int x = 0; x < 32; x++) if (c[y * 32 + x]) v |= 0x80000000u >> x; g4[g][y] = v; }
    }
    cur_from(CUR_ARROW, cur_arrow, 0, 0);
    cur_from(CUR_UPARROW, cur_arrow, 0, 0);
    cur_from(CUR_IBEAM, cur_ibeam, 4, 8);
    cur_from(CUR_HAND, cur_hand, 5, 0);
    cur_from(CUR_SIZEWE, cur_we, 9, 4);
    cur_from(CUR_CROSS, cur_cross, 5, 5);
    cur_rotate(CUR_SIZENS, CUR_SIZEWE, 90);
    cur_rotate(CUR_SIZENWSE, CUR_SIZEWE, 45);
    cur_rotate(CUR_SIZENESW, CUR_SIZEWE, -45);
    /* SIZEALL: both arrows */
    cur_rotate(CUR_SIZEALL, CUR_SIZEWE, 90);
    {
        int o = (21 - cur_h[CUR_SIZEWE]) / 2, ox = (21 - cur_w[CUR_SIZEWE]) / 2;
        for (int y = 0; y < cur_h[CUR_SIZEWE]; y++)
            for (int x = 0; x < cur_w[CUR_SIZEWE]; x++)
                if (cur_bits[CUR_SIZEWE][y][x] && (cur_bits[CUR_SIZEALL][y + o][x + ox] != 2))
                    cur_bits[CUR_SIZEALL][y + o][x + ox] = cur_bits[CUR_SIZEWE][y][x];
    }
    cur_circle(CUR_WAIT, 0);
    cur_circle(CUR_NO, 1);
    gfx_ready = 1;
}

/* ---- rectangles ------------------------------------------------------- */
static rect_t clipto(surf_t *s, rect_t clip, rect_t r)
{
    r = r_and(r, clip);
    return r_and(r, mkrect(0, 0, s->w, s->h));
}

void g_fill(surf_t *s, rect_t clip, rect_t r, u32 c)
{
    r = clipto(s, clip, r);
    if (r_empty(&r)) return;
    for (int y = r.t; y < r.b; y++) {
        u32 *p = &SPX(s, r.l, y);
        for (int x = r.r - r.l; x > 0; x--) *p++ = c;
    }
}

void g_fill_blend(surf_t *s, rect_t clip, rect_t r, u32 c, int a)
{
    r = clipto(s, clip, r);
    if (r_empty(&r) || a <= 0) return;
    if (a >= 256) { g_fill(s, clip, r, c); return; }
    for (int y = r.t; y < r.b; y++) {
        u32 *p = &SPX(s, r.l, y);
        for (int x = r.l; x < r.r; x++, p++) *p = g_blend(*p, c, a);
    }
}

void g_pixel(surf_t *s, rect_t clip, int x, int y, u32 c)
{
    if (r_has(&clip, x, y) && x >= 0 && y >= 0 && x < s->w && y < s->h) SPX(s, x, y) = c;
}

static void pix_blend(surf_t *s, rect_t clip, int x, int y, u32 c, int a)
{
    if (a <= 0 || !r_has(&clip, x, y) || x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    u32 *p = &SPX(s, x, y);
    *p = a >= 256 ? c : g_blend(*p, c, a);
}

void g_frame(surf_t *s, rect_t clip, rect_t r, u32 c)
{
    g_fill(s, clip, mkrect(r.l, r.t, r.r, r.t + 1), c);
    g_fill(s, clip, mkrect(r.l, r.b - 1, r.r, r.b), c);
    g_fill(s, clip, mkrect(r.l, r.t, r.l + 1, r.b), c);
    g_fill(s, clip, mkrect(r.r - 1, r.t, r.r, r.b), c);
}

/* coverage (0..256) of pixel (px,py) inside a circle of radius rad at (cx,cy) */
static int cover(float px, float py, float cx, float cy, float rad)
{
    float dx = px - cx, dy = py - cy;
    float d = __builtin_sqrtf(dx * dx + dy * dy);
    float v = rad - d + 0.5f;
    if (v <= 0) return 0;
    if (v >= 1) return 256;
    return (int)(v * 256);
}

void g_fill_round(surf_t *s, rect_t clip, rect_t r, int rad, u32 c)
{
    if (rad <= 0) { g_fill(s, clip, r, c); return; }
    int w = r.r - r.l, h = r.b - r.t;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    g_fill(s, clip, mkrect(r.l, r.t + rad, r.r, r.b - rad), c);
    for (int i = 0; i < rad; i++) {
        int yt = r.t + i, yb = r.b - 1 - i;
        g_fill(s, clip, mkrect(r.l + rad, yt, r.r - rad, yt + 1), c);
        g_fill(s, clip, mkrect(r.l + rad, yb, r.r - rad, yb + 1), c);
        for (int j = 0; j < rad; j++) {
            int a = cover(j + 0.5f, i + 0.5f, (float)rad, (float)rad, (float)rad);
            pix_blend(s, clip, r.l + j, yt, c, a);
            pix_blend(s, clip, r.r - 1 - j, yt, c, a);
            pix_blend(s, clip, r.l + j, yb, c, a);
            pix_blend(s, clip, r.r - 1 - j, yb, c, a);
        }
    }
}

void g_frame_round(surf_t *s, rect_t clip, rect_t r, int rad, u32 c)
{
    if (rad <= 0) { g_frame(s, clip, r, c); return; }
    int w = r.r - r.l, h = r.b - r.t;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    g_fill(s, clip, mkrect(r.l + rad, r.t, r.r - rad, r.t + 1), c);
    g_fill(s, clip, mkrect(r.l + rad, r.b - 1, r.r - rad, r.b), c);
    g_fill(s, clip, mkrect(r.l, r.t + rad, r.l + 1, r.b - rad), c);
    g_fill(s, clip, mkrect(r.r - 1, r.t + rad, r.r, r.b - rad), c);
    for (int i = 0; i < rad; i++)
        for (int j = 0; j < rad; j++) {
            float px = j + 0.5f, py = i + 0.5f;
            int a = cover(px, py, (float)rad, (float)rad, (float)rad) - cover(px, py, (float)rad, (float)rad, rad - 1.0f);
            if (a <= 0) continue;
            pix_blend(s, clip, r.l + j, r.t + i, c, a);
            pix_blend(s, clip, r.r - 1 - j, r.t + i, c, a);
            pix_blend(s, clip, r.l + j, r.b - 1 - i, c, a);
            pix_blend(s, clip, r.r - 1 - j, r.b - 1 - i, c, a);
        }
}

void g_circle_aa(surf_t *s, rect_t clip, float cx, float cy, float rad, u32 c)
{
    int x0 = (int)(cx - rad - 1), x1 = (int)(cx + rad + 2), y0 = (int)(cy - rad - 1), y1 = (int)(cy + rad + 2);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) pix_blend(s, clip, x, y, c, cover(x + 0.5f, y + 0.5f, cx, cy, rad));
}

/* ---- lines ------------------------------------------------------------ */
void g_line(surf_t *s, rect_t clip, int x0, int y0, int x1, int y1, u32 c, int width)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy, h = width / 2;
    if (x0 == x1 || y0 == y1) {           /* fast path for horizontal and vertical lines */
        rect_t r = mkrect(rmin(x0, x1) - h, rmin(y0, y1) - h, rmax(x0, x1) - h + width, rmax(y0, y1) - h + width);
        if (width <= 1) r = x0 == x1 ? mkrect(x0, rmin(y0, y1), x0 + 1, rmax(y0, y1)) : mkrect(rmin(x0, x1), y0, rmax(x0, x1), y0 + 1);
        g_fill(s, clip, r, c);
        return;
    }
    for (int n = 0; n < 100000; n++) {        /* GDI: the last point is not drawn */
        if (x0 == x1 && y0 == y1) break;
        if (width <= 1) g_pixel(s, clip, x0, y0, c);
        else g_fill(s, clip, mkrect(x0 - h, y0 - h, x0 - h + width, y0 - h + width), c);
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* anti-aliased line (Xiaolin Wu), for icons */
void g_line_aa(surf_t *s, rect_t clip, float x0, float y0, float x1, float y1, u32 c)
{
    int steep = (y1 - y0 > 0 ? y1 - y0 : y0 - y1) > (x1 - x0 > 0 ? x1 - x0 : x0 - x1);
    float t;
    if (steep) { t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    float grad = (x1 - x0) == 0 ? 1 : (y1 - y0) / (x1 - x0), y = y0;
    for (int x = (int)x0; x <= (int)x1; x++, y += grad) {
        int iy = (int)(y + 1000) - 1000;
        int a = (int)((y - iy) * 256);
        if (steep) { pix_blend(s, clip, iy, x, c, 256 - a); pix_blend(s, clip, iy + 1, x, c, a); }
        else { pix_blend(s, clip, x, iy, c, 256 - a); pix_blend(s, clip, x, iy + 1, c, a); }
    }
}

/* ---- ellipses (GDI style: not anti-aliased) ---------------------------- */
static int span(float a, float b, float yy, float *half)
{
    if (b <= 0 || a <= 0) return 0;
    float q = yy / b;
    if (q <= -1 || q >= 1) return 0;
    *half = a * __builtin_sqrtf(1 - q * q);
    return 1;
}

void g_ellipse(surf_t *s, rect_t clip, rect_t r, int fill, u32 fc, int outline, u32 oc, int ow)
{
    float cx = (r.l + r.r) / 2.0f, cy = (r.t + r.b) / 2.0f, a = (r.r - r.l) / 2.0f, b = (r.b - r.t) / 2.0f;
    if (ow < 1) ow = 1;
    for (int y = r.t; y < r.b; y++) {
        float yy = y + 0.5f - cy, ho, hi;
        if (!span(a, b, yy, &ho)) continue;
        int xo0 = (int)(cx - ho + 0.5f), xo1 = (int)(cx + ho + 0.5f);
        if (!outline) { if (fill) g_fill(s, clip, mkrect(xo0, y, xo1, y + 1), fc); continue; }
        if (span(a - ow, b - ow, yy, &hi)) {
            int xi0 = (int)(cx - hi + 0.5f), xi1 = (int)(cx + hi + 0.5f);
            if (xi0 <= xo0) xi0 = xo0 + 1;
            if (xi1 >= xo1) xi1 = xo1 - 1;
            if (fill) g_fill(s, clip, mkrect(xi0, y, xi1, y + 1), fc);
            g_fill(s, clip, mkrect(xo0, y, xi0, y + 1), oc);
            g_fill(s, clip, mkrect(xi1, y, xo1, y + 1), oc);
        } else g_fill(s, clip, mkrect(xo0, y, xo1, y + 1), oc);
    }
}

/* ---- blits ------------------------------------------------------------ */
void g_blit(surf_t *d, rect_t clip, int dx, int dy, const surf_t *src, int sx, int sy, int w, int h)
{
    rect_t r = clipto(d, clip, mkrect(dx, dy, dx + w, dy + h));
    r = r_and(r, mkrect(dx - sx, dy - sy, dx - sx + src->w, dy - sy + src->h));
    if (r_empty(&r)) return;
    int n = r.r - r.l;
    for (int y = r.t; y < r.b; y++) {
        const u32 *sp = &SPX(src, sx + r.l - dx, sy + y - dy);
        u32 *dp = &SPX(d, r.l, y);
        if (src == d && dp > sp) memmove(dp, sp, (size_t)n * 4);
        else memmove(dp, sp, (size_t)n * 4);
    }
}

void g_stretch(surf_t *d, rect_t clip, rect_t dr, const surf_t *src, rect_t sr)
{
    int dw = dr.r - dr.l, dh = dr.b - dr.t, sw = sr.r - sr.l, sh = sr.b - sr.t;
    if (!dw || !dh || !sw || !sh) return;
    int flipx = 0, flipy = 0;
    if (dw < 0) { flipx = 1; dw = -dw; int t = dr.l; dr.l = dr.r; dr.r = t; }
    if (dh < 0) { flipy = 1; dh = -dh; int t = dr.t; dr.t = dr.b; dr.b = t; }
    rect_t r = clipto(d, clip, dr);
    if (r_empty(&r)) return;
    long long fx = ((long long)sw << 16) / dw, fy = ((long long)sh << 16) / dh;
    for (int y = r.t; y < r.b; y++) {
        int oy = y - dr.t; if (flipy) oy = dh - 1 - oy;
        int syy = sr.t + (int)((oy * fy + fy / 2) >> 16);
        if (syy < 0 || syy >= src->h) continue;
        u32 *dp = &SPX(d, r.l, y);
        for (int x = r.l; x < r.r; x++) {
            int ox = x - dr.l; if (flipx) ox = dw - 1 - ox;
            int sxx = sr.l + (int)((ox * fx + fx / 2) >> 16);
            if (sxx >= 0 && sxx < src->w) *dp = SPX(src, sxx, syy);
            dp++;
        }
    }
}

/* ---- text ------------------------------------------------------------- */
/* TrueType (font.c) when a face is loaded; the bitmap font otherwise (and
 * for the few glyphs icons draw). */
static int gi(u32 ch) { return (ch >= 32 && ch < 127) ? (int)ch - 32 : '?' - 32; }
static int bold_off(const gfont *f) { return f->scale >= 3 ? 2 : 1; }

int g_font_h(const gfont *f)
{
    finst *in = font_resolve(f);
    if (in) { int h, a, d, e, av, mw; font_info(in, &h, &a, &d, &e, &av, &mw); return h; }
    return 16 * f->scale;
}
int g_font_ascent(const gfont *f)
{
    finst *in = font_resolve(f);
    if (in) { int h, a, d, e, av, mw; font_info(in, &h, &a, &d, &e, &av, &mw); return a; }
    return 12 * f->scale;
}
void g_font_lines(const gfont *f, int *ul_y, int *ul_th, int *st_y)
{
    finst *in = font_resolve(f);
    if (in) { font_lines(in, ul_y, ul_th, st_y); return; }
    *ul_y = 13 * f->scale; *ul_th = f->scale; *st_y = 8 * f->scale;
}

static int bm_char_w(const gfont *f, u32 ch)
{
    int w;
    if (f->fixed) w = 8 * f->scale;
    else if (ch == ' ') w = 4 * f->scale;
    else if (ch == '\t') w = 16 * f->scale;
    else w = (glyph_w[gi(ch)] + 1) * f->scale;
    return w + (f->bold ? bold_off(f) : 0);
}

int g_char_w(const gfont *f, u32 ch)
{
    finst *in = font_resolve(f);
    if (in) return font_cp_w(in, ch);
    if (ch >= 0xDC00 && ch < 0xE000) return 0;          /* the second half of a surrogate pair */
    return bm_char_w(f, ch);
}

int g_text_w(const gfont *f, const wchar *s, int n)
{
    finst *in = font_resolve(f);
    if (in) return font_text_w(in, s, n);
    int w = 0;
    for (int i = 0; i < n; i++) w += g_char_w(f, s[i]);
    return w;
}

void g_unit_widths(const gfont *f, const wchar *s, int n, int *out)
{
    finst *in = font_resolve(f);
    if (in) { font_unit_widths(in, s, n, out); return; }
    for (int i = 0; i < n; i++) out[i] = g_char_w(f, s[i]);
}

static u32 glyph_row(int g, int scale, int row)     /* bits, MSB = left, width 8*scale */
{
    switch (scale) {
    case 1: return font8x16[g][row];
    case 2: return g2[g][row];
    case 4: return g4[g][row];
    default: {                                     /* 3x: nearest */
        u32 b = font8x16[g][row / 3], v = 0;
        for (int x = 0; x < 8; x++) if (b & (0x80 >> x)) v |= 7u << (21 - 3 * x);
        return v;
    }
    }
}

static void draw_glyph(surf_t *s, rect_t clip, int x, int y, int g, const gfont *f, u32 c)
{
    int sc = f->scale, W = 8 * sc, H = 16 * sc;
    int left = f->fixed ? 0 : glyph_l[g] * sc;
    rect_t cr = clipto(s, clip, mkrect(x - 8, y, x + W + 8, y + H));
    if (r_empty(&cr)) return;
    for (int r = 0; r < H; r++) {
        int yy = y + r;
        if (yy < cr.t || yy >= cr.b) continue;
        u32 bits = glyph_row(g, sc, r);
        if (!bits) continue;
        int sh = f->italic ? (H - r) * 3 / (16 * sc) * sc / 2 : 0;
        for (int i = 0; i < W; i++) {
            if (!(bits & (1u << (W - 1 - i)))) continue;
            int xx = x + i - left + sh;
            if (xx >= cr.l && xx < cr.r) SPX(s, xx, yy) = c;
            if (f->bold) { xx += bold_off(f); if (xx >= cr.l && xx < cr.r) SPX(s, xx, yy) = c; }
        }
    }
}

int g_text(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, const gfont *f, u32 c) { return g_text_ex(s, clip, x, y, t, n, f, c, 0, NULL); }
int g_text_ex(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, const gfont *f, u32 c, int flags, const int *dx)
{
    int x0 = x;
    finst *in = font_resolve(f);
    if (in) x = font_text(s, clip, x, y, t, n, in, c, flags, dx);
    else
        for (int i = 0; i < n; i++) {
            wchar ch = t[i];
            if (ch >= 0xDC00 && ch < 0xE000) continue;
            if (ch != ' ' && ch != '\t' && x < clip.r && x + 8 * f->scale + 4 > clip.l) draw_glyph(s, clip, x, y, gi(ch), f, c);
            x += dx ? dx[i] : g_char_w(f, ch);
        }
    int ul, th, st;
    g_font_lines(f, &ul, &th, &st);
    if (f->underline) g_fill(s, clip, mkrect(x0, y + ul, x, y + ul + th), c);
    if (f->strike) g_fill(s, clip, mkrect(x0, y + st, x, y + st + th), c);
    return x;
}

int g_text_a(surf_t *s, rect_t clip, int x, int y, const char *t, const gfont *f, u32 c)
{
    wchar buf[256];
    a2w(t, buf, 256);
    return g_text(s, clip, x, y, buf, wstrlen(buf), f, c);
}

int g_text_w_a(const gfont *f, const char *t)
{
    wchar buf[256];
    a2w(t, buf, 256);
    return g_text_w(f, buf, wstrlen(buf));
}

/* ---- icons ------------------------------------------------------------ */
static u32 name_color(const char *name)
{
    static const u32 pal[] = { 0xC8642A, 0x3A78C9, 0x4C9A52, 0x8E5BC4, 0xC2453B, 0x2F9AA0, 0xB8862B, 0x6A7A8C };
    u32 h = 5381;
    for (; name && *name; name++) h = h * 33 + (u8)tolower_(*name);
    return pal[h % 8];
}

/* one letter centred in a box: TrueType bold when there is a face, else the bitmap font */
static void icon_letter(surf_t *s, rect_t clip, int x, int y, int size, wchar ch, u32 col, int bold, int base_at)
{
    gfont f = g_font_bold;
    f.bold = bold;
    f.height = -(size * 62 / 100);
    finst *in = font_resolve(&f);
    if (in) {
        int w = font_cp_w(in, ch), h, a, d, e, av, mw;
        font_info(in, &h, &a, &d, &e, &av, &mw);
        int capt = font_em(in) * 70 / 100;                /* about the cap height above the baseline */
        int by = base_at ? y + base_at : y + (size + capt) / 2;
        font_text(s, clip, x + (size - w) / 2, by - a, &ch, 1, in, col, 0, NULL);
        return;
    }
    f.scale = size >= 40 ? 2 : 1;
    int w = bm_char_w(&f, ch) - (f.bold ? 1 : 0);
    int yy = base_at ? y + size - 16 * f.scale + f.scale : y + (size - 16 * f.scale) / 2 + f.scale;
    draw_glyph(s, clip, x + (size - w) / 2, yy, gi(ch), &f, col);
}

void g_icon(surf_t *s, rect_t clip, int x, int y, int size, int kind, const char *name)
{
    float c = size / 2.0f;
    switch (kind) {
    case ICON_PORTALS: {
        int g = size / 12 + 1, t = (size - g) / 2;
        g_fill_round(s, clip, mkrect(x, y, x + t, y + t), size / 10, 0xF4A55A);
        g_fill_round(s, clip, mkrect(x + t + g, y, x + size, y + t), size / 10, 0xE8731A);
        g_fill_round(s, clip, mkrect(x, y + t + g, x + t, y + size), size / 10, 0xD0601C);
        g_fill_round(s, clip, mkrect(x + t + g, y + t + g, x + size, y + size), size / 10, 0xA9481A);
        return;
    }
    case ICON_INFO: case ICON_QUESTION: case ICON_ERROR: {
        u32 col = kind == ICON_ERROR ? 0xC42B1C : 0x2F6FC0;
        g_circle_aa(s, clip, x + c, y + c, c - 0.5f, col);
        if (kind == ICON_ERROR) {
            float k = size * 0.3f;
            for (int d = -1; d <= 1; d++) {
                g_line_aa(s, clip, x + c - k + d * 0.5f, y + c - k, x + c + k + d * 0.5f, y + c + k, 0xFFFFFF);
                g_line_aa(s, clip, x + c + k + d * 0.5f, y + c - k, x + c - k + d * 0.5f, y + c + k, 0xFFFFFF);
            }
            return;
        }
        icon_letter(s, clip, x, y, size, kind == ICON_INFO ? 'i' : '?', 0xFFFFFF, 1, 0);
        return;
    }
    case ICON_WARN: {
        for (int r = 0; r < size; r++) {
            float half = (r + 1) * 0.55f;
            float l = c - half, rr = c + half;
            int il = (int)l, ir = (int)rr;
            g_fill(s, clip, mkrect(x + il + 1, y + r, x + ir, y + r + 1), 0xF2B320);
            pix_blend(s, clip, x + il, y + r, 0xF2B320, (int)((1 - (l - il)) * 256));
            pix_blend(s, clip, x + ir, y + r, 0xF2B320, (int)((rr - ir) * 256));
        }
        icon_letter(s, clip, x, y, size, '!', 0x231A13, 1, size - size / 8);
        return;
    }
    default: {
        u32 col = name_color(name);
        g_fill_round(s, clip, mkrect(x, y, x + size, y + size), size / 5, col);
        g_fill_round(s, clip, mkrect(x, y, x + size, y + size / 2), size / 5, g_blend(col, 0xFFFFFF, 40));
        g_fill(s, clip, mkrect(x, y + size / 2 - size / 5, x + size, y + size / 2), g_blend(col, 0xFFFFFF, 40));
        wchar ch = (name && *name) ? (wchar)(u8)*name : 'A';
        if (ch >= 'a' && ch <= 'z') ch = (wchar)(ch - 32);
        icon_letter(s, clip, x, y, size, ch, 0xFFFFFF, size >= 20, 0);
        return;
    }
    }
}

/* ---- mouse pointers --------------------------------------------------- */
/* a pointer that a program made (UM_CURSORIMAGE): premultiplied ARGB */
static u32 *ci_px;
static int ci_w, ci_h, ci_hx, ci_hy;
void g_cursor_image(u32 *px, int w, int h, int hx, int hy) { kg_free(ci_px); ci_px = px; ci_w = w; ci_h = h; ci_hx = hx; ci_hy = hy; }

void g_cursor_rect(int kind, int x, int y, rect_t *r)
{
    if (kind == CUR_NONE) { *r = mkrect(x, y, x, y); return; }
    if (kind == CUR_IMAGE) { *r = mkrect(x - ci_hx, y - ci_hy, x - ci_hx + ci_w, y - ci_hy + ci_h); return; }
    if (kind < 0 || kind >= CUR_COUNT) kind = 0;
    r->l = x - cur_hx[kind]; r->t = y - cur_hy[kind];
    r->r = r->l + cur_w[kind] + 1; r->b = r->t + cur_h[kind] + 1;
}

void g_cursor(surf_t *s, rect_t clip, int x, int y, int kind)
{
    if (kind == CUR_NONE) return;
    if (kind == CUR_IMAGE) {
        const rect_t a = r_and(clipto(s, clip, mkrect(0, 0, s->w, s->h)), mkrect(x - ci_hx, y - ci_hy, x - ci_hx + ci_w, y - ci_hy + ci_h));
        for (int yy = a.t; yy < a.b; yy++) for (int xx = a.l; xx < a.r; xx++) {
            const u32 p = ci_px[(yy - y + ci_hy) * ci_w + xx - x + ci_hx], inv = 255 - (p >> 24), q = SPX(s, xx, yy);
            u32 o = 0;
            for (int sh = 0; sh < 24; sh += 8) { const u32 v = (p >> sh & 255) + (q >> sh & 255) * inv / 255; o |= (v > 255 ? 255 : v) << sh; }
            SPX(s, xx, yy) = o;
        }
        return;
    }
    if (kind < 0 || kind >= CUR_COUNT) kind = 0;
    if (kind == CUR_WAIT) {
        g_circle_aa(s, clip, x + 0.5f, y + 0.5f, 9.5f, 0xFFFFFF);
        g_circle_aa(s, clip, x + 0.5f, y + 0.5f, 8.5f, TH_ACCENT);
        g_circle_aa(s, clip, x + 0.5f, y + 0.5f, 5.5f, 0xFFFFFF);
        return;
    }
    int ox = x - cur_hx[kind], oy = y - cur_hy[kind];
    for (int r = 0; r < cur_h[kind]; r++)
        for (int c = 0; c < cur_w[kind]; c++) {
            u8 v = cur_bits[kind][r][c];
            if (v) g_pixel(s, clip, ox + c, oy + r, v == 1 ? 0x000000 : 0xFFFFFF);
        }
}
