/*
 * h264dsp.c - the arithmetic of the H.264 decoder: inverse transforms (8.5),
 * intra prediction (8.3), quarter-sample motion compensation with weighted
 * prediction (8.4.2) and the deblocking filter (8.7). SSE2 where it pays.
 */
#include "h264int.h"
#if PORTALS_H264
#include "h264tab.h"
#define _MM_MALLOC_H_INCLUDED 1                 /* no hosted malloc declarations */
#define __MM_MALLOC_H 1
#include <emmintrin.h>

/* ==== inverse transforms ======================================================================= */
static inline __m128i load4(const u8 *p) { int v; memcpy(&v, p, 4); return _mm_cvtsi32_si128(v); }
static inline void store4(u8 *p, __m128i v) { int x = _mm_cvtsi128_si32(v); memcpy(p, &x, 4); }

void h264_idct4(u8 *dst, int st, s16 *c)
{
    __m128i a = _mm_load_si128((__m128i *)c), b = _mm_load_si128((__m128i *)(c + 8)), z = _mm_setzero_si128();
    __m128i r0 = a, r1 = _mm_unpackhi_epi64(a, a), r2 = b, r3 = _mm_unpackhi_epi64(b, b);
    for (int pass = 0; pass < 2; pass++) {
        /* rows as columns: transpose first, so that each pass works on whole registers */
        __m128i t0 = _mm_unpacklo_epi16(r0, r1), t1 = _mm_unpacklo_epi16(r2, r3);
        __m128i u0 = _mm_unpacklo_epi32(t0, t1), u1 = _mm_unpackhi_epi32(t0, t1);
        r0 = u0; r1 = _mm_unpackhi_epi64(u0, u0); r2 = u1; r3 = _mm_unpackhi_epi64(u1, u1);
        __m128i e0 = _mm_add_epi16(r0, r2), e1 = _mm_sub_epi16(r0, r2);
        __m128i e2 = _mm_sub_epi16(_mm_srai_epi16(r1, 1), r3), e3 = _mm_add_epi16(r1, _mm_srai_epi16(r3, 1));
        r0 = _mm_add_epi16(e0, e3); r1 = _mm_add_epi16(e1, e2); r2 = _mm_sub_epi16(e1, e2); r3 = _mm_sub_epi16(e0, e3);
    }
    __m128i rnd = _mm_set1_epi16(32), *o[4] = { &r0, &r1, &r2, &r3 };
    for (int i = 0; i < 4; i++) {
        __m128i v = _mm_srai_epi16(_mm_add_epi16(*o[i], rnd), 6);
        v = _mm_add_epi16(v, _mm_unpacklo_epi8(load4(dst + i * st), z));
        store4(dst + i * st, _mm_packus_epi16(v, v));
    }
    _mm_store_si128((__m128i *)c, z); _mm_store_si128((__m128i *)(c + 8), z);
}
void h264_idct4_dc(u8 *dst, int st, s16 *c)
{
    int dc = (c[0] + 32) >> 6;
    c[0] = 0;
    __m128i v = _mm_set1_epi16((s16)dc), z = _mm_setzero_si128();
    for (int i = 0; i < 4; i++, dst += st) { __m128i x = _mm_add_epi16(_mm_unpacklo_epi8(load4(dst), z), v); store4(dst, _mm_packus_epi16(x, x)); }
}

static inline void idct8_pass(__m128i r[8])
{
    __m128i a0 = _mm_add_epi16(r[0], r[4]), a4 = _mm_sub_epi16(r[0], r[4]);
    __m128i a2 = _mm_sub_epi16(_mm_srai_epi16(r[2], 1), r[6]), a6 = _mm_add_epi16(r[2], _mm_srai_epi16(r[6], 1));
    __m128i b0 = _mm_add_epi16(a0, a6), b2 = _mm_add_epi16(a4, a2), b4 = _mm_sub_epi16(a4, a2), b6 = _mm_sub_epi16(a0, a6);
    __m128i a1 = _mm_sub_epi16(_mm_sub_epi16(_mm_sub_epi16(r[5], r[3]), r[7]), _mm_srai_epi16(r[7], 1));
    __m128i a3 = _mm_sub_epi16(_mm_sub_epi16(_mm_add_epi16(r[1], r[7]), r[3]), _mm_srai_epi16(r[3], 1));
    __m128i a5 = _mm_add_epi16(_mm_add_epi16(_mm_sub_epi16(r[7], r[1]), r[5]), _mm_srai_epi16(r[5], 1));
    __m128i a7 = _mm_add_epi16(_mm_add_epi16(_mm_add_epi16(r[3], r[5]), r[1]), _mm_srai_epi16(r[1], 1));
    __m128i b1 = _mm_add_epi16(a1, _mm_srai_epi16(a7, 2)), b7 = _mm_sub_epi16(a7, _mm_srai_epi16(a1, 2));
    __m128i b3 = _mm_add_epi16(a3, _mm_srai_epi16(a5, 2)), b5 = _mm_sub_epi16(_mm_srai_epi16(a3, 2), a5);
    r[0] = _mm_add_epi16(b0, b7); r[7] = _mm_sub_epi16(b0, b7);
    r[1] = _mm_add_epi16(b2, b5); r[6] = _mm_sub_epi16(b2, b5);
    r[2] = _mm_add_epi16(b4, b3); r[5] = _mm_sub_epi16(b4, b3);
    r[3] = _mm_add_epi16(b6, b1); r[4] = _mm_sub_epi16(b6, b1);
}
static inline void transpose8(__m128i r[8])
{
    __m128i t[8], u[8];
    for (int i = 0; i < 4; i++) { t[2 * i] = _mm_unpacklo_epi16(r[2 * i], r[2 * i + 1]); t[2 * i + 1] = _mm_unpackhi_epi16(r[2 * i], r[2 * i + 1]); }
    for (int i = 0; i < 2; i++) {
        u[4 * i] = _mm_unpacklo_epi32(t[4 * i], t[4 * i + 2]); u[4 * i + 1] = _mm_unpackhi_epi32(t[4 * i], t[4 * i + 2]);
        u[4 * i + 2] = _mm_unpacklo_epi32(t[4 * i + 1], t[4 * i + 3]); u[4 * i + 3] = _mm_unpackhi_epi32(t[4 * i + 1], t[4 * i + 3]);
    }
    for (int i = 0; i < 4; i++) { r[2 * i] = _mm_unpacklo_epi64(u[i], u[i + 4]); r[2 * i + 1] = _mm_unpackhi_epi64(u[i], u[i + 4]); }
}
void h264_idct8(u8 *dst, int st, s16 *c)
{
    __m128i r[8], z = _mm_setzero_si128(), rnd = _mm_set1_epi16(32);
    for (int i = 0; i < 8; i++) r[i] = _mm_load_si128((__m128i *)(c + 8 * i));
    transpose8(r); idct8_pass(r);
    transpose8(r); idct8_pass(r);
    for (int i = 0; i < 8; i++) {
        __m128i v = _mm_srai_epi16(_mm_add_epi16(r[i], rnd), 6);
        v = _mm_add_epi16(v, _mm_unpacklo_epi8(_mm_loadl_epi64((__m128i *)(dst + i * st)), z));
        _mm_storel_epi64((__m128i *)(dst + i * st), _mm_packus_epi16(v, v));
        _mm_store_si128((__m128i *)(c + 8 * i), z);
    }
}

/* ==== intra prediction ========================================================================= */
static void fill(u8 *p, int st, int w, int h, int v) { for (int y = 0; y < h; y++) memset(p + y * st, v, (size_t)w); }
#define F3(a, b, c) ((u8)(((a) + 2 * (b) + (c) + 2) >> 2))
#define F2(a, b) ((u8)(((a) + (b) + 1) >> 1))

/* the directional modes of 4x4 and 8x8 blocks: e[] holds the border as one line, e[-1-y] = left[y],
 * e[0] = the corner, e[1+x] = above (2n samples) */
static void directional(u8 *p, int st, int n, int mode, const u8 *e)
{
    const u8 *t = e + 1;
#define P(x, y) p[(y) * st + (x)]
#define L(y) e[-1 - (y)]
    switch (mode) {
    case 3:                                                    /* diagonal down left */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
            int i = x + y;
            P(x, y) = i == 2 * n - 2 ? F3(t[i], t[i + 1], t[i + 1]) : F3(t[i], t[i + 1], t[i + 2]);
        }
        break;
    case 4:                                                    /* diagonal down right */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) { const u8 *q = e + x - y; P(x, y) = F3(q[-1], q[0], q[1]); }
        break;
    case 5:                                                    /* vertical right */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
            int z = 2 * x - y;
            const u8 *q = e + x - (y >> 1);
            P(x, y) = z >= 0 ? z & 1 ? F3(q[-1], q[0], q[1]) : F2(q[0], q[1]) : z == -1 ? F3(L(0), e[0], t[0]) : F3(L(y - 2 * x - 1), L(y - 2 * x - 2), e[-(y - 2 * x - 2)]);
        }
        break;
    case 6:                                                    /* horizontal down */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
            int z = 2 * y - x, k = y - (x >> 1);
            P(x, y) = z >= 0 ? z & 1 ? F3(e[-k + 1], e[-k], e[-k - 1]) : F2(e[-k], e[-k - 1]) : z == -1 ? F3(L(0), e[0], t[0]) : F3(e[x - 2 * y], e[x - 2 * y - 1], e[x - 2 * y - 2]);
        }
        break;
    case 7:                                                    /* vertical left */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) { int i = x + (y >> 1); P(x, y) = y & 1 ? F3(t[i], t[i + 1], t[i + 2]) : F2(t[i], t[i + 1]); }
        break;
    case 8:                                                    /* horizontal up */
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
            int z = x + 2 * y, i = y + (x >> 1);
            P(x, y) = z > 2 * n - 3 ? L(n - 1) : z == 2 * n - 3 ? F3(L(n - 2), L(n - 1), L(n - 1)) : z & 1 ? F3(L(i), L(i + 1), L(i + 2)) : F2(L(i), L(i + 1));
        }
        break;
    }
#undef L
#undef P
}

/* mode: 0-8 as in the standard; 9 DC from the left, 10 DC from above, 11 DC without neighbours */
void h264_pred4(u8 *p, int st, int mode, int tr)
{
    int s = 0;
    u32 v;
    switch (mode) {
    case 0: memcpy(&v, p - st, 4); for (int y = 0; y < 4; y++) memcpy(p + y * st, &v, 4); return;
    case 1: for (int y = 0; y < 4; y++) memset(p + y * st, p[y * st - 1], 4); return;
    case 2: for (int i = 0; i < 4; i++) s += p[i - st] + p[i * st - 1]; fill(p, st, 4, 4, (s + 4) >> 3); return;
    case 9: for (int i = 0; i < 4; i++) s += p[i * st - 1]; fill(p, st, 4, 4, (s + 2) >> 2); return;
    case 10: for (int i = 0; i < 4; i++) s += p[i - st]; fill(p, st, 4, 4, (s + 2) >> 2); return;
    case 11: fill(p, st, 4, 4, 128); return;
    }
    u8 b[16], *e = b + 5;                                       /* e[-4] .. e[8] */
    if (mode == 3 || mode == 7) {
        memcpy(e + 1, p - st, 4);
        if (tr) memcpy(e + 5, p - st + 4, 4); else memset(e + 5, p[3 - st], 4);
    } else if (mode == 8) for (int i = 0; i < 4; i++) e[-1 - i] = p[i * st - 1];
    else { memcpy(e, p - st - 1, 5); for (int i = 0; i < 4; i++) e[-1 - i] = p[i * st - 1]; }
    directional(p, st, 4, mode, e);
}

/* Intra 8x8: the border is low-pass filtered first (8.3.2.2.1) */
void h264_pred8(u8 *p, int st, int mode, int left, int top, int tl, int tr)
{
    u8 b[32], *e = b + 9;                                       /* e[-8] .. e[16] */
    memset(b, 128, sizeof b);
    if (top) {
        const u8 *t = p - st;
        u8 r[8];
        if (tr) memcpy(r, t + 8, 8); else memset(r, t[7], 8);
        e[1] = tl ? F3(t[-1], t[0], t[1]) : F3(t[0], t[0], t[1]);
        for (int i = 1; i < 7; i++) e[1 + i] = F3(t[i - 1], t[i], t[i + 1]);
        e[8] = F3(t[6], t[7], r[0]);
        e[9] = F3(t[7], r[0], r[1]);
        for (int i = 1; i < 7; i++) e[9 + i] = F3(r[i - 1], r[i], r[i + 1]);
        e[16] = F3(r[6], r[7], r[7]);
    }
    if (tl) {
        int c = p[-st - 1];
        e[0] = left && top ? F3(p[-1], c, p[-st]) : left ? F3(c, c, p[-1]) : top ? F3(c, c, p[-st]) : (u8)c;
    }
    if (left) {
        e[-1] = tl ? F3(p[-st - 1], p[-1], p[st - 1]) : F3(p[-1], p[-1], p[st - 1]);
        for (int i = 1; i < 7; i++) e[-1 - i] = F3(p[(i - 1) * st - 1], p[i * st - 1], p[(i + 1) * st - 1]);
        e[-8] = F3(p[6 * st - 1], p[7 * st - 1], p[7 * st - 1]);
    }
    int s = 0;
    switch (mode) {
    case 0: for (int y = 0; y < 8; y++) memcpy(p + y * st, e + 1, 8); return;
    case 1: for (int y = 0; y < 8; y++) memset(p + y * st, e[-1 - y], 8); return;
    case 2: for (int i = 0; i < 8; i++) s += e[1 + i] + e[-1 - i]; fill(p, st, 8, 8, (s + 8) >> 4); return;
    case 9: for (int i = 0; i < 8; i++) s += e[-1 - i]; fill(p, st, 8, 8, (s + 4) >> 3); return;
    case 10: for (int i = 0; i < 8; i++) s += e[1 + i]; fill(p, st, 8, 8, (s + 4) >> 3); return;
    case 11: fill(p, st, 8, 8, 128); return;
    }
    directional(p, st, 8, mode, e);
}

static void plane(u8 *p, int st, int n, int k, int sh, int add)
{
    int h = 0, v = 0, m = n / 2;
    for (int i = 1; i <= m; i++) {
        h += i * (p[m - 1 + i - st] - p[m - 1 - i - st]);
        v += i * (p[(m - 1 + i) * st - 1] - p[(m - 1 - i) * st - 1]);
    }
    int b = (k * h + add) >> sh, c = (k * v + add) >> sh, a = 16 * (p[(n - 1) * st - 1] + p[n - 1 - st]);
    for (int y = 0; y < n; y++) {
        int x0 = a + c * (y - m + 1) - b * (m - 1) + 16;
        for (int x = 0; x < n; x++, x0 += b) p[y * st + x] = clip8(x0 >> 5);
    }
}
/* modes: 0 vertical, 1 horizontal, 2 DC, 3 plane; -1 when the samples it needs are not there */
int h264_pred16(u8 *p, int st, int mode, int left, int top)
{
    int s = 0;
    switch (mode) {
    case 0: if (!top) return -1; for (int y = 0; y < 16; y++) memcpy(p + y * st, p - st, 16); return 0;
    case 1: if (!left) return -1; for (int y = 0; y < 16; y++) memset(p + y * st, p[y * st - 1], 16); return 0;
    case 2:
        if (top) for (int i = 0; i < 16; i++) s += p[i - st];
        if (left) for (int i = 0; i < 16; i++) s += p[i * st - 1];
        fill(p, st, 16, 16, top && left ? (s + 16) >> 5 : top || left ? (s + 8) >> 4 : 128);
        return 0;
    default: if (left != 2 || !top) return -1; plane(p, st, 16, 5, 6, 32); return 0;     /* left == 2: the corner too */
    }
}
/* chroma modes: 0 DC, 1 horizontal, 2 vertical, 3 plane */
int h264_predc(u8 *p, int st, int mode, int left, int top)
{
    switch (mode) {
    case 0:
        for (int b = 0; b < 4; b++) {
            int x = b & 1 ? 4 : 0, y = b & 2 ? 4 : 0, s = 0, t = 0;
            if (top) for (int i = 0; i < 4; i++) s += p[x + i - st];
            if (left) for (int i = 0; i < 4; i++) t += p[(y + i) * st - 1];
            int v;
            if (b == 1) v = top ? (s + 2) >> 2 : left ? (t + 2) >> 2 : 128;
            else if (b == 2) v = left ? (t + 2) >> 2 : top ? (s + 2) >> 2 : 128;
            else v = top && left ? (s + t + 4) >> 3 : top || left ? (s + t + 2) >> 2 : 128;
            fill(p + y * st + x, st, 4, 4, v);
        }
        return 0;
    case 1: if (!left) return -1; for (int y = 0; y < 8; y++) memset(p + y * st, p[y * st - 1], 8); return 0;
    case 2: if (!top) return -1; for (int y = 0; y < 8; y++) memcpy(p + y * st, p - st, 8); return 0;
    default: if (left != 2 || !top) return -1; plane(p, st, 8, 17, 5, 16); return 0;
    }
}

/* ==== motion compensation ====================================================================== */
/* All of these write 16 bytes a row and work on 8 columns at a time (w is 8 or 16). */
#define MCS 16
static inline __m128i tap6(__m128i a, __m128i b, __m128i c, __m128i d, __m128i e, __m128i f)    /* a - 5b + 20c + 20d - 5e + f, 16-bit */
{
    __m128i cd = _mm_add_epi16(c, d), be = _mm_add_epi16(b, e), af = _mm_add_epi16(a, f);
    __m128i t = _mm_sub_epi16(_mm_slli_epi16(cd, 2), be);                                           /* 4cd - be */
    return _mm_add_epi16(af, _mm_add_epi16(t, _mm_slli_epi16(t, 2)));                                 /* af + 5 (4cd - be) */
}
static inline __m128i ld8(const u8 *p) { return _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)p), _mm_setzero_si128()); }

static void mc_h(u8 *d, const u8 *s, int st, int w, int h)
{
    __m128i r = _mm_set1_epi16(16);
    for (int y = 0; y < h; y++, d += MCS, s += st)
        for (int x = 0; x < w; x += 8) {
            const u8 *q = s + x;
            __m128i v = _mm_srai_epi16(_mm_add_epi16(tap6(ld8(q - 2), ld8(q - 1), ld8(q), ld8(q + 1), ld8(q + 2), ld8(q + 3)), r), 5);
            _mm_storel_epi64((__m128i *)(d + x), _mm_packus_epi16(v, v));
        }
}
static void mc_v(u8 *d, const u8 *s, int st, int w, int h)
{
    __m128i r = _mm_set1_epi16(16);
    for (int x = 0; x < w; x += 8) {
        const u8 *q = s + x - 2 * st;
        __m128i a = ld8(q), b = ld8(q + st), c = ld8(q + 2 * st), e = ld8(q + 3 * st), f = ld8(q + 4 * st);
        q += 5 * st;
        for (int y = 0; y < h; y++, q += st) {
            __m128i g = ld8(q), v = _mm_srai_epi16(_mm_add_epi16(tap6(a, b, c, e, f, g), r), 5);
            _mm_storel_epi64((__m128i *)(d + y * MCS + x), _mm_packus_epi16(v, v));
            a = b; b = c; c = e; e = f; f = g;
        }
    }
}
static void mc_hv(u8 *d, const u8 *s, int st, int w, int h)
{
    ALIGN16 s16 t[21 * 8];
    for (int x = 0; x < w; x += 8) {
        const u8 *q = s + x - 2 * st;
        for (int y = 0; y < h + 5; y++, q += st)
            _mm_store_si128((__m128i *)(t + 8 * y), tap6(ld8(q - 2), ld8(q - 1), ld8(q), ld8(q + 1), ld8(q + 2), ld8(q + 3)));
        /* the second pass needs 20 bits: pairs of 16-bit values through pmaddwd */
        const __m128i k0 = _mm_set1_epi32(-5 * 65536 + 1), k1 = _mm_set1_epi32(20 * 65536 + 20), k2 = _mm_set1_epi32(65536 + 0xFFFB), r = _mm_set1_epi32(512);
        for (int y = 0; y < h; y++) {
            __m128i *p = (__m128i *)(t + 8 * y);
            __m128i lo = _mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(p[0], p[1]), k0), _mm_madd_epi16(_mm_unpacklo_epi16(p[2], p[3]), k1)),
                                       _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(p[4], p[5]), k2), r));
            __m128i hi = _mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(p[0], p[1]), k0), _mm_madd_epi16(_mm_unpackhi_epi16(p[2], p[3]), k1)),
                                       _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(p[4], p[5]), k2), r));
            __m128i v = _mm_packs_epi32(_mm_srai_epi32(lo, 10), _mm_srai_epi32(hi, 10));
            _mm_storel_epi64((__m128i *)(d + y * MCS + x), _mm_packus_epi16(v, v));
        }
    }
}
static void avg_with(u8 *d, const u8 *s, int st, int w, int h)
{
    for (int y = 0; y < h; y++, d += MCS, s += st)
        for (int x = 0; x < w; x += 8)
            _mm_storel_epi64((__m128i *)(d + x), _mm_avg_epu8(_mm_loadl_epi64((__m128i *)(d + x)), _mm_loadl_epi64((const __m128i *)(s + x))));
}
static void mc_copy(u8 *d, const u8 *s, int st, int w, int h)
{
    for (int y = 0; y < h; y++, d += MCS, s += st) memcpy(d, s, (size_t)w);
}

/* a block whose samples lie partly outside the picture: the edge samples repeat (8.4.2.2.1: clipped coordinates) */
static void edge_copy(u8 *d, int dst, const u8 *pl, int st, int W, int H, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++, d += dst) {
        const u8 *r = pl + CLIP3(0, H - 1, y + j) * st;
        for (int i = 0; i < w; i++) d[i] = r[CLIP3(0, W - 1, x + i)];
    }
}

/* luma, mx/my in quarter samples; result: tmp (16 bytes a row) */
static void mc_luma(h264dec *d, u8 *out, const frame_t *f, int mx, int my, int w, int h)
{
    int x = mx >> 2, y = my >> 2, dx = mx & 3, dy = my & 3, st = d->ls, W = d->mbw * 16, H = d->mbh * 16;
    const u8 *s;
    ALIGN16 u8 eb[24 * 24], t2[16 * 16];
    w = (w + 7) & ~7;
    if (x < 2 || y < 2 || x + w + 3 > W || y + h + 3 > H) {
        edge_copy(eb, 24, f->pl[0], st, W, H, x - 2, y - 2, w + 5, h + 5);
        s = eb + 2 * 24 + 2; st = 24;
    } else s = f->pl[0] + y * st + x;
    if (!dx && !dy) { mc_copy(out, s, st, w, h); return; }
    if (!dy) { mc_h(out, s, st, w, h); if (dx != 2) avg_with(out, s + (dx >> 1), st, w, h); return; }
    if (!dx) { mc_v(out, s, st, w, h); if (dy != 2) avg_with(out, s + (dy >> 1) * st, st, w, h); return; }
    if (dx == 2) {
        mc_hv(out, s, st, w, h);
        if (dy != 2) { mc_h(t2, s + (dy >> 1) * st, st, w, h); avg_with(out, t2, MCS, w, h); }
        return;
    }
    if (dy == 2) { mc_hv(out, s, st, w, h); mc_v(t2, s + (dx >> 1), st, w, h); avg_with(out, t2, MCS, w, h); return; }
    mc_h(out, s + (dy >> 1) * st, st, w, h);
    mc_v(t2, s + (dx >> 1), st, w, h);
    avg_with(out, t2, MCS, w, h);
}
static void mc_chroma(h264dec *d, u8 *out, const u8 *pl, int mx, int my, int w, int h)
{
    int x = mx >> 3, y = my >> 3, dx = mx & 7, dy = my & 7, st = d->cs, W = d->mbw * 8, H = d->mbh * 8;
    const u8 *s;
    ALIGN16 u8 eb[16 * 9];
    if (x < 0 || y < 0 || x + 9 > W || y + h + 1 > H) {
        edge_copy(eb, 16, pl, st, W, H, x, y, 9, h + 1);
        s = eb; st = 16;
    } else s = pl + y * st + x;
    (void)w;
    __m128i a = _mm_set1_epi16((s16)((8 - dx) * (8 - dy))), b = _mm_set1_epi16((s16)(dx * (8 - dy))), c = _mm_set1_epi16((s16)((8 - dx) * dy)),
            e = _mm_set1_epi16((s16)(dx * dy)), r = _mm_set1_epi16(32);
    for (int j = 0; j < h; j++, s += st, out += MCS) {
        __m128i v = _mm_add_epi16(_mm_mullo_epi16(ld8(s), a), _mm_mullo_epi16(ld8(s + 1), b));
        v = _mm_add_epi16(v, _mm_add_epi16(_mm_mullo_epi16(ld8(s + st), c), _mm_mullo_epi16(ld8(s + st + 1), e)));
        v = _mm_srli_epi16(_mm_add_epi16(v, r), 6);
        _mm_storel_epi64((__m128i *)out, _mm_packus_epi16(v, v));
    }
}

static void put(u8 *d, int st, const u8 *s, int w, int h)
{
    if (w == 16) for (int y = 0; y < h; y++) memcpy(d + y * st, s + y * MCS, 16);
    else if (w == 8) for (int y = 0; y < h; y++) memcpy(d + y * st, s + y * MCS, 8);
    else for (int y = 0; y < h; y++) memcpy(d + y * st, s + y * MCS, (size_t)w);
}
static void put_weighted(u8 *d, int st, const u8 *s, int w, int h, int ld, int wt, int o)
{
    int r = ld ? 1 << (ld - 1) : 0;
    for (int y = 0; y < h; y++, d += st, s += MCS)
        for (int x = 0; x < w; x++) d[x] = clip8(((s[x] * wt + r) >> ld) + o);
}
static void put_biweighted(u8 *d, int st, const u8 *a, const u8 *b, int w, int h, int ld, int w0, int w1, int o)
{
    int r = 1 << ld;
    o = (o + 1) >> 1;
    for (int y = 0; y < h; y++, d += st, a += MCS, b += MCS)
        for (int x = 0; x < w; x++) d[x] = clip8(((a[x] * w0 + b[x] * w1 + r) >> (ld + 1)) + o);
}

/* one partition: bx, by, w, h in luma samples inside the macroblock */
static void mc_part(h264dec *d, int bx, int by, int w, int h)
{
    const slice_t *s = &d->s;
    int ci = CI(bx >> 2, by >> 2), px = d->mbx * 16 + bx, py = d->mby * 16 + by;
    int r0 = d->refc[0][ci], r1 = d->refc[1][ci], mono = d->csps.chroma_idc == 0;
    u8 *t[2][3];
    for (int l = 0; l < 2; l++) for (int c = 0; c < 3; c++) t[l][c] = d->tmp + (l * 3 + c) * 256;
    for (int l = 0; l < 2; l++) {
        int r = l ? r1 : r0;
        if (r < 0) continue;
        const frame_t *f = s->ref[l][r];
        int mx = px * 4 + d->mvc[l][ci][0], my = py * 4 + d->mvc[l][ci][1];
        mc_luma(d, t[l][0], f, mx, my, w, h);
        if (!mono) for (int c = 1; c < 3; c++) mc_chroma(d, t[l][c], f->pl[c], mx, my, w >> 1, h >> 1);
    }
    for (int c = 0; c < (mono ? 1 : 3); c++) {
        int st = c ? d->cs : d->ls, sh = c != 0, cw = w >> sh, ch = h >> sh;
        u8 *o = d->cur->pl[c] + (py >> sh) * st + (px >> sh);
        if (r0 >= 0 && r1 >= 0) {
            if (s->weighted == 1) {
                const wp_t *a = &s->wp[0][r0], *b = &s->wp[1][r1];
                put_biweighted(o, st, t[0][c], t[1][c], cw, ch, s->ldw[sh], a->w[c], b->w[c], a->o[c] + b->o[c]);
            } else if (s->weighted == 2 && s->implicit[r0][r1] != 32) {
                int w1 = s->implicit[r0][r1];
                put_biweighted(o, st, t[0][c], t[1][c], cw, ch, 5, 64 - w1, w1, 0);
            } else { avg_with(t[0][c], t[1][c], MCS, (cw + 7) & ~7, ch); put(o, st, t[0][c], cw, ch); }
        } else {
            int l = r0 < 0;
            const wp_t *a = &s->wp[l][l ? r1 : r0];
            if (s->weighted == 1) put_weighted(o, st, t[l][c], cw, ch, s->ldw[sh], a->w[c], a->o[c]);
            else put(o, st, t[l][c], cw, ch);
        }
    }
}

void h264_inter(h264dec *d)
{
    switch (d->shape) {
    case 0: mc_part(d, 0, 0, 16, 16); break;
    case 1: mc_part(d, 0, 0, 16, 8); mc_part(d, 0, 8, 16, 8); break;
    case 2: mc_part(d, 0, 0, 8, 16); mc_part(d, 8, 0, 8, 16); break;
    default:
        for (int i = 0; i < 4; i++) {
            int x = (i & 1) * 8, y = (i >> 1) * 8;
            switch (d->sub[i]) {
            case 0: mc_part(d, x, y, 8, 8); break;
            case 1: mc_part(d, x, y, 8, 4); mc_part(d, x, y + 4, 8, 4); break;
            case 2: mc_part(d, x, y, 4, 8); mc_part(d, x + 4, y, 4, 8); break;
            default: for (int k = 0; k < 4; k++) mc_part(d, x + (k & 1) * 4, y + (k >> 1) * 4, 4, 4);
            }
        }
    }
}

/* ==== deblocking =============================================================================== */
/* bS < 4, luma: 16 samples along the edge as four columns/rows of 8.7.2.3. The edge is brought into
 * registers p2 p1 p0 | q0 q1 q2 of 16 bytes. */
static inline __m128i absd(__m128i a, __m128i b) { return _mm_or_si128(_mm_subs_epu8(a, b), _mm_subs_epu8(b, a)); }
static inline __m128i below(__m128i a, __m128i lim) { return _mm_andnot_si128(_mm_cmpeq_epi8(_mm_max_epu8(a, lim), a), _mm_set1_epi8(-1)); }   /* a < lim */

static inline __m128i filt_p1(__m128i p2, __m128i p1, __m128i avg, __m128i tc)
{   /* p1 + clip3(-tc, tc, (p2 + avg - 2 p1) >> 1) = clamp((p2 + avg) >> 1, p1 - tc, p1 + tc) */
    __m128i m = _mm_avg_epu8(p2, avg);
    m = _mm_sub_epi8(m, _mm_and_si128(_mm_xor_si128(p2, avg), _mm_set1_epi8(1)));                      /* rounded down */
    return _mm_min_epu8(_mm_max_epu8(m, _mm_subs_epu8(p1, tc)), _mm_adds_epu8(p1, tc));
}
static void luma_lt4(__m128i r[6], int alpha, int beta, const u8 tc0[4])
{
    __m128i p2 = r[0], p1 = r[1], p0 = r[2], q0 = r[3], q1 = r[4], q2 = r[5], z = _mm_setzero_si128();
    __m128i A = _mm_set1_epi8((char)alpha), B = _mm_set1_epi8((char)beta);
    u32 tv[4];
    for (int i = 0; i < 4; i++) tv[i] = tc0[i] * 0x01010101u;                                           /* 255: bS 0, no filter */
    __m128i t0 = _mm_setr_epi32((int)tv[0], (int)tv[1], (int)tv[2], (int)tv[3]);
    __m128i on = _mm_andnot_si128(_mm_cmpeq_epi8(t0, _mm_set1_epi8(-1)), _mm_set1_epi8(-1));
    on = _mm_and_si128(on, _mm_and_si128(below(absd(p0, q0), A), _mm_and_si128(below(absd(p1, p0), B), below(absd(q1, q0), B))));
    if (!_mm_movemask_epi8(on)) return;
    t0 = _mm_and_si128(t0, on);
    __m128i ap = _mm_and_si128(on, below(absd(p2, p0), B)), aq = _mm_and_si128(on, below(absd(q2, q0), B));
    __m128i tc = _mm_sub_epi8(_mm_sub_epi8(t0, ap), aq);                                                  /* + 1 for each */
    __m128i avg = _mm_avg_epu8(p0, q0);
    r[1] = filt_p1(p2, p1, avg, _mm_and_si128(t0, ap));
    r[4] = filt_p1(q2, q1, avg, _mm_and_si128(t0, aq));
    /* delta = clip3(-tc, tc, ((q0 - p0) * 4 + p1 - q1 + 4) >> 3) */
    __m128i o[2][2];
    for (int h = 0; h < 2; h++) {
#undef U
#define U(v) (h ? _mm_unpackhi_epi8(v, z) : _mm_unpacklo_epi8(v, z))
        __m128i P0 = U(p0), Q0 = U(q0), T = U(tc);
        __m128i dl = _mm_add_epi16(_mm_slli_epi16(_mm_sub_epi16(Q0, P0), 2), _mm_sub_epi16(U(p1), U(q1)));
        dl = _mm_srai_epi16(_mm_add_epi16(dl, _mm_set1_epi16(4)), 3);
        dl = _mm_min_epi16(_mm_max_epi16(dl, _mm_sub_epi16(z, T)), T);
        o[0][h] = _mm_add_epi16(P0, dl); o[1][h] = _mm_sub_epi16(Q0, dl);
#undef U
    }
    r[2] = _mm_packus_epi16(o[0][0], o[0][1]);                                                       /* tc is 0 where off: unchanged */
    r[3] = _mm_packus_epi16(o[1][0], o[1][1]);
}

static void luma4_scalar(u8 *p, int xs, int ys, int alpha, int beta)       /* bS 4: xs across the edge, ys along it */
{
    for (int i = 0; i < 16; i++, p += ys) {
        int p0 = p[-xs], p1 = p[-2 * xs], q0 = p[0], q1 = p[xs];
        if (iabs(p0 - q0) >= alpha || iabs(p1 - p0) >= beta || iabs(q1 - q0) >= beta) continue;
        int p2 = p[-3 * xs], q2 = p[2 * xs], sm = iabs(p0 - q0) < (alpha >> 2) + 2;
        if (sm && iabs(p2 - p0) < beta) {
            int p3 = p[-4 * xs];
            p[-xs] = (u8)((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3);
            p[-2 * xs] = (u8)((p2 + p1 + p0 + q0 + 2) >> 2);
            p[-3 * xs] = (u8)((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3);
        } else p[-xs] = (u8)((2 * p1 + p0 + q1 + 2) >> 2);
        if (sm && iabs(q2 - q0) < beta) {
            int q3 = p[3 * xs];
            p[0] = (u8)((q2 + 2 * q1 + 2 * q0 + 2 * p0 + p1 + 4) >> 3);
            p[xs] = (u8)((q2 + q1 + q0 + p0 + 2) >> 2);
            p[2 * xs] = (u8)((2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3);
        } else p[0] = (u8)((2 * q1 + q0 + p1 + 2) >> 2);
    }
}

static void edge_luma(u8 *p, int st, int vert, int alpha, int beta, const u8 bs[4], const u8 tab[3])
{
    if (bs[0] == 4) { if (vert) luma4_scalar(p, 1, st, alpha, beta); else luma4_scalar(p, st, 1, alpha, beta); return; }
    u8 tc[4];
    for (int i = 0; i < 4; i++) tc[i] = bs[i] ? tab[bs[i] - 1] : 255;
    __m128i r[6];
    if (!vert) {
        for (int i = 0; i < 6; i++) r[i] = _mm_loadu_si128((__m128i *)(p + (i - 3) * st));
        luma_lt4(r, alpha, beta, tc);
        for (int i = 1; i < 5; i++) _mm_storeu_si128((__m128i *)(p + (i - 3) * st), r[i]);
    } else {
        ALIGN16 u8 t[8][16];
        for (int y = 0; y < 16; y++) for (int x = 0; x < 6; x++) t[x][y] = p[y * st + x - 3];
        for (int i = 0; i < 6; i++) r[i] = _mm_load_si128((__m128i *)t[i]);
        luma_lt4(r, alpha, beta, tc);
        for (int i = 1; i < 5; i++) _mm_store_si128((__m128i *)t[i], r[i]);
        for (int y = 0; y < 16; y++) for (int x = 1; x < 5; x++) p[y * st + x - 3] = t[x][y];
    }
}
static void edge_chroma(u8 *p, int xs, int ys, int alpha, int beta, const u8 bs[4], const u8 tab[3])
{
    for (int i = 0; i < 8; i++, p += ys) {
        int b = bs[i >> 1];
        if (!b) continue;
        int p0 = p[-xs], p1 = p[-2 * xs], q0 = p[0], q1 = p[xs];
        if (iabs(p0 - q0) >= alpha || iabs(p1 - p0) >= beta || iabs(q1 - q0) >= beta) continue;
        if (b == 4) { p[-xs] = (u8)((2 * p1 + p0 + q1 + 2) >> 2); p[0] = (u8)((2 * q1 + q0 + p1 + 2) >> 2); }
        else {
            int tc = tab[b - 1] + 1, dl = ((q0 - p0) * 4 + p1 - q1 + 4) >> 3;
            dl = CLIP3(-tc, tc, dl);
            p[-xs] = clip8(p0 + dl); p[0] = clip8(q0 - dl);
        }
    }
}

static inline int mvfar(const s16 a[2], const s16 b[2]) { return iabs(a[0] - b[0]) >= 4 || iabs(a[1] - b[1]) >= 4; }
/* do two inter blocks (4x4 indexes in the picture) differ in reference frames or motion? */
static int motion_differs(const h264dec *d, int xp, int yp, int xq, int yq)
{
    const frame_t *f = d->cur;
    int p = yp * d->b4s + xp, q = yq * d->b4s + xq, p8 = (yp >> 1) * d->b8s + (xp >> 1), q8 = (yq >> 1) * d->b8s + (xq >> 1);
    s32 a0 = f->rid[0][p8], a1 = f->rid[1][p8], b0 = f->rid[0][q8], b1 = f->rid[1][q8];
    const s16 *pa = f->mv[0][p], *pb = f->mv[1][p], *qa = f->mv[0][q], *qb = f->mv[1][q];
    if (a0 == b0 && a1 == b1) {
        if (!mvfar(pa, qa) && !mvfar(pb, qb)) return 0;
        return a0 != a1 || mvfar(pa, qb) || mvfar(pb, qa);
    }
    if (a0 == b1 && a1 == b0) return mvfar(pa, qb) || mvfar(pb, qa);
    return 1;
}

static void deblock_mb(h264dec *d, int mx, int my)
{
    const int n = my * d->mbw + mx, mono = d->csps.chroma_idc == 0;
    const mbi_t *m = &d->mbi[n];
    if (!m->slice || m->db_idc == 1) return;
    u8 *pl[3] = { d->cur->pl[0] + my * 16 * d->ls + mx * 16, d->cur->pl[1] + my * 8 * d->cs + mx * 8, d->cur->pl[2] + my * 8 * d->cs + mx * 8 };
    for (int dir = 0; dir < 2; dir++) {                         /* vertical edges first, then horizontal ones */
        const mbi_t *nb = dir ? (my ? m - d->mbw : NULL) : (mx ? m - 1 : NULL);
        if (nb && (!nb->slice || (m->db_idc == 2 && nb->slice != m->slice))) nb = NULL;
        for (int e = nb ? 0 : 1; e < 4; e++) {
            if (m->t8 && (e & 1)) continue;
            const mbi_t *o = e ? m : nb;
            u8 bs[4];
            if (m->type != MB_INTER || o->type != MB_INTER) memset(bs, e ? 3 : 4, 4);
            else {
                int same = e && m->flat, any = 0;
                for (int k = 0; k < 4; k++) {
                    int xq = dir ? k : e, yq = dir ? e : k, bq = yq * 4 + xq;
                    int bp = e ? (dir ? bq - 4 : bq - 1) : (dir ? bq + 12 : bq + 3);
                    if ((m->nz >> bq & 1) || (o->nz >> bp & 1)) bs[k] = 2;
                    else if (same) bs[k] = 0;
                    else bs[k] = (u8)motion_differs(d, mx * 4 + xq - !dir, my * 4 + yq - dir, mx * 4 + xq, my * 4 + yq);
                    any |= bs[k];
                }
                if (!any) continue;
            }
            for (int c = 0; c < (mono ? 1 : 3); c++) {
                if (c && (e & 1)) break;
                int q1 = c ? m->qpc[c - 1] : m->qp, q2 = c ? o->qpc[c - 1] : o->qp, q = (q1 + q2 + 1) >> 1;
                int ia = CLIP3(0, 51, q + m->db_off_a), ib = CLIP3(0, 51, q + m->db_off_b);
                int al = db_alpha[ia], be = db_beta[ib];
                if (!al || !be) continue;
                int st = c ? d->cs : d->ls;
                if (!c) edge_luma(pl[0] + (dir ? 4 * e * st : 4 * e), st, !dir, al, be, bs, db_tc0[ia]);
                else edge_chroma(pl[c] + (dir ? 2 * e * st : 2 * e), dir ? st : 1, dir ? 1 : st, al, be, bs, db_tc0[ia]);
            }
        }
    }
}
void h264_deblock_row(h264dec *d, int y) { for (int x = 0; x < d->mbw; x++) deblock_mb(d, x, y); }
#endif
