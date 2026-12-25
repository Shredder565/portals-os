/* codectest.c - win32/wincodec/codecs.c on the build machine: pictures written as PNG and read again, BMP files of every
 * depth, damaged files. codectest DIR: writes DIR/N.png and DIR/N.raw for compare-png.py. */
#include "../../../win32/wincodec/codecs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int bad, good;
#define CHECK(c, ...) do { if (c) good++; else { bad++; printf("   FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
static uint32_t seed = 5; static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
static void le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void save(const char *dir, int i, const char *ext, const void *p, size_t n) { char t[300]; snprintf(t, sizeof t, "%s/%d.%s", dir, i, ext); FILE *f = fopen(t, "wb"); if (f) { fwrite(p, 1, n, f); fclose(f); } }
int main(int argc, char **argv)
{
    static const int sz[][3] = { { 1, 1, 4 }, { 7, 5, 3 }, { 300, 200, 4 }, { 301, 40, 3 }, { 64, 64, 1 }, { 1000, 3, 4 }, { 2, 700, 1 } }; size_t raw = 0, packed = 0;
    for (int i = 0; i < 7; i++) {
        const int w = sz[i][0], h = sz[i][1], ch = sz[i][2]; const size_t pitch = (size_t)(w * ch + 3); uint8_t *b = malloc(pitch * (size_t)h); size_t n = 0;
        for (int y = 0; y < h; y++) for (int x = 0; x < w * ch; x++) b[pitch * (size_t)y + (size_t)x] = (uint8_t)(i % 3 == 0 ? rnd(256) : i % 3 == 1 ? x / ch * 2 + y : (x / 40 + y / 30) % 2 * 200);
        uint8_t *z = png_encode(b, w, h, ch, pitch, 144, 96, &n); picture q; memset(&q, 0, sizeof q);
        CHECK(z && !pic_png(z, (uint32_t)n, &q) && q.w == w && q.h == h && q.kind == (ch == 4 ? PIC_BGRA : ch == 3 ? PIC_BGR : PIC_GRAY) && q.dpix > 143.9 && q.dpix < 144.1, "picture %d comes back (%dx%d, kind %d, %.2f dpi)", i, q.w, q.h, q.kind, q.dpix);
        int off = 0;
        for (int y = 0; q.px && y < h; y++) for (int x = 0; x < w; x++) { const uint8_t *c = b + pitch * (size_t)y + (size_t)(x * ch); const uint32_t want = ch == 1 ? 0xFF000000u | c[0] * 0x10101u : (ch == 4 ? (uint32_t)c[3] << 24 : 0xFF000000u) | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2]; if (q.px[y * w + x] != want) off++; }
        CHECK(!off, "picture %d: %d pixels differ", i, off);
        if (argc > 1 && z) { save(argv[1], i, "png", z, n); uint8_t *t = malloc((size_t)(w * h * ch) + 1); for (int y = 0; y < h; y++) memcpy(t + y * w * ch, b + pitch * (size_t)y, (size_t)(w * ch)); save(argv[1], i, "raw", t, (size_t)(w * h * ch)); free(t); }
        if (i % 3) { raw += (size_t)(w * h * ch); packed += n; }
        for (int r = 0; z && r < 300; r++) { uint8_t *d = malloc(n); memcpy(d, z, n); for (int k = 1 + (int)rnd(3); k; k--) d[rnd((uint32_t)n)] = (uint8_t)rnd(256); picture g; memset(&g, 0, sizeof g); if (!pic_png(d, (uint32_t)(rnd(3) ? n : rnd((uint32_t)n)), &g)) free(g.px); free(d); }
        free(q.px); free(z); free(b);
    }
    CHECK(packed * 4 < raw, "smooth pictures shrink: %zu bytes to %zu", raw, packed);
    static const int depth[] = { 1, 4, 8, 16, 24, 32 };
    for (int i = 0; i < 12; i++) {
        const int bits = depth[i % 6], w = 13, h = 5, up = i >= 6; const uint32_t row = (uint32_t)(w * bits + 31) / 32 * 4, cols = bits <= 8 ? 1u << bits : 0, off = 54 + 4 * cols, n = off + row * (uint32_t)h; uint8_t *f = calloc(1, n);
        memcpy(f, "BM", 2); le(f + 2, n); le(f + 10, off); le(f + 14, 40); le(f + 18, (uint32_t)w); le(f + 22, (uint32_t)(up ? -h : h)); f[26] = 1; f[28] = (uint8_t)bits;
        for (uint32_t c = 0; c < cols; c++) le(f + 54 + 4 * c, c * 0x030507u & 0xFFFFFF);
        for (uint32_t k = off; k < n; k++) f[k] = (uint8_t)rnd(256);
        picture q; memset(&q, 0, sizeof q); int wrong = 0; const int r = pic_bmp(f, n, &q);
        for (int y = 0; !r && y < h; y++) for (int x = 0; x < w; x++) {
            const uint8_t *s = f + off + row * (uint32_t)(up ? y : h - 1 - y); uint32_t want;
            if (bits <= 8) want = (uint32_t)(s[x * bits / 8] >> (8 - bits - x * bits % 8) & ((1 << bits) - 1)) * 0x030507u & 0xFFFFFF;
            else if (bits == 16) { const uint32_t v = (uint32_t)s[2 * x] | (uint32_t)s[2 * x + 1] << 8; want = (v >> 10 & 31) * 255 / 31 << 16 | (v >> 5 & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31; }
            else want = (uint32_t)s[x * bits / 8 + 2] << 16 | (uint32_t)s[x * bits / 8 + 1] << 8 | s[x * bits / 8];
            if (q.px[y * w + x] != (want | 0xFF000000u)) wrong++;
        }
        CHECK(!r && !wrong && q.w == w && q.h == h, "BMP with %d bits%s: %d, %d pixels differ", bits, up ? ", top row first" : "", r, wrong);
        free(q.px);
        for (int k = 0; k < 400; k++) { uint8_t *d = malloc(n); memcpy(d, f, n); d[rnd(rnd(2) ? 70 : n)] = (uint8_t)rnd(256); d[rnd(70)] = (uint8_t)rnd(256); picture g; memset(&g, 0, sizeof g); if (!pic_bmp(d, rnd(4) ? n : rnd(n), &g)) free(g.px); free(d); }
        free(f);
    }
    printf("%s d2d picture files: %d checks, %d failed\n", bad ? "FAIL" : "PASS", good + bad, bad);
    return bad != 0;
}
