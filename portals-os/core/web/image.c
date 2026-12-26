/*
 * image.c - pictures: PNG (the reader of win32/gui/user/png.c), JPEG (the
 * decoder of win32/mf/user/jpegdec.c), GIF with animation and BMP (here).
 * Sizes are bounded before anything is allocated. Not done: WebP, AVIF, SVG
 * files, ICO.
 */
#include "wint.h"
#include "../win32/gui/user/png.h"

typedef struct jpeg_info { int width, height, components; } jpeg_info_t;       /* win32/mf/user/codec.h */
int jpeg_info(const u8 *p, int n, jpeg_info_t *info);
int jpeg_decode(const u8 *p, int n, u8 *out, int stride, int maxw, int maxh, jpeg_info_t *info);
#define MAX_SIDE 16384
#define MAX_PIXELS (24 * 1024 * 1024)
static int size_ok(int w, int h) { return w > 0 && h > 0 && w <= MAX_SIDE && h <= MAX_SIDE && (s64)w * h <= MAX_PIXELS; }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | (u32)p[3]; }
static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u32 le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }

/* ---- GIF (87a, 89a) ---- */
typedef struct { const u8 *p, *end; int left; u32 bits; int nb; } Gs;           /* the data sub-blocks */
static int gif_code(Gs *s, int width)
{
    while (s->nb < width) {
        if (!s->left) { if (s->p >= s->end || !*s->p) return -1; s->left = *s->p++; }
        if (s->p >= s->end) return -1;
        s->bits |= (u32)*s->p++ << s->nb; s->nb += 8; s->left--;
    }
    int c = (int)(s->bits & ((1u << width) - 1));
    s->bits >>= width; s->nb -= width;
    return c;
}
static void gif_lzw(Gs *s, int min, u8 *out, int total)      /* what is missing stays 0 */
{
    static u16 prev[4096]; static u8 suf[4096], stack[4097];
    int clear = 1 << min, next = clear + 2, width = min + 1, old = -1, first = 0, n = 0;
    for (int i = 0; i < clear; i++) { prev[i] = 0; suf[i] = (u8)i; }
    while (n < total) {
        int c = gif_code(s, width), sp = 0, in = c;
        if (c < 0 || c == clear + 1) break;
        if (c == clear) { next = clear + 2; width = min + 1; old = -1; continue; }
        if (old < 0) { if (c >= clear) break; out[n++] = (u8)c; old = first = c; continue; }
        if (c > next) break;
        if (c == next) { stack[sp++] = (u8)first; c = old; }
        while (c >= clear && sp < 4096) { stack[sp++] = suf[c]; c = prev[c]; }
        first = suf[c]; stack[sp++] = (u8)first;
        while (sp && n < total) out[n++] = stack[--sp];
        if (next < 4096) { prev[next] = (u16)old; suf[next++] = (u8)first; if (next == 1 << width && width < 12) width++; }
        old = in;
    }
}
static int gif(Mem *m, const u8 *d, int n, Image *im)
{
    if (n < 13) return 0;
    int W = (int)le16(d + 6), H = (int)le16(d + 8), at = 13, trans = -1, delay = 0, disp = 0, cap = 0, capd = 0, ndelay = 0;
    if (!size_ok(W, H)) return 0;
    const u8 *gp = NULL, *lp;
    if (d[10] & 0x80) { gp = d + 13; at += 3 << ((d[10] & 7) + 1); if (at > n) return 0; }
    int gn = 2 << (d[10] & 7);
    size_t np = (size_t)W * (size_t)H;
    u32 *cv = wan(m, np, 4), *save = NULL;
    u8 *idx = NULL;
    size_t total = 0;
    while (at < n) {
        int c = d[at++];
        if (c == 0x3B) break;
        if (c == 0x21) {
            if (at < n && d[at] == 0xF9 && at + 6 < n && d[at + 1] == 4) { disp = d[at + 2] >> 2 & 7; delay = (int)le16(d + at + 3) * 10; trans = d[at + 2] & 1 ? d[at + 5] : -1; }
            at++;
            while (at < n && d[at]) at += d[at] + 1;
            at++;
            continue;
        }
        if (c != 0x2C || at + 9 > n) break;
        int x = (int)le16(d + at), y = (int)le16(d + at + 2), w = (int)le16(d + at + 4), h = (int)le16(d + at + 6), f = d[at + 8], pn = gn;
        at += 9;
        lp = gp;
        if (f & 0x80) { lp = d + at; pn = 2 << (f & 7); at += 3 * pn; if (at > n) break; }
        if (at >= n) break;
        int min = d[at++];
        if (!lp || min < 2 || min > 8 || !size_ok(w, h) || total + np > MAX_PIXELS) break;
        idx = wan(m, (size_t)w * (size_t)h, 1);
        Gs s = { d + at, d + n, 0, 0, 0 };
        gif_lzw(&s, min, idx, w * h);
        while (at < n && d[at]) at += d[at] + 1;
        at++;
        if (disp == 3) { if (!save) save = wan(m, np, 4); memcpy(save, cv, np * 4); }
        for (int r = 0, row = 0, pass = f & 0x40 ? 0 : 4; r < h; r++) {      /* interlaced: rows 0, 8, .. 4, 12, .. 2, 6, .. 1, 3, .. */
            int yy = y + row;
            if (yy < H) for (int k = 0; k < w && x + k < W; k++) { int v = idx[(size_t)r * (size_t)w + (size_t)k]; if (v != trans && v < pn) cv[(size_t)yy * (size_t)W + (size_t)(x + k)] = 0xFF000000u | (u32)lp[3 * v] << 16 | (u32)lp[3 * v + 1] << 8 | lp[3 * v + 2]; }
            if (pass == 4) row++;
            else { static const u8 st[4] = { 8, 8, 4, 2 }, be[5] = { 0, 4, 2, 1, 0 }; row += st[pass]; while (row >= h && pass < 3) row = be[++pass]; if (row >= h) break; }
        }
        wf(m, idx);
        GROW(m, im->frames, im->nframes, cap);
        while (ndelay >= capd) GROW(m, im->delay, ndelay, capd);
        im->frames[im->nframes] = wan(m, np, 4);
        memcpy(im->frames[im->nframes], cv, np * 4);
        im->delay[im->nframes++] = delay < 20 ? 100 : delay;
        ndelay = im->nframes;
        total += np;
        if (disp == 2) { for (int r = y; r < y + h && r < H; r++) for (int k = x; k < x + w && k < W; k++) cv[(size_t)r * (size_t)W + (size_t)k] = 0; }
        else if (disp == 3) memcpy(cv, save, np * 4);
        trans = -1; delay = 0; disp = 0;
    }
    wf(m, cv); wf(m, save);
    if (!im->nframes) return 0;
    im->w = W; im->h = H; im->px = im->frames[0]; im->alpha = 1;
    return 1;
}
/* ---- BMP (BITMAPINFOHEADER and later; not compressed) ---- */
static int bmp(Mem *m, const u8 *d, int n, Image *im)
{
    if (n < 54) return 0;
    u32 off = le32(d + 10), hs = le32(d + 14);
    if (hs < 40 || hs > 200 || (u32)n < 14 + hs) return 0;
    int w = (int)le32(d + 18), h = (int)le32(d + 22), bpp = (int)le16(d + 28), flip = 1;
    u32 comp = le32(d + 30), used = le32(d + 46), mask[3] = { 0x7C00, 0x3E0, 0x1F };
    if (h < 0 && h > -MAX_SIDE - 1) { h = -h; flip = 0; }
    if (!size_ok(w, h) || (comp != 0 && comp != 3)) return 0;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return 0;
    u32 pal = 14 + hs, np = bpp <= 8 ? (used && used <= 256 ? used : 1u << bpp) : 0;
    if (comp == 3) { if (n < 66) return 0; for (int i = 0; i < 3; i++) mask[i] = le32(d + 54 + 4 * i); if (hs == 40) pal += 12; }
    else if (bpp == 32) { mask[0] = 0xFF0000; mask[1] = 0xFF00; mask[2] = 0xFF; }
    u32 stride = ((u32)w * (u32)bpp + 31) / 32 * 4;
    if (pal + np * 4 > (u32)n || off > (u32)n || (u64)stride * (u32)h > (u32)n - off) return 0;
    im->px = wan(m, (size_t)w * (size_t)h, 4);
    int sh[3], wd[3];
    for (int i = 0; i < 3; i++) { sh[i] = mask[i] ? __builtin_ctz(mask[i]) : 0; u32 v = mask[i] >> sh[i]; wd[i] = v ? 32 - __builtin_clz(v) : 1; }
    for (int y = 0; y < h; y++) {
        const u8 *r = d + off + (size_t)stride * (size_t)(flip ? h - 1 - y : y);
        u32 *o = im->px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            if (bpp <= 8) { u32 v = r[x * bpp / 8] >> (8 - bpp - x * bpp % 8) & ((1u << bpp) - 1); const u8 *c = d + pal + 4 * (v < np ? v : 0); o[x] = 0xFF000000u | (u32)c[2] << 16 | (u32)c[1] << 8 | c[0]; }
            else if (bpp == 24) o[x] = 0xFF000000u | (u32)r[3 * x + 2] << 16 | (u32)r[3 * x + 1] << 8 | r[3 * x];
            else { u32 v = bpp == 16 ? le16(r + 2 * x) : le32(r + 4 * x), c = 0xFF; for (int i = 0; i < 3; i++) { u32 q = (v & mask[i]) >> sh[i]; q = wd[i] >= 8 ? q >> (wd[i] - 8) : q * 255 / ((1u << wd[i]) - 1); c = c << 8 | (q & 255); } o[x] = c; }
        }
    }
    im->w = w; im->h = h;
    return 1;
}
int image_decode(Mem *m, const u8 *d, int n, Image *im)
{
    im->w = im->h = 0; im->alpha = 0;
    if (n > 24 && !memcmp(d, "\x89PNG", 4)) {
        int w, h;
        unsigned int *px;
        if (!size_ok((int)be32(d + 16), (int)be32(d + 20)) || png_decode(d, (unsigned)n, MAX_SIDE, &w, &h, &px)) return 0;
        if (m->used + (size_t)w * (size_t)h * 4 > m->limit) { free(px); return 0; }
        im->px = wan(m, (size_t)w * (size_t)h, 4);
        memcpy(im->px, px, (size_t)w * (size_t)h * 4);
        free(px);
        im->w = w; im->h = h; im->alpha = 1;
        return 1;
    }
    if (n > 4 && d[0] == 0xFF && d[1] == 0xD8) {
        jpeg_info_t ji;
        if (jpeg_info(d, n, &ji) || !size_ok(ji.width, ji.height)) return 0;
        im->px = wan(m, (size_t)ji.width * (size_t)ji.height, 4);
        if (jpeg_decode(d, n, (u8 *)im->px, ji.width * 4, ji.width, ji.height, &ji)) { wf(m, im->px); im->px = NULL; return 0; }
        im->w = ji.width; im->h = ji.height;
        return 1;
    }
    if (n > 6 && !memcmp(d, "GIF8", 4)) return gif(m, d, n, im);
    if (n > 2 && d[0] == 'B' && d[1] == 'M') return bmp(m, d, n, im);
    return 0;
}
void image_free_px(Mem *m, Image *im)
{
    if (im->nframes) { for (int i = 0; i < im->nframes; i++) wf(m, im->frames[i]); wf(m, im->frames); wf(m, im->delay); im->frames = NULL; im->delay = NULL; im->nframes = 0; }
    else wf(m, im->px);
    im->px = NULL;
}
