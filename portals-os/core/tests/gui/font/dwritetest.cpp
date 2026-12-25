/* dwritetest.cpp - win32/dwrite/sfnt.h on the build machine (dwritetest.py)
 *   dwritetest FONT SIZE GLYPH...   each glyph's picture: "g left top w h" and the coverage in hexadecimal
 *   dwritetest -fuzz N FONT         damaged copies of the font */
#include "../../../win32/dwrite/sfnt.h"
#include <stdio.h>
static uint8_t *load(const char *f, uint32_t *n) { FILE *h = fopen(f, "rb"); if (!h) exit(2); fseek(h, 0, SEEK_END); *n = (uint32_t)ftell(h); rewind(h); uint8_t *b = (uint8_t *)malloc(*n); if (fread(b, 1, *n, h) != *n) exit(2); fclose(h); return b; }
struct scaled : contour_sink {
    contour_sink &o; float k; scaled(contour_sink &s, float q) : o(s), k(q) {}
    pt f(pt p) { return { p.x * k, -p.y * k }; }
    void move(pt p) override { o.move(f(p)); } void line(pt p) override { o.line(f(p)); } void quad(pt c, pt p) override { o.quad(f(c), f(p)); } void close() override { o.close(); }
};
static uint64_t seed = 3;
static uint32_t rnd(uint32_t n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33) % n; }
int main(int c, char **v)
{
    uint32_t n; const sfnt::mat id = { 1, 0, 0, 1, 0, 0 };
    if (strcmp(v[1], "-fuzz")) {
        uint8_t *b = load(v[1], &n); sfnt f; const float size = (float)atof(v[2]);
        if (!f.open(b, n, 0)) { puts("bad"); return 1; }
        for (int i = 3; i < c; i++) {
            const unsigned g = f.glyph((uint32_t)atoi(v[i])); int q[4]; const float k = size / (float)f.upem;
            f.box(g, q);
            const int l = (int)floorf((float)q[0] * k), t = (int)floorf(-(float)q[3] * k), r = (int)ceilf((float)q[2] * k), e = (int)ceilf(-(float)q[1] * k), w = r - l, h = e - t;
            printf("%u %d %d %d %d %d ", g, f.advance(g), l, t, w, h);
            if (w > 0 && h > 0) { raster a(l, t, w, h, 1); scaled s(a, k); int bud = 128; f.outline(g, s, id, 0, bud); uint8_t *o = (uint8_t *)malloc((size_t)w * (size_t)h); a.out(o, (size_t)w); for (int j = 0; j < w * h; j++) printf("%02x", o[j]); free(o); }
            puts("");
        }
        free(b);
        return 0;
    }
    uint8_t *b = load(v[3], &n); int ok = 0; const int rounds = atoi(v[2]);
    for (int r = 0; r < rounds; r++) {
        uint32_t z = rnd(4) ? n : 1 + rnd(n); uint8_t *d = (uint8_t *)malloc(z); memcpy(d, b, z);
        for (int k = 1 + (int)rnd(12); k; k--) d[rnd(rnd(3) ? (z < 400 ? z : 400) : z)] = (uint8_t)rnd(256);
        sfnt f;
        if (f.open(d, z, rnd(2))) {
            ok++;
            for (int i = 0; i < 12; i++) { const unsigned g = i < 6 ? f.glyph(rnd(0x3000)) : rnd(70000) & 0xFFFF; raster a(-10, -60, 80, 80, 3); scaled s(a, 40.f / (float)f.upem); int bud = 128, q[4]; f.outline(g, s, id, 0, bud); f.box(g, q); f.advance(g); f.lsb(g); uint8_t o[6400]; a.out(o, 80); }
            for (unsigned i = 0; i < 24; i++) f.names(i, [](unsigned, const uint8_t *p, unsigned l) { volatile uint8_t x = p[l - 1]; (void)x; });
            if (!(r % 16)) f.ranges([](uint32_t, uint32_t) { return true; });
        }
        free(d);
    }
    free(b);
    printf("%d rounds, %d still opened\n", rounds, ok);
}
