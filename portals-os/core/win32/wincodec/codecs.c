/*
 * codecs.c - the picture formats of windowscodecs.dll. PNG and JPEG are read by the decoders the rest of Portals uses
 * (win32/gui/user/png.c, win32/mf/user/jpegdec.c; built into the DLL with PORTALS_PLAIN_DLL); BMP reading and the PNG
 * writer are here. Built on the build machine too, with the sanitizers: tests/d2d/unit/codectest.c.
 */
#include "codecs.h"
#include <stdlib.h>
#include <string.h>
#include "../gui/user/png.h"
#include "../../net/http/inflate.h"

typedef uint8_t b8; typedef uint32_t b32;
typedef struct { int width, height, components; } jinfo;    /* jpeg_info_t of codec.h */
int jpeg_info(const b8 *p, int n, jinfo *info);
int jpeg_decode(const b8 *p, int n, b8 *out, int stride, int maxw, int maxh, jinfo *info);
#define MAXSIDE 32767

static b32 be32(const b8 *p) { return (b32)p[0] << 24 | (b32)p[1] << 16 | (b32)p[2] << 8 | p[3]; }
static b32 le32(const b8 *p) { return (b32)p[3] << 24 | (b32)p[2] << 16 | (b32)p[1] << 8 | p[0]; }
static b32 le16(const b8 *p) { return (b32)p[1] << 8 | p[0]; }

int pic_png(const b8 *p, b32 n, picture *o)
{
    unsigned *px;
    if (n < 33 || png_decode(p, n, MAXSIDE, &o->w, &o->h, &px)) return -1;
    o->px = px; o->dpix = o->dpiy = 96;
    int alpha = p[25] & 4;                                    /* the colour type */
    for (b32 at = 33; at + 12 <= n; ) {                      /* png_decode has checked the chunks */
        const b32 k = be32(p + at);
        if (!memcmp(p + at + 4, "IDAT", 4)) break;
        if (!memcmp(p + at + 4, "tRNS", 4)) alpha = 1;
        if (!memcmp(p + at + 4, "pHYs", 4) && k == 9 && p[at + 16] == 1 && be32(p + at + 8) && be32(p + at + 12)) { o->dpix = be32(p + at + 8) * 0.0254; o->dpiy = be32(p + at + 12) * 0.0254; }
        at += k + 12;
    }
    o->kind = alpha ? PIC_BGRA : p[25] == 0 ? PIC_GRAY : PIC_BGR;
    return 0;
}
int pic_jpeg(const b8 *p, b32 n, picture *o)
{
    jinfo i;
    if (n > 0x7FFFFFFF || jpeg_info(p, (int)n, &i) || i.width <= 0 || i.height <= 0 || i.width > MAXSIDE || i.height > MAXSIDE) return -1;
    o->px = calloc((size_t)i.width * (size_t)i.height, 4);
    if (!o->px) return -1;
    if (jpeg_decode(p, (int)n, (b8 *)o->px, i.width * 4, i.width, i.height, &i)) { free(o->px); o->px = NULL; return -1; }
    o->w = i.width; o->h = i.height; o->dpix = o->dpiy = 96; o->kind = i.components == 1 ? PIC_GRAY : PIC_BGR;
    if (n > 20 && !memcmp(p + 6, "JFIF", 5) && p[2] == 0xFF && p[3] == 0xE0) {
        const b32 x = (b32)p[14] << 8 | p[15], y = (b32)p[16] << 8 | p[17]; const double k = p[13] == 1 ? 1 : p[13] == 2 ? 2.54 : 0;
        if (k > 0 && x && y) { o->dpix = x * k; o->dpiy = y * k; }
    }
    return 0;
}
int pic_bmp(const b8 *p, b32 n, picture *o)
{
    if (n < 26 || p[0] != 'B' || p[1] != 'M') return -1;
    const b32 off = le32(p + 10), hs = le32(p + 14), old = hs == 12;
    if ((!old && hs < 40) || hs > n - 14) return -1;
    const int32_t W = old ? (int32_t)le16(p + 18) : (int32_t)le32(p + 18), H0 = old ? (int32_t)le16(p + 20) : (int32_t)le32(p + 22);
    const b32 bits = old ? le16(p + 24) : le16(p + 28), comp = old ? 0 : le32(p + 30);
    if (W <= 0 || W > MAXSIDE || !H0 || H0 > MAXSIDE || H0 < -MAXSIDE) return -1;
    const int H = H0 < 0 ? -H0 : H0;
    if (!(bits == 1 || bits == 4 || bits == 8 || bits == 16 || bits == 24 || bits == 32) || (comp != 0 && !((comp == 3 || comp == 6) && (bits == 16 || bits == 32)))) return -1;
    b32 mask[4] = { 0x7C00, 0x3E0, 0x1F, 0 }, pal[256] = { 0 };
    if (bits == 32) { mask[0] = 0xFF0000; mask[1] = 0xFF00; mask[2] = 0xFF; }
    if (comp) { if (n < 14 + 40 + 12) return -1; for (int i = 0; i < 3; i++) mask[i] = le32(p + 54 + 4 * i); if (hs >= 56 || comp == 6) { if (n < 70) return -1; mask[3] = le32(p + 66); } }
    if (bits <= 8) {
        const b32 used = old ? 0 : le32(p + 46), at = 14 + hs, sz = old ? 3 : 4; b32 k = used && used < 1u << bits ? used : 1u << bits;
        for (b32 i = 0; i < k && at + sz * i + sz <= n; i++) pal[i] = 0xFF000000u | (le16(p + at + sz * i) | (b32)p[at + sz * i + 2] << 16);
    }
    const size_t row = ((size_t)W * bits + 31) / 32 * 4;
    if (off > n || row * (size_t)H > n - off + (row - ((size_t)W * bits + 7) / 8)) return -1;      /* the padding of the last row may be missing */
    b32 *px = malloc((size_t)W * (size_t)H * 4);
    if (!px) return -1;
    int sh[4], wd[4];
    for (int i = 0; i < 4; i++) { sh[i] = 0; wd[i] = 0; b32 m = mask[i]; if (m) { while (!(m & 1)) { m >>= 1; sh[i]++; } while (m & 1) { m >>= 1; wd[i]++; } } }
    b32 any = 0;
    for (int y = 0; y < H; y++) {
        const b8 *s = p + off + row * (size_t)(H0 < 0 ? y : H - 1 - y); b32 *d = px + (size_t)y * (size_t)W;
        for (int x = 0; x < W; x++) {
            if (bits <= 8) d[x] = pal[s[(size_t)x * bits / 8] >> (8 - bits - (b32)x * bits % 8) & ((1u << bits) - 1)] | 0xFF000000u;
            else if (bits == 24) d[x] = 0xFF000000u | (b32)s[3 * x + 2] << 16 | (b32)s[3 * x + 1] << 8 | s[3 * x];
            else {
                const b32 v = bits == 16 ? le16(s + 2 * x) : le32(s + 4 * x); b32 c[4];
                for (int i = 0; i < 4; i++) { const b32 q = wd[i] ? (v & mask[i]) >> sh[i] : 0; c[i] = !wd[i] ? (i == 3 ? 255 : 0) : wd[i] >= 8 ? q >> (wd[i] - 8) : q * 255 / ((1u << wd[i]) - 1); }
                if (wd[3]) any |= c[3];
                d[x] = c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
            }
        }
    }
    if (wd[3] && !any) { for (size_t i = 0; i < (size_t)W * (size_t)H; i++) px[i] |= 0xFF000000u; }
    o->w = W; o->h = H; o->px = px; o->kind = wd[3] && any ? PIC_BGRA : bits == 32 ? PIC_BGRX : PIC_BGR; o->dpix = o->dpiy = 96;
    if (!old && (int32_t)le32(p + 38) > 0 && (int32_t)le32(p + 42) > 0) { o->dpix = le32(p + 38) * 0.0254; o->dpiy = le32(p + 42) * 0.0254; }
    return 0;
}

/* ==== writing ============================================================== */
typedef struct { b8 *p; size_t n, cap; b32 acc; int bits, bad; } bytes_out;
static void need(bytes_out *o, size_t k) { if (o->n + k <= o->cap || o->bad) return; const size_t c = o->cap * 2 + k + 1024; b8 *q = realloc(o->p, c); if (!q) { o->bad = 1; return; } o->p = q; o->cap = c; }
static void put(bytes_out *o, const void *d, size_t k) { need(o, k); if (!o->bad) { memcpy(o->p + o->n, d, k); o->n += k; } }
static void bit(bytes_out *o, b32 v, int k) { o->acc |= v << o->bits; o->bits += k; if (o->bits >= 8) { need(o, 4); while (o->bits >= 8) { if (!o->bad) o->p[o->n++] = (b8)o->acc; o->acc >>= 8; o->bits -= 8; } } }
static b32 rev(b32 v, int k) { b32 r = 0; while (k--) { r = r << 1 | (v & 1); v >>= 1; } return r; }
static void lit(bytes_out *o, int s) { if (s < 144) bit(o, rev((b32)s + 48, 8), 8); else if (s < 256) bit(o, rev((b32)s + 256, 9), 9); else if (s < 280) bit(o, rev((b32)s - 256, 7), 7); else bit(o, rev((b32)s - 88, 8), 8); }
static void match(bytes_out *o, int l, int d)                /* 3..258 bytes from d back */
{
    int e = 0, v = l - 3;                                    /* e: extra bits */
    if (l == 258) lit(o, 285);
    else { if (v >= 8) while (v >> (e + 3)) e++; lit(o, 257 + 4 * e + (v >> e)); if (e) bit(o, (b32)v & ((1u << e) - 1), e); }
    v = d - 1; e = 0;
    while (v >> (e + 2)) e++;
    bit(o, rev((b32)(e ? 2 * e + (v >> e) : v), 5), 5);
    if (e) bit(o, (b32)v & ((1u << e) - 1), e);
}
b8 *zlib_pack(const b8 *p, size_t n, size_t *size)
{
    enum { HB = 15, WIN = 32768 };
    bytes_out o = { NULL, 0, 0, 0, 0, 0 };
    int32_t *head = malloc(sizeof *head << HB), *prev = malloc(sizeof *prev * WIN);
    if (!head || !prev || n > 0x7FFFFF00u) { free(head); free(prev); return NULL; }
    for (int i = 0; i < 1 << HB; i++) head[i] = -1;
    put(&o, "\x78\x01", 2); bit(&o, 1, 1); bit(&o, 1, 2);    /* the last block, fixed codes */
    #define HASH(q) (((b32)(q)[0] | (b32)(q)[1] << 8 | (b32)(q)[2] << 16) * 2654435761u >> (32 - HB))
    for (size_t i = 0; i < n; ) {
        int best = 0, from = 0;
        if (i + 3 <= n) {
            const int max = n - i > 258 ? 258 : (int)(n - i); int32_t c = head[HASH(p + i)];
            for (int tries = 24; c >= 0 && i - (size_t)c <= WIN - 1 && tries--; c = prev[c & (WIN - 1)]) {
                if (best && p[(size_t)c + (size_t)best] != p[i + (size_t)best]) continue;
                int k = 0; while (k < max && p[(size_t)c + (size_t)k] == p[i + (size_t)k]) k++;
                if (k > best) { best = k; from = (int)(i - (size_t)c); if (k == max) break; }
            }
        }
        int step = best >= 4 || (best == 3 && from < 4096) ? best : 1;
        if (step > 1) match(&o, best, from); else lit(&o, p[i]);
        for (; step--; i++) if (i + 3 <= n) { const b32 h = HASH(p + i); prev[i & (WIN - 1)] = head[h]; head[h] = (int32_t)i; }
    }
    lit(&o, 256); if (o.bits) bit(&o, 0, 8 - o.bits);
    b32 a = 1, b = 0; for (size_t i = 0; i < n; ) { size_t k = n - i > 5000 ? 5000 : n - i; while (k--) { a += p[i++]; b += a; } a %= 65521; b %= 65521; }
    const b8 ad[4] = { (b8)(b >> 8), (b8)b, (b8)(a >> 8), (b8)a }; put(&o, ad, 4);
    free(head); free(prev);
    if (o.bad) { free(o.p); return NULL; }
    *size = o.n;
    return o.p;
}
static void chunk(bytes_out *o, const char *tag, const b8 *d, b32 n)
{
    const b8 l[4] = { (b8)(n >> 24), (b8)(n >> 16), (b8)(n >> 8), (b8)n };
    put(o, l, 4); put(o, tag, 4); put(o, d, n);
    const b32 c = crc32_update(crc32_update(0, (const b8 *)tag, 4), d, n);
    const b8 e[4] = { (b8)(c >> 24), (b8)(c >> 16), (b8)(c >> 8), (b8)c }; put(o, e, 4);
}
b8 *png_encode(const b8 *rows, int w, int h, int ch, size_t pitch, double dpix, double dpiy, size_t *size)
{
    const size_t row = (size_t)w * (size_t)ch;
    if (w <= 0 || h <= 0 || (ch != 1 && ch != 3 && ch != 4)) return NULL;
    b8 *f = malloc((row + 1) * (size_t)h), *t = malloc(row * 5);
    if (!f || !t) { free(f); free(t); return NULL; }
    for (int y = 0; y < h; y++) {                              /* each row by the filter that leaves the smallest numbers */
        const b8 *c = rows + pitch * (size_t)y, *u = y ? c - pitch : NULL; int best = 0; b32 bs = ~0u;
        for (int k = 0; k < 5; k++) {
            b8 *d = t + row * (size_t)k; b32 s = 0;
            for (size_t i = 0; i < row; i++) {
                const int l = i >= (size_t)ch ? c[i - (size_t)ch] : 0, a = u ? u[i] : 0, q = u && i >= (size_t)ch ? u[i - (size_t)ch] : 0; int g = 0;
                if (k == 1) g = l; else if (k == 2) g = a; else if (k == 3) g = (l + a) / 2;
                else if (k == 4) { const int e = l + a - q, pa = abs(e - l), pb = abs(e - a), pc = abs(e - q); g = pa <= pb && pa <= pc ? l : pb <= pc ? a : q; }
                d[i] = (b8)(c[i] - g); s += d[i] < 128 ? d[i] : 256u - d[i];
            }
            if (s < bs) { bs = s; best = k; }
        }
        b8 *d = f + (row + 1) * (size_t)y; *d = (b8)best; memcpy(d + 1, t + row * (size_t)best, row);
    }
    size_t zn = 0; b8 *z = zlib_pack(f, (row + 1) * (size_t)h, &zn);
    free(f); free(t);
    if (!z) return NULL;
    bytes_out o = { NULL, 0, 0, 0, 0, 0 };
    #define B4(v) (b8)((b32)(v) >> 24), (b8)((b32)(v) >> 16), (b8)((b32)(v) >> 8), (b8)(v)
    const b8 ih[13] = { B4(w), B4(h), 8, ch == 1 ? 0 : ch == 3 ? 2 : 6, 0, 0, 0 };
    put(&o, "\x89PNG\r\n\x1a\n", 8); chunk(&o, "IHDR", ih, 13);
    if (dpix > 0 && dpiy > 0 && dpix < 1e6 && dpiy < 1e6) { const b32 x = (b32)(dpix / 0.0254 + 0.5), y = (b32)(dpiy / 0.0254 + 0.5); const b8 ph[9] = { B4(x), B4(y), 1 }; chunk(&o, "pHYs", ph, 9); }
    chunk(&o, "IDAT", z, (b32)zn); chunk(&o, "IEND", (const b8 *)"", 0);
    free(z);
    if (o.bad) { free(o.p); return NULL; }
    *size = o.n;
    return o.p;
}
