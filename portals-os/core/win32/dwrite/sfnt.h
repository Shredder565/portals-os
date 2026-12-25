/*
 * sfnt.h - what DirectWrite needs of a TrueType file: the table directory, cmap, hmtx, glyf outlines, names.
 * The file may come from anywhere (a program's own font file): every read goes through u8_/u16_/u32_, which answer 0
 * past the end. Fuzzed on the build machine: tests/gui/font/dwritetest.py.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

struct pt { float x, y; };
struct contour_sink { virtual ~contour_sink() {} virtual void move(pt p) = 0; virtual void line(pt p) = 0; virtual void quad(pt c, pt p) = 0; virtual void close() = 0; };

struct sfnt {
    const uint8_t *d; uint32_t n, base;
    uint32_t cmap, cmapn; int cmapfmt; bool symbol;
    uint32_t glyf, glyfn, loca, locan, hmtx, hmtxn, vmtx, vmtxn; int locfmt, nh, nv, ng, upem, asc, desc;

    unsigned u8_(uint32_t o) const { return o < n ? d[o] : 0; }
    unsigned u16_(uint32_t o) const { return n >= 2 && o <= n - 2 ? (unsigned)d[o] << 8 | d[o + 1] : 0; }
    int s16_(uint32_t o) const { return (int16_t)u16_(o); }
    uint32_t u32_(uint32_t o) const { return n >= 4 && o <= n - 4 ? (uint32_t)d[o] << 24 | (uint32_t)d[o + 1] << 16 | (uint32_t)d[o + 2] << 8 | d[o + 3] : 0; }

    static unsigned faces(const uint8_t *d, uint32_t n)      /* 0: not a font that we read */
    {
        if (n < 12) return 0;
        if (!memcmp(d, "ttcf", 4)) { const uint32_t k = (uint32_t)d[8] << 24 | (uint32_t)d[9] << 16 | (uint32_t)d[10] << 8 | d[11]; return k && k <= 256 && 12 + 4 * k <= n ? k : 0; }
        return !memcmp(d, "\0\1\0\0", 4) || !memcmp(d, "true", 4) ? 1 : 0;
    }
    uint32_t table(uint32_t tag, uint32_t *len) const         /* its place in the file; tag as in the file (big-endian order) */
    {
        const unsigned k = u16_(base + 4);
        for (unsigned i = 0; i < k; i++) {
            const uint32_t e = base + 12 + 16 * i;
            if (u32_(e) != tag) continue;
            const uint32_t o = u32_(e + 8), l = u32_(e + 12);
            if (!o || o >= n || l > n - o) return 0;
            *len = l; return o;
        }
        return 0;
    }
    #define TAG(a, b, c, e) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(e))
    bool open(const uint8_t *data, uint32_t size, unsigned face)
    {
        memset(this, 0, sizeof *this);
        const unsigned k = faces(data, size);
        if (face >= k) return false;
        d = data; n = size;
        if (!memcmp(d, "ttcf", 4)) base = u32_(12 + 4 * face);
        uint32_t l, t = table(TAG('h', 'e', 'a', 'd'), &l);
        if (!t || l < 54) return false;
        upem = (int)u16_(t + 18); locfmt = (int)u16_(t + 50);
        if (upem < 16 || upem > 16384) return false;
        if (!(t = table(TAG('m', 'a', 'x', 'p'), &l))) return false;
        ng = (int)u16_(t + 4);
        if ((t = table(TAG('h', 'h', 'e', 'a'), &l)) && l >= 36) { asc = s16_(t + 4); desc = -s16_(t + 6); nh = (int)u16_(t + 34); }
        if ((t = table(TAG('v', 'h', 'e', 'a'), &l)) && l >= 36) nv = (int)u16_(t + 34);
        hmtx = table(TAG('h', 'm', 't', 'x'), &hmtxn); vmtx = table(TAG('v', 'm', 't', 'x'), &vmtxn);
        glyf = table(TAG('g', 'l', 'y', 'f'), &glyfn); loca = table(TAG('l', 'o', 'c', 'a'), &locan);
        if (!glyf || !loca || !hmtx || !nh) return false;     /* CFF outlines are not read */
        if ((t = table(TAG('c', 'm', 'a', 'p'), &l))) {
            int best = -1;
            for (unsigned i = 0, c = u16_(t + 2); i < c && i < 64; i++) {
                const unsigned p = u16_(t + 4 + 8 * i), e = u16_(t + 6 + 8 * i);
                const uint32_t o = t + u32_(t + 8 + 8 * i);
                const int f = (int)u16_(o);
                if (o >= n || (f != 4 && f != 12 && f != 6 && f != 0)) continue;
                const int v = p == 3 && e == 10 ? 5 : p == 0 && f == 12 ? 4 : p == 3 && e == 1 ? 3 : p == 0 && f == 4 ? 2 : p == 3 && e == 0 ? 1 : 0;
                if (v > best) { best = v; cmap = o; cmapfmt = f; symbol = v == 1; }
            }
        }
        return true;
    }
    unsigned glyph(uint32_t c) const { unsigned g = lookup(c); if (!g && symbol && c < 0x100) g = lookup(0xF000 + c); return g < (unsigned)ng ? g : 0; }
    unsigned lookup(uint32_t c) const
    {
        if (!cmap) return 0;
        if (cmapfmt == 12) {
            uint32_t lo = 0, hi = u32_(cmap + 12);
            if (hi > n / 12) hi = n / 12;
            while (lo < hi) {
                const uint32_t m = (lo + hi) / 2, e = cmap + 16 + 12 * m;
                if (c < u32_(e)) hi = m; else if (c > u32_(e + 4)) lo = m + 1; else return (unsigned)(u32_(e + 8) + c - u32_(e)) & 0xFFFF;
            }
            return 0;
        }
        if (c > 0xFFFF) return 0;
        if (cmapfmt == 0) return c < 256 ? u8_(cmap + 6 + c) : 0;
        if (cmapfmt == 6) { const unsigned f = u16_(cmap + 6), k = u16_(cmap + 8); return c >= f && c - f < k ? u16_(cmap + 10 + 2 * (c - f)) : 0; }
        const unsigned sx = u16_(cmap + 6) & ~1u;
        unsigned lo = 0, hi = sx / 2;
        while (lo < hi) { const unsigned m = (lo + hi) / 2; if (u16_(cmap + 14 + 2 * m) < c) lo = m + 1; else hi = m; }
        if (lo >= sx / 2) return 0;
        const uint32_t e = cmap + 14 + 2 * lo, st = u16_(e + sx + 2), ro = u16_(e + 3 * sx + 2);
        if (c < st) return 0;
        if (!ro) return (c + u16_(e + 2 * sx + 2)) & 0xFFFF;
        const unsigned g = u16_(e + 3 * sx + 2 + ro + 2 * (c - st));
        return g ? (g + u16_(e + 2 * sx + 2)) & 0xFFFF : 0;
    }
    /* the ranges of characters that the font has: f(first, last), until it answers false */
    template <class F> void ranges(F f) const
    {
        if (cmapfmt == 12) { uint32_t k = u32_(cmap + 12); if (k > n / 12) k = n / 12; for (uint32_t i = 0; i < k; i++) { const uint32_t e = cmap + 16 + 12 * i; if (u32_(e) <= u32_(e + 4) && !f(u32_(e), u32_(e + 4))) return; } return; }
        uint32_t st = 0; bool in = false;
        for (uint32_t c = 0; c < 0x10000; c++) { const bool h = c < 0xFFFF && glyph(c); if (h && !in) { st = c; in = true; } else if (!h && in) { in = false; if (!f(st, c - 1)) return; } }
    }
    int advance(unsigned g) const { const int i = (int)g < nh ? (int)g : nh - 1; return 4u * (unsigned)i + 2 <= hmtxn ? (int)u16_(hmtx + 4u * (unsigned)i) : 0; }
    int lsb(unsigned g) const { return (int)g < nh ? s16_(hmtx + 4 * g + 2) : s16_(hmtx + 4u * (unsigned)nh + 2 * (g - (unsigned)nh)); }
    uint32_t gplace(unsigned g, uint32_t *len) const
    {
        if ((int)g >= ng) return 0;
        const uint32_t a = locfmt ? u32_(loca + 4 * g) : 2 * u16_(loca + 2 * g), b = locfmt ? u32_(loca + 4 * g + 4) : 2 * u16_(loca + 2 * g + 2);
        if ((locfmt ? 4 : 2) * (g + 2) > locan || b <= a || b > glyfn || b - a < 10) return 0;
        *len = b - a; return glyf + a;
    }
    bool box(unsigned g, int b[4]) const { uint32_t l, o = gplace(g, &l); if (!o) { b[0] = b[1] = b[2] = b[3] = 0; return false; } for (int i = 0; i < 4; i++) b[i] = s16_(o + 2 + 2 * (unsigned)i); return true; }

    /* the outline in font units, y up; m: the transform of the composite parts so far */
    struct mat { float a, b, c, d, e, f; };
    void outline(unsigned g, contour_sink &s, const mat &m, int depth, int &budget) const
    {
        uint32_t len, o = gplace(g, &len);
        if (!o || depth > 6 || --budget < 0) return;
        const uint32_t end = o + len;
        const int nc = s16_(o);
        uint32_t p = o + 10;
        if (nc < 0) {
            for (;;) {
                if (p + 4 > end) return;
                const unsigned fl = u16_(p), sub = u16_(p + 2); p += 4;
                float dx, dy, a = 1, b = 0, c = 0, e = 1;
                if (fl & 1) { dx = (float)s16_(p); dy = (float)s16_(p + 2); p += 4; } else { dx = (float)(int8_t)u8_(p); dy = (float)(int8_t)u8_(p + 1); p += 2; }
                if (!(fl & 2)) dx = dy = 0;                    /* placed by matching points: rare, not done */
                #define F2(o_) ((float)s16_(o_) / 16384.f)
                if (fl & 8) { a = e = F2(p); p += 2; } else if (fl & 0x40) { a = F2(p); e = F2(p + 2); p += 4; } else if (fl & 0x80) { a = F2(p); b = F2(p + 2); c = F2(p + 4); e = F2(p + 6); p += 8; }
                const mat q = { a * m.a + b * m.c, a * m.b + b * m.d, c * m.a + e * m.c, c * m.b + e * m.d, dx * m.a + dy * m.c + m.e, dx * m.b + dy * m.d + m.f };
                outline(sub, s, q, depth + 1, budget);
                if (!(fl & 0x20)) return;
            }
        }
        if (!nc || p + 2 * (uint32_t)nc + 2 > end) return;
        const int np = (int)u16_(p + 2 * (uint32_t)nc - 2) + 1;
        const uint32_t ends = p;
        p += 2 * (uint32_t)nc; p += 2 + u16_(p);
        if (p >= end || (uint32_t)np > 8 * 256 * (end - p)) return;
        uint8_t *fl = (uint8_t *)malloc((size_t)np); pt *q = (pt *)malloc(sizeof(pt) * (size_t)np);
        if (fl && q) {
            bool ok = true;
            for (int i = 0; i < np && ok; ) { if (p >= end) { ok = false; break; } const uint8_t f = (uint8_t)u8_(p++); fl[i++] = f; if (f & 8) for (unsigned r = u8_(p++); r && i < np; r--) fl[i++] = f; }
            int v = 0;
            for (int i = 0; i < np && ok; i++) { if (fl[i] & 2) { const int k = (int)u8_(p++); v += fl[i] & 16 ? k : -k; } else if (!(fl[i] & 16)) { v += s16_(p); p += 2; } q[i].x = (float)v; }
            v = 0;
            for (int i = 0; i < np && ok; i++) { if (fl[i] & 4) { const int k = (int)u8_(p++); v += fl[i] & 32 ? k : -k; } else if (!(fl[i] & 32)) { v += s16_(p); p += 2; } q[i].y = (float)v; }
            if (p > end) ok = false;
            for (int i = 0; i < np && ok; i++) { const pt t = q[i]; q[i].x = t.x * m.a + t.y * m.c + m.e; q[i].y = t.x * m.b + t.y * m.d + m.f; }
            for (int c = 0, st = 0; c < nc && ok; c++) {
                const int en = (int)u16_(ends + 2 * (uint32_t)c);
                if (en < st || en >= np) break;
                contour(q + st, fl + st, en - st + 1, s);
                st = en + 1;
            }
        }
        free(fl); free(q);
    }
    static pt mid(pt a, pt b) { return { (a.x + b.x) / 2, (a.y + b.y) / 2 }; }
    static void contour(const pt *q, const uint8_t *fl, int k, contour_sink &s)
    {
        if (k < 2) return;
        int st = 0; while (st < k && !(fl[st] & 1)) st++;
        const pt first = st < k ? q[st] : mid(q[0], q[k - 1]);
        const int from = st < k ? st + 1 : 0, cnt = st < k ? k - 1 : k;
        s.move(first);
        bool have = false; pt c = first;
        for (int i = 0; i < cnt; i++) {
            const int j = (from + i) % k;
            if (fl[j] & 1) { if (have) s.quad(c, q[j]); else s.line(q[j]); have = false; }
            else { if (have) s.quad(c, mid(c, q[j])); c = q[j]; have = true; }
        }
        if (have) s.quad(c, first);
        s.close();
    }
    /* the name with this number: calls f(language, UTF-16BE text, bytes) for each Windows language */
    template <class F> void names(unsigned id, F f) const
    {
        uint32_t l, t = table(TAG('n', 'a', 'm', 'e'), &l);
        if (!t) return;
        const unsigned k = u16_(t + 2); const uint32_t s = t + u16_(t + 4);
        for (unsigned i = 0; i < k; i++) {
            const uint32_t e = t + 6 + 12 * i; const unsigned len = u16_(e + 8); const uint32_t o = s + u16_(e + 10);
            if (u16_(e) == 3 && u16_(e + 6) == id && len && o < n && len <= n - o) f(u16_(e + 4), d + o, len);
        }
    }
};

/* Coverage of filled outlines (non-zero winding, as far as an accumulation buffer can tell): every edge adds its signed area. */
struct raster : contour_sink {
    int w, h, x0, y0; float *a; float sx; pt st, cur;        /* sx: 3 for the subpixels of ClearType */
    raster(int X0, int Y0, int W, int H, float SX) : w(W), h(H), x0(X0), y0(Y0), a((float *)calloc((size_t)W * (size_t)H + 2, sizeof(float))), sx(SX), st(), cur() {}
    ~raster() { free(a); }
    void edge(pt p, pt q)
    {
        if (!a || p.y == q.y || !(fabsf(p.x) < 1e6f && fabsf(p.y) < 1e6f && fabsf(q.x) < 1e6f && fabsf(q.y) < 1e6f)) return;
        float dir = 1; if (p.y > q.y) { const pt t = p; p = q; q = t; dir = -1; }
        const float k = (q.x - p.x) / (q.y - p.y);
        float x = p.x, y = p.y; if (y < 0) { x -= y * k; y = 0; }
        const int last = (int)ceilf(q.y < (float)h ? q.y : (float)h);
        for (int r = (int)y; r < last; r++) {
            const float ye = q.y < (float)(r + 1) ? q.y : (float)(r + 1), dy = ye - y;
            if (dy <= 0) continue;
            const float xn = x + k * dy; float l = x < xn ? x : xn, u = x < xn ? xn : x;
            const float v = dir * dy; float *row = a + (size_t)r * (size_t)w;
            x = xn; y = ye;
            if (l >= (float)w) continue;
            if (l < 0) l = 0;
            if (u < 0) u = 0;
            if (u > (float)w) u = (float)w;
            const int li = (int)l, ui = (int)ceilf(u);
            if (ui <= li + 1) { const float xm = (l + u) / 2 - (float)li; row[li] += v * (1 - xm); if (li + 1 < w) row[li + 1] += v * xm; }
            else {
                const float s = 1 / (u - l), a0 = 0.5f * s * ((float)(li + 1) - l) * ((float)(li + 1) - l), am = 0.5f * s * (u - (float)(ui - 1)) * (u - (float)(ui - 1));
                if (li < w) row[li] += v * a0;
                if (ui == li + 2) { if (li + 1 < w) row[li + 1] += v * (1 - a0 - am); }
                else { const float a1 = s * ((float)li + 1.5f - l); if (li + 1 < w) row[li + 1] += v * (a1 - a0); for (int i = li + 2; i < ui - 1 && i < w; i++) row[i] += v * s; const float a2 = a1 + (float)(ui - li - 3) * s; if (ui - 1 < w) row[ui - 1] += v * (1 - a2 - am); }
                if (ui < w) row[ui] += v * am;
            }
        }
    }
    pt in(pt p) const { return { (p.x - (float)x0) * sx, p.y - (float)y0 }; }
    void move(pt p) override { st = cur = in(p); }
    void line(pt p) override { p = in(p); edge(cur, p); cur = p; }
    void quad(pt c, pt p) override
    {
        c = in(c); p = in(p);
        const float dd = fabsf(cur.x - 2 * c.x + p.x) + fabsf(cur.y - 2 * c.y + p.y);
        int k = 1 + (int)sqrtf(dd < 1e6f ? dd * 1.5f : 0); if (k > 64) k = 64;
        const pt b = cur;
        for (int i = 1; i <= k; i++) { const float t = (float)i / (float)k, u = 1 - t; const pt q = { u * u * b.x + 2 * u * t * c.x + t * t * p.x, u * u * b.y + 2 * u * t * c.y + t * t * p.y }; edge(cur, q); cur = q; }
    }
    void close() override { edge(cur, st); cur = st; }
    void out(uint8_t *to, size_t pitch) const                  /* 0..255 */
    {
        for (int y = 0; y < h; y++) { float s = 0; for (int x = 0; x < w; x++) { s += a ? a[(size_t)y * (size_t)w + (size_t)x] : 0; const float v = fabsf(s) * 255 + 0.5f; to[(size_t)y * pitch + (size_t)x] = (uint8_t)(v > 255 ? 255 : v); } }
    }
};
