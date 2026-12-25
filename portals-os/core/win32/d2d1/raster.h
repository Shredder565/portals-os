/*
 * raster.h - Direct2D's pixels: polygons to coverage (non-zero or even-odd rule, antialiased or not), and colours onto
 * 32-bit premultiplied BGRA. A pixel row is 16 sample lines; along a line the coverage is exact to 1/256 of a pixel.
 * Nothing of Windows in here: tests/d2d/unit/geomtest.cpp.
 */
#pragma once
#include "path.h"

struct irect { int l, t, r, b; bool none() const { return l >= r || t >= b; } };
static inline irect meet(irect a, irect b) { return { a.l > b.l ? a.l : b.l, a.t > b.t ? a.t : b.t, a.r < b.r ? a.r : b.r, a.b < b.b ? a.b : b.b }; }
static inline int to_int(float v) { return v > -1e9f ? v < 1e9f ? (int)v : 1000000000 : -1000000000; }
static inline irect outer(box b) { return { to_int(floorf(b.l)), to_int(floorf(b.t)), to_int(ceilf(b.r)), to_int(ceilf(b.b)) }; }

/* calls row(y, x0, x1, cov) for each pixel row that has something, with cov[0] for pixel x0; within clip */
template <class F> static bool scan(const poly &q, bool winding, bool aa, irect clip, F row)
{
    if (clip.none()) return true;
    const int SUB = aa ? 16 : 1, W = clip.r - clip.l;
    struct edge { double x, dx; int y0, y1, dir; }; vec<edge> e;
    for (int i = 0; i < q.f.n; i++) {
        const poly::fig &f = q.f[i];
        if (!f.filled) continue;
        for (int j = 0; j < f.n; j++) {
            v2 a = q.v[f.at + j].p, b = q.v[f.at + (j + 1 < f.n ? j + 1 : 0)].p; int dir = 1;
            if (!isfinite(a.x + a.y + b.x + b.y)) return true;
            if (a.y > b.y) { const v2 t = a; a = b; b = t; dir = -1; }
            const double ya = ((double)a.y - clip.t) * SUB, yb = ((double)b.y - clip.t) * SUB, top = (double)(clip.b - clip.t) * SUB;
            if (!(ya < top) || !(yb > 0)) continue;
            const int y0 = ya <= 0.5 ? 0 : (int)ceil(ya - 0.5), y1 = yb >= top ? (int)top : (int)ceil(yb - 0.5);
            if (y0 >= y1) continue;
            const double dx = ((double)b.x - a.x) / ((double)b.y - a.y) / SUB;
            if (!e.add({ (double)a.x - clip.l + (y0 + 0.5 - ya) * dx, dx, y0, y1, dir })) return false;
        }
    }
    if (!e.n) return true;
    sort_it(e.p, e.n, [](const edge &a, const edge &b) { return a.y0 < b.y0; });
    vec<int> act; const size_t N = (size_t)W + 2;
    int *part = (int *)calloc(N, 2 * sizeof(int)); uint8_t *cov = (uint8_t *)malloc(N);
    if (!part || !cov || !act.room(e.n)) { free(part); free(cov); return false; }
    int *diff = part + N, next = 0, y = e[0].y0;
    for (;;) {
        const int pr = y / SUB, stop = (pr + 1) * SUB; int lo = W, hi = -1;
        for (; y < stop; y++) {
            int m = 0; for (int i = 0; i < act.n; i++) if (e[act[i]].y1 > y) act[m++] = act[i];
            act.n = m;
            for (; next < e.n && e[next].y0 <= y; next++) act.add(next);
            for (int i = 1; i < act.n; i++) { const int z = act[i]; const double x = e[z].x; int j = i; for (; j && e[act[j - 1]].x > x; j--) act[j] = act[j - 1]; act[j] = z; }
            int w = 0; double from = 0; bool in = false;
            for (int i = 0; i < act.n; i++) {
                edge &g = e[act[i]]; w += g.dir;
                const bool now = winding ? w != 0 : w & 1;
                if (now != in) {
                    if (now) from = g.x;
                    else {
                        double a = from < 0 ? 0 : from, b = g.x > W ? W : g.x;
                        if (b > a) {
                            if (aa) {
                                const int A = (int)(a * 256 + 0.5), B = (int)(b * 256 + 0.5), ia = A >> 8, ib = B >> 8;
                                if (ia == ib) part[ia] += B - A; else { part[ia] += 256 - (A & 255); part[ib] += B & 255; diff[ia + 1] += 256; diff[ib] -= 256; }
                                if (B > A) { if (ia < lo) lo = ia; if (ib > hi) hi = ib; }
                            } else { const int ia = (int)ceil(a - 0.5), ib = (int)ceil(b - 0.5); if (ib > ia) { diff[ia] += 4096; diff[ib] -= 4096; if (ia < lo) lo = ia; if (ib - 1 > hi) hi = ib - 1; } }
                        }
                    }
                    in = now;
                }
                g.x += g.dx;
            }
        }
        if (hi >= W) hi = W - 1;
        if (lo <= hi) {
            int s = 0; for (int x = lo; x <= hi; x++) { s += diff[x]; const int c = (s + part[x]) * 255; cov[x] = (uint8_t)((c + 2048) >> 12); }
            row(clip.t + pr, clip.l + lo, clip.l + hi + 1, (const uint8_t *)cov + lo);
        }
        if (lo < W || hi >= 0) { memset(part + lo, 0, sizeof(int) * (size_t)(hi + 3 - lo)); memset(diff + lo, 0, sizeof(int) * (size_t)(hi + 3 - lo)); }
        if (!act.n || (act.n && [&] { for (int i = 0; i < act.n; i++) if (e[act[i]].y1 > y) return false; return true; }())) { act.n = 0; if (next >= e.n) break; if (e[next].y0 > y) y = e[next].y0; }
        if (y / SUB >= clip.b - clip.t) break;
    }
    free(part); free(cov);
    return true;
}

/* ==== pixels =============================================================== */
static inline uint32_t div255(uint32_t v) { v += 128; return (v + (v >> 8)) >> 8; }
static inline uint32_t scale8(uint32_t p, uint32_t k)          /* all four channels * k / 255 */
{
    uint32_t a = (p & 0xFF00FF) * k + 0x800080, b = (p >> 8 & 0xFF00FF) * k + 0x800080;
    a = (a + (a >> 8 & 0xFF00FF)) >> 8 & 0xFF00FF; b = (b + (b >> 8 & 0xFF00FF)) & 0xFF00FF00;
    return a | b;
}
static inline uint32_t over(uint32_t d, uint32_t s) { return s + scale8(d, 255 - (s >> 24)); }
static inline uint32_t pack(float r, float g, float b, float a)         /* straight 0..1 to premultiplied */
{
    #define U(v) ((v) > 0 ? (v) < 1 ? (v) : 1.f : 0.f)
    a = U(a); r = U(r) * a; g = U(g) * a; b = U(b) * a;
    #undef U
    return (uint32_t)(a * 255 + 0.5f) << 24 | (uint32_t)(r * 255 + 0.5f) << 16 | (uint32_t)(g * 255 + 0.5f) << 8 | (uint32_t)(b * 255 + 0.5f);
}
static inline uint32_t premul(uint32_t p) { const uint32_t a = p >> 24; return a == 255 ? p : (scale8(p | 0xFF000000u, a) & 0xFFFFFF) | a << 24; }
static inline uint32_t unpremul(uint32_t p)
{
    const uint32_t a = p >> 24; if (a == 255 || !a) return a ? p : 0;
    uint32_t o = a << 24; for (int s = 0; s < 24; s += 8) { const uint32_t v = ((p >> s & 255) * 255 + a / 2) / a; o |= (v > 255 ? 255 : v) << s; }
    return o;
}
static inline uint32_t swap_rb(uint32_t p) { return (p & 0xFF00FF00u) | (p >> 16 & 255) | (p & 255) << 16; }

/* Porter and Duff's operators and the rest of D2D1_COMPOSITE_MODE, by its numbers; premultiplied */
enum { CM_OVER, CM_DST_OVER, CM_IN, CM_DST_IN, CM_OUT, CM_DST_OUT, CM_ATOP, CM_DST_ATOP, CM_XOR, CM_PLUS, CM_COPY, CM_BOUNDED_COPY, CM_MASK_INVERT, CM_MIN };
static inline uint32_t sum4(uint32_t a, uint32_t b) { uint32_t o = 0; for (int s = 0; s < 32; s += 8) { const uint32_t v = (a >> s & 255) + (b >> s & 255); o |= (v > 255 ? 255 : v) << s; } return o; }
static inline uint32_t compose(int m, uint32_t d, uint32_t s)
{
    const uint32_t sa = s >> 24, da = d >> 24;
    switch (m) {
    case CM_OVER: return over(d, s);
    case CM_DST_OVER: return over(s, d);
    case CM_IN: return scale8(s, da);
    case CM_DST_IN: return scale8(d, sa);
    case CM_OUT: return scale8(s, 255 - da);
    case CM_DST_OUT: return scale8(d, 255 - sa);
    case CM_ATOP: return sum4(scale8(s, da), scale8(d, 255 - sa));
    case CM_DST_ATOP: return sum4(scale8(d, sa), scale8(s, 255 - da));
    case CM_XOR: return sum4(scale8(s, 255 - da), scale8(d, 255 - sa));
    case CM_PLUS: return sum4(s, d);
    case CM_MASK_INVERT: { const uint32_t inv = da << 24 | (da - (d >> 16 & 255)) << 16 | (da - (d >> 8 & 255)) << 8 | (da - (d & 255)); return (sum4(scale8(inv, sa), scale8(d, 255 - sa)) & 0xFFFFFF) | da << 24; }
    case CM_MIN: { uint32_t o = 0; for (int k = 0; k < 32; k += 8) { const uint32_t x = s >> k & 255, y = d >> k & 255; o |= (x < y ? x : y) << k; } return o; }
    default: return s;                                        /* the copies */
    }
}
/* n pixels; cov NULL: all of them whole. one: src is a single colour */
static inline void blend(uint32_t *d, const uint32_t *s, bool one, const uint8_t *cov, int n, int mode)
{
    if (mode == CM_OVER) {
        if (one) {
            const uint32_t c = *s; const bool solid = c >> 24 == 255;
            if (!c) return;
            for (int i = 0; i < n; i++) { const uint32_t k = cov ? cov[i] : 255; if (k == 255) d[i] = solid ? c : over(d[i], c); else if (k) d[i] = over(d[i], scale8(c, k)); }
        } else for (int i = 0; i < n; i++) { const uint32_t k = cov ? cov[i] : 255, c = s[i]; if (k == 255) d[i] = c >> 24 == 255 ? c : c ? over(d[i], c) : d[i]; else if (k) d[i] = over(d[i], scale8(c, k)); }
        return;
    }
    for (int i = 0; i < n; i++) { const uint32_t k = cov ? cov[i] : 255; if (!k) continue; const uint32_t r = compose(mode, d[i], one ? *s : s[i]); d[i] = k == 255 ? r : sum4(scale8(r, k), scale8(d[i], 255 - k)); }
}

/* ==== paint: a colour for each pixel ======================================= */
struct surf { uint32_t *px; int w, h, stride; };
enum { PAINT_SOLID, PAINT_LINEAR, PAINT_RADIAL, PAINT_IMAGE };
enum { EXT_CLAMP, EXT_WRAP, EXT_MIRROR };                    /* the numbers of D2D1_EXTEND_MODE */
struct paint {
    int kind = PAINT_SOLID; uint32_t color = 0; int alpha = 255;                          /* alpha: the brush's opacity */
    xf inv;                                                  /* pixels to the brush's space */
    v2 p0, p1; float fx = 0, fy = 0; const uint32_t *ramp = NULL; int ext = EXT_CLAMP;        /* gradients: ramp has 1024 colours; radial: inv leads to the unit circle, f is the focus */
    surf im = { NULL, 0, 0, 0 }; irect src = { 0, 0, 0, 0 }; int ex = EXT_CLAMP, ey = EXT_CLAMP; bool smooth = true, mask = false;      /* mask: only the alpha of the picture counts */
    static int wrap(int v, int n, int m) { if ((unsigned)v < (unsigned)n) return v; if (m == EXT_CLAMP) return v < 0 ? 0 : n - 1; const int k = m == EXT_MIRROR ? 2 * n : n; v %= k; if (v < 0) v += k; return v < n ? v : 2 * n - 1 - v; }
    uint32_t grad(double t) const
    {
        if (!(t > -1e9 && t < 1e9)) t = t > 0 ? 1 : 0;
        if (t < 0 || t > 1) { if (ext == EXT_CLAMP) t = t < 0 ? 0 : 1; else { const double f = floor(t); t -= f; if (ext == EXT_MIRROR && fmod(fabs(f), 2) == 1) t = 1 - t; } }
        return ramp[(int)(t * 1023 + 0.5)];
    }
    uint32_t at(int x, int y) const { return im.px[(size_t)(src.t + wrap(y, src.b - src.t, ey)) * (size_t)im.stride + (size_t)(src.l + wrap(x, src.r - src.l, ex))]; }
    static uint32_t mix(uint32_t a, uint32_t b, uint32_t k)        /* k: 0..256 */
    { const uint32_t x = ((a & 0xFF00FF) * (256 - k) + (b & 0xFF00FF) * k + 0x800080) >> 8 & 0xFF00FF, y = ((a >> 8 & 0xFF00FF) * (256 - k) + (b >> 8 & 0xFF00FF) * k + 0x800080) & 0xFF00FF00; return x | y; }
    void row(int x, int y, int n, uint32_t *o) const          /* from the centre of pixel (x, y) to the right */
    {
        const double cx = x + 0.5, cy = y + 0.5; double u = cx * inv.a + cy * inv.c + inv.e, v = cx * inv.b + cy * inv.d + inv.f;
        if (kind == PAINT_SOLID) { for (int i = 0; i < n; i++) o[i] = color; return; }
        if (kind == PAINT_LINEAR) {
            const double dx = p1.x - p0.x, dy = p1.y - p0.y, q = dx * dx + dy * dy, k = q > 0 ? 1 / q : 0; double t = q > 0 ? ((u - p0.x) * dx + (v - p0.y) * dy) * k : 1; const double st = (inv.a * dx + inv.b * dy) * k;
            for (int i = 0; i < n; i++, t += st) o[i] = grad(t);
        } else if (kind == PAINT_RADIAL) {
            const double A = 1 - ((double)fx * fx + (double)fy * fy);
            for (int i = 0; i < n; i++, u += inv.a, v += inv.b) { const double dx = u - fx, dy = v - fy, B = dx * fx + dy * fy, D = B * B + A * (dx * dx + dy * dy); o[i] = grad(A > 0 ? (B + sqrt(D > 0 ? D : 0)) / A : 1); }
        } else if (src.none()) { memset(o, 0, sizeof *o * (size_t)n); return; }
        else {
            const double W = src.r - src.l, H = src.b - src.t; u -= src.l; v -= src.t;
            const double lim = 1e9; if (!(fabs(u) < lim && fabs(v) < lim && fabs(u + inv.a * n) < lim && fabs(v + inv.b * n) < lim)) { memset(o, 0, sizeof *o * (size_t)n); return; }
            const bool still = inv.a == 1 && inv.b == 0 && inv.c == 0 && inv.d == 1 && fabs(u - 0.5 - floor(u)) < 1.0 / 512 && fabs(v - 0.5 - floor(v)) < 1.0 / 512;
            if (still || !smooth) {
                if (still) { const int iy = (int)floor(v), ix = (int)floor(u); if (ix >= 0 && ix + n <= (int)W && iy >= 0 && iy < (int)H) memcpy(o, im.px + (size_t)(src.t + iy) * (size_t)im.stride + src.l + ix, sizeof *o * (size_t)n); else for (int i = 0; i < n; i++) o[i] = at(ix + i, iy); }
                else for (int i = 0; i < n; i++, u += inv.a, v += inv.b) o[i] = at((int)floor(u), (int)floor(v));
            } else {
                u -= 0.5; v -= 0.5;
                for (int i = 0; i < n; i++, u += inv.a, v += inv.b) { const double fu = floor(u), fv = floor(v); const int ix = (int)fu, iy = (int)fv; const uint32_t ku = (uint32_t)((u - fu) * 256 + 0.5), kv = (uint32_t)((v - fv) * 256 + 0.5); o[i] = mix(mix(at(ix, iy), at(ix + 1, iy), ku), mix(at(ix, iy + 1), at(ix + 1, iy + 1), ku), kv); }
            }
            if (mask) for (int i = 0; i < n; i++) o[i] = scale8(color, o[i] >> 24);
        }
        if (alpha != 255) for (int i = 0; i < n; i++) o[i] = scale8(o[i], (uint32_t)alpha);
    }
};
