/*
 * aacdec.c - AAC-LC audio decoder (ISO/IEC 14496-3 subpart 4), written for
 * Portals: raw_data_block with SCE, CPE and LFE elements, section and scale
 * factor data, all eleven spectral code books with escapes, pulse data,
 * mid/side and intensity stereo, perceptual noise substitution, TNS, long,
 * start, stop and eight-short windows with sine and Kaiser-Bessel shapes,
 * 1024-sample frames, up to 7.1 channels (also from a program config
 * element). HE-AAC streams (SBR, PS) play their AAC-LC part: half the band
 * width, at the core's sampling rate. Not decoded: Main, SSR and LTP
 * profile, 960-sample frames, coupling channel elements.
 */
#include "codec.h"
#if PORTALS_H264
#include "aactab.h"

/* ==== bits ===================================================================================== */
typedef struct { const u8 *p; u32 n, pos; } abits;                 /* n, pos in bits; reading past the end gives zeros */
static u32 peek(const abits *b, u32 k)                              /* k: 1-24 */
{
    u32 v = 0, by = b->pos >> 3;
    for (u32 i = 0; i < 4; i++) v = v << 8 | (by + i < b->n >> 3 ? b->p[by + i] : 0);
    return (v << (b->pos & 7)) >> (32 - k);
}
static u32 get(abits *b, u32 k) { if (!k) return 0; u32 v = peek(b, k); b->pos += k; return v; }
static inline int over(const abits *b) { return b->pos > b->n; }

/* ==== code books =============================================================================== */
typedef struct { u16 first[256]; u16 node[290][2]; } hbook;         /* entry: 0x8000 | symbol << 4 | length (first level), node index, or a leaf 0x8000 | symbol */
static hbook *books;                                                /* 0: scale factors, 1-11 spectral; never freed */
static float *pow43, *win_long[2], *win_short[2];
static struct { float *c, *s, *c2, *s2; } tw[2];         /* DCT-IV twiddles before and after the FFT: 1024, 128 */
static float *fft_c, *fft_s;                                        /* of the 512-point FFT */

static int build(hbook *h, const u32 *t, int n)
{
    int nodes = 1;                                                 /* node 0: the root of the tree (used for the build only) */
    memset(h, 0, sizeof *h);
    for (int i = 0; i < n; i++) {
        u32 len = t[i] & 31, code = t[i] >> 5;
        if (len <= 8) { for (u32 k = code << (8 - len); k < (code + 1) << (8 - len); k++) h->first[k] = (u16)(0x8000 | i << 4 | (int)len); continue; }
        u32 top = code >> (len - 8);
        if (!h->first[top]) { if (nodes >= 290) return -1; h->first[top] = (u16)nodes++; }
        u32 at = h->first[top];
        for (int b = (int)len - 9; b >= 0; b--) {
            u32 bit = code >> b & 1;
            if (!b) { h->node[at][bit] = (u16)(0x8000 | i); break; }
            if (!h->node[at][bit]) { if (nodes >= 290) return -1; h->node[at][bit] = (u16)nodes++; }
            at = h->node[at][bit];
        }
    }
    return 0;
}
static inline int code(abits *b, const hbook *h)                    /* a symbol, or -1 */
{
    u32 e = h->first[peek(b, 8)];
    if (e & 0x8000) { b->pos += e & 15; return (int)(e >> 4 & 0x7FF); }
    if (!e) return -1;
    b->pos += 8;
    for (int i = 0; i < 12; i++) {
        e = h->node[e][get(b, 1)];
        if (e & 0x8000) return (int)(e & 0x7FFF);
        if (!e) return -1;
    }
    return -1;
}

static double bessel0(double x) { double s = 1, t = 1; for (int k = 1; k < 60; k++) { t *= x / (2 * k) * (x / (2 * k)); s += t; } return s; }
static void kbd(float *w, int n, double alpha)                       /* the rising half, n samples */
{
    double sum = 0, acc = 0;
    for (int i = 0; i <= n; i++) { double r = 2.0 * i / n - 1; sum += bessel0(C_PI * alpha * c_sqrt(1 - r * r)); }
    for (int i = 0; i < n; i++) { double r = 2.0 * i / n - 1; acc += bessel0(C_PI * alpha * c_sqrt(1 - r * r)); w[i] = (float)c_sqrt(acc / sum); }
}
static int tables(void)
{
    static volatile u32 state;
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == 2) return 0;
    float *m = codec_alloc(sizeof(float) * (8192 + 2 * 1024 + 2 * 128 + 4 * 512 + 4 * 64 + 2 * 256));
    hbook *bk = codec_alloc(sizeof(hbook) * 12);
    if (!m || !bk) { if (m) codec_free(m); if (bk) codec_free(bk); return -1; }
    float *p43 = m, *wl[2] = { m + 8192, m + 9216 }, *ws[2] = { m + 10240, m + 10368 }, *t = m + 10496;
    for (int i = 0; i < 8192; i++) p43[i] = (float)((double)i * c_cbrt(i));
    for (int i = 0; i < 1024; i++) wl[0][i] = (float)c_sin(C_PI / 2048 * (i + 0.5));
    for (int i = 0; i < 128; i++) ws[0][i] = (float)c_sin(C_PI / 256 * (i + 0.5));
    kbd(wl[1], 1024, 4); kbd(ws[1], 128, 6);
    int bad = build(&bk[0], aac_sf, 121);
    for (int i = 0; i < 11; i++) bad |= build(&bk[i + 1], aac_spec + aac_spec_off[i], aac_spec_off[i + 1] - aac_spec_off[i]);
    if (bad) { codec_free(m); codec_free(bk); return -1; }
    u32 z = 0;
    if (!__atomic_compare_exchange_n(&state, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   /* another thread was faster */
        codec_free(m); codec_free(bk);
        while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2) { }
        return 0;
    }
    for (int k = 0; k < 2; k++) {
        int M = k ? 128 : 1024;
        tw[k].c = t; tw[k].s = t + M / 2; tw[k].c2 = t + M; tw[k].s2 = t + 3 * M / 2; t += 2 * M;
        for (int n = 0; n < M / 2; n++) { double a = C_PI * (4 * n + 1) / (4.0 * M); tw[k].c[n] = (float)c_cos(a); tw[k].s[n] = (float)-c_sin(a); a = C_PI * n / M; tw[k].c2[n] = (float)c_cos(a); tw[k].s2[n] = (float)-c_sin(a); }
    }
    fft_c = t; fft_s = t + 256;
    for (int i = 0; i < 256; i++) { fft_c[i] = (float)c_cos(2 * C_PI * i / 512); fft_s[i] = (float)-c_sin(2 * C_PI * i / 512); }
    pow43 = p43; books = bk;
    for (int i = 0; i < 2; i++) { win_long[i] = wl[i]; win_short[i] = ws[i]; }
    __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
    return 0;
}

/* ==== the inverse MDCT ========================================================================= */
static void fft(float *re, float *im, int n)                         /* n: 512 or 64, in place, decimation in time */
{
    for (int i = 1, j = 0; i < n; i++) {
        int b = n >> 1;
        for (; j & b; b >>= 1) j ^= b;
        j |= b;
        if (i < j) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int h = len >> 1, st = 512 / len;
        for (int i = 0; i < n; i += len)
            for (int k = 0; k < h; k++) {
                float c = fft_c[k * st], s = fft_s[k * st], xr = re[i + k + h] * c - im[i + k + h] * s, xi = re[i + k + h] * s + im[i + k + h] * c;
                re[i + k + h] = re[i + k] - xr; im[i + k + h] = im[i + k] - xi;
                re[i + k] += xr; im[i + k] += xi;
            }
    }
}
/* DCT-IV of X (M = 1024 or 128 values), scaled 1/M, in place. The IMDCT's 2M outputs are this, unfolded:
 * x[n] = u[n + M/2], -u[3M/2 - 1 - n], -u[n - 3M/2] for the first quarter, the middle half, the last quarter. */
static void dct4(float *X, int M)
{
    const int k = M == 128, h = M / 2;
    const float *c = tw[k].c, *s = tw[k].s, *c2 = tw[k].c2, *s2 = tw[k].s2, sc = 1.0f / (float)M;
    float re[512], im[512];
    for (int n = 0; n < h; n++) {
        float a = X[2 * n], b = X[M - 1 - 2 * n];
        re[n] = (a * c[n] - b * s[n]) * sc; im[n] = (a * s[n] + b * c[n]) * sc;
    }
    fft(re, im, h);
    for (int n = 0; n < h; n++) {
        X[2 * n] = re[n] * c2[n] - im[n] * s2[n];
        X[M - 1 - 2 * n] = -(re[n] * s2[n] + im[n] * c2[n]);
    }
}

/* ==== channels ================================================================================= */
typedef struct {
    int seq, shape, max_sfb, groups, glen[8], nswb;
    const u16 *swb;
    u8 cb[8][64];
    s16 sf[8][64];                                                  /* scale factor, noise energy or intensity position */
    int ntns[8];
    struct { u8 len, order, down; float lpc[21]; } tns[8][3];
    float x[1024];
} ics;
typedef struct { float over[1024]; int shape; } chan;
struct aacdec {
    u32 rate, channels, mask;
    int sfi;
    struct { u8 type, tag, ch[2]; } el[16];                          /* the elements of a frame and where their channels go */
    int nel;
    int by_tag;
    chan c[AAC_MAXCH];
    ics i[2];
    float out[AAC_MAXCH][1024];
    u32 seed;
};

static const u32 rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
static int swb_table(int sfi, int sh, const u16 **t)                  /* the number of bands */
{
    static const u16 *const l[13] = { swb_long_96, swb_long_96, swb_long_64, swb_long_48, swb_long_48, swb_long_32, swb_long_24, swb_long_24, swb_long_16, swb_long_16, swb_long_16, swb_long_8, swb_long_8 };
    static const u8 nl[13] = { 41, 41, 47, 49, 49, 51, 47, 47, 43, 43, 43, 40, 40 }, ns[13] = { 12, 12, 12, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15 };
    static const u16 *const s[13] = { swb_short_96, swb_short_96, swb_short_96, swb_short_48, swb_short_48, swb_short_48, swb_short_24, swb_short_24, swb_short_16, swb_short_16, swb_short_16, swb_short_8, swb_short_8 };
    *t = sh ? s[sfi] : l[sfi];
    return sh ? ns[sfi] : nl[sfi];
}

static int ics_info(aacdec_t *a, abits *b, ics *c)
{
    get(b, 1);
    c->seq = (int)get(b, 2); c->shape = (int)get(b, 1);
    c->groups = 1; c->glen[0] = 1;
    if (c->seq == 2) {
        c->max_sfb = (int)get(b, 4);
        u32 g = get(b, 7);
        for (int i = 6; i >= 0; i--) if (g >> i & 1) c->glen[c->groups - 1]++; else c->glen[c->groups++] = 1;
    } else {
        c->max_sfb = (int)get(b, 6);
        if (get(b, 1)) return -1;                                     /* prediction: Main or LTP profile */
    }
    c->nswb = swb_table(a->sfi, c->seq == 2, &c->swb);
    return c->max_sfb > c->nswb ? -1 : 0;
}

static float pow2q(int q)                                             /* 2^(q/4) */
{
    static const float f[4] = { 1, 1.18920711500272106672f, 1.41421356237309504880f, 1.68179283050742908606f };
    int e = q >> 2;
    if (e < -120) return 0;
    if (e > 120) e = 120;
    union { u32 u; float f; } v;
    v.u = (u32)(e + 127) << 23;
    return v.f * f[q & 3];
}

/* individual_channel_stream: the dequantised spectrum in c->x (windows one after the other) */
static int channel_stream(aacdec_t *a, abits *b, ics *c, int common)
{
    int gain = (int)get(b, 8);
    if (!common && ics_info(a, b, c)) return -1;
    const int sh = c->seq == 2, sbits = sh ? 3 : 5, esc = (1 << sbits) - 1;
    for (int g = 0; g < c->groups; g++)                                /* section_data */
        for (int k = 0; k < c->max_sfb; ) {
            u32 cb = get(b, 4), l, n = 0;
            if (cb == 12) return -1;
            while ((l = get(b, (u32)sbits)) == (u32)esc) { n += l; if (over(b)) return -1; }
            n += l;
            if (over(b) || (int)n > c->max_sfb - k) return -1;
            memset(&c->cb[g][k], (int)cb, n);
            k += (int)n;
        }
    int sf = gain, is = 0, noise = gain - 90, first = 1;               /* scale_factor_data */
    for (int g = 0; g < c->groups; g++)
        for (int k = 0; k < c->max_sfb; k++) {
            int cb = c->cb[g][k];
            if (!cb) { c->sf[g][k] = 0; continue; }
            if (cb == 13 && first) { first = 0; noise += (int)get(b, 9) - 256; c->sf[g][k] = (s16)noise; continue; }
            int d = code(b, &books[0]);
            if (d < 0) return -1;
            d -= 60;
            if (cb == 13) { noise += d; c->sf[g][k] = (s16)noise; }
            else if (cb >= 14) { is += d; c->sf[g][k] = (s16)is; }
            else { sf += d; if (sf < 0 || sf > 255) return -1; c->sf[g][k] = (s16)sf; }
        }
    int np = 0, pstart = 0, poff[4], pamp[4];
    if (get(b, 1)) {                                                   /* pulse_data */
        if (sh) return -1;
        np = (int)get(b, 2) + 1; pstart = (int)get(b, 6);
        if (pstart >= c->nswb) return -1;
        for (int i = 0; i < np; i++) { poff[i] = (int)get(b, 5); pamp[i] = (int)get(b, 4); }
    }
    memset(c->ntns, 0, sizeof c->ntns);
    if (get(b, 1))                                                     /* tns_data */
        for (int w = 0; w < (sh ? 8 : 1); w++) {
            int nf = (int)get(b, sh ? 1 : 2), res = 0;
            c->ntns[w] = nf;
            if (nf) res = (int)get(b, 1) + 3;
            for (int f = 0; f < nf; f++) {
                int len = (int)get(b, sh ? 4 : 6), ord = (int)get(b, sh ? 3 : 5);
                if (ord > 20) return -1;
                c->tns[w][f].len = (u8)len; c->tns[w][f].order = (u8)ord;
                if (!ord) continue;
                c->tns[w][f].down = (u8)get(b, 1);
                int cbits = res - (int)get(b, 1);
                float *lpc = c->tns[w][f].lpc, r[21], t[21];
                double ip = ((1 << (res - 1)) - 0.5) / (C_PI / 2), im = ((1 << (res - 1)) + 0.5) / (C_PI / 2);
                for (int i = 0; i < ord; i++) {
                    int v = (int)get(b, (u32)cbits);
                    if (v >> (cbits - 1)) v -= 1 << cbits;
                    r[i] = (float)c_sin(v / (v >= 0 ? ip : im));
                }
                lpc[0] = 1;                                            /* reflection coefficients to direct form */
                for (int m = 1; m <= ord; m++) {
                    for (int i = 1; i < m; i++) t[i] = lpc[i] + r[m - 1] * lpc[m - i];
                    for (int i = 1; i < m; i++) lpc[i] = t[i];
                    lpc[m] = r[m - 1];
                }
            }
        }
    if (get(b, 1)) return -1;                                          /* gain control: SSR profile */
    if (over(b)) return -1;

    /* spectral_data */
    s32 q[1024];
    memset(q, 0, sizeof q);
    int base = 0;                                                      /* the first window of the group */
    for (int g = 0; g < c->groups; base += c->glen[g++])
        for (int k = 0; k < c->max_sfb; k++) {
            const int cb = c->cb[g][k], lo = c->swb[k], hi = c->swb[k + 1];
            if (!cb || cb > 11) continue;
            const hbook *h = &books[cb];
            for (int w = 0; w < c->glen[g]; w++) {
                s32 *o = q + (base + w) * 128;
                for (int i = lo; i < hi; ) {
                    int s = code(b, h);
                    if (s < 0) return -1;
                    if (cb <= 4) {
                        int v[4] = { s / 27, s / 9 % 3, s / 3 % 3, s % 3 };
                        for (int j = 0; j < 4; j++) { if (cb <= 2) v[j]--; else if (v[j] && get(b, 1)) v[j] = -v[j]; o[i + j] = v[j]; }
                        i += 4;
                    } else {
                        int m = cb <= 6 ? 9 : cb <= 8 ? 8 : cb <= 10 ? 13 : 17, v[2] = { s / m, s % m };
                        if (cb <= 6) { v[0] -= 4; v[1] -= 4; }
                        else {
                            u32 sg[2] = { 0, 0 };
                            for (int j = 0; j < 2; j++) if (v[j]) sg[j] = get(b, 1);
                            for (int j = 0; j < 2; j++) {
                                if (v[j] == 16) {
                                    u32 n = 4;
                                    while (get(b, 1)) if (++n > 12) return -1;
                                    v[j] = (int)((1u << n) + get(b, n));
                                }
                                if (sg[j]) v[j] = -v[j];
                            }
                        }
                        o[i] = v[0]; o[i + 1] = v[1];
                        i += 2;
                    }
                }
            }
            if (over(b)) return -1;
        }
    if (np) {
        int at = c->swb[pstart];
        for (int i = 0; i < np; i++) { at += poff[i]; if (at > 1023) return -1; q[at] += q[at] > 0 ? pamp[i] : -pamp[i]; }
    }
    memset(c->x, 0, sizeof c->x);
    base = 0;
    for (int g = 0; g < c->groups; base += c->glen[g++])
        for (int k = 0; k < c->max_sfb; k++) {
            if (!c->cb[g][k] || c->cb[g][k] > 11) continue;
            const float s = pow2q(c->sf[g][k] - 100);
            for (int w = base; w < base + c->glen[g]; w++)
                for (int i = w * 128 + c->swb[k]; i < w * 128 + c->swb[k + 1]; i++) {
                    s32 v = q[i], u = v < 0 ? -v : v;
                    if (u) { float f = pow43[u > 8191 ? 8191 : u] * s; c->x[i] = v < 0 ? -f : f; }
                }
        }
    /* a pulse in a band without a code book has scale factor 0: nothing there */
    return 0;
}

static void noise_band(aacdec_t *a, float *x, int n, int nrg)
{
    float e = 0;
    for (int i = 0; i < n; i++) { a->seed = a->seed * 1664525u + 1013904223u; x[i] = (float)((s32)a->seed >> 8); e += x[i] * x[i]; }
    float s = e > 0 ? pow2q(nrg) / __builtin_sqrtf(e) : 0;
    for (int i = 0; i < n; i++) x[i] *= s;
}
/* PNS, mid/side, intensity for one channel or a pair (r NULL: one) */
static void stereo(aacdec_t *a, ics *l, ics *r, const u8 ms[8][64])
{
    int base = 0;
    for (int g = 0; g < l->groups; base += l->glen[g++])
        for (int k = 0; k < l->max_sfb; k++) {
            const int lo = l->swb[k], n = l->swb[k + 1] - lo, cl = l->cb[g][k], cr = r ? r->cb[g][k] : 0, m = ms ? ms[g][k] : 0;
            for (int w = base; w < base + l->glen[g]; w++) {
                float *x = l->x + w * 128 + lo, *y = r ? r->x + w * 128 + lo : NULL;
                u32 seed = a->seed;
                if (cl == 13) noise_band(a, x, n, l->sf[g][k]);
                if (cr == 13) { if (m && cl == 13) a->seed = seed; noise_band(a, y, n, r->sf[g][k]); }      /* the same noise in both if ms_used */
                if (cr >= 14) {
                    float s = pow2q(-r->sf[g][k]);
                    if ((cr == 14) != (m != 0)) s = -s;
                    for (int i = 0; i < n; i++) y[i] = x[i] * s;
                } else if (m && cl != 13 && cr != 13)
                    for (int i = 0; i < n; i++) { float p = x[i], q = y[i]; x[i] = p + q; y[i] = p - q; }
            }
        }
}

static void tns(const aacdec_t *a, ics *c)
{
    static const u8 mxl[13] = { 31, 31, 34, 40, 42, 51, 46, 46, 42, 42, 42, 39, 39 }, mxs[13] = { 9, 9, 10, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14 };
    const int sh = c->seq == 2;
    int lim = sh ? mxs[a->sfi] : mxl[a->sfi];
    if (lim > c->max_sfb) lim = c->max_sfb;
    for (int w = 0; w < (sh ? 8 : 1); w++) {
        int bottom = c->nswb;
        for (int f = 0; f < c->ntns[w]; f++) {
            int top = bottom, ord = c->tns[w][f].order;
            bottom = top - c->tns[w][f].len;
            if (bottom < 0) bottom = 0;
            int s = c->swb[bottom < lim ? bottom : lim], e = c->swb[top < lim ? top : lim];
            if (!ord || e <= s) continue;
            const float *lpc = c->tns[w][f].lpc;
            float *x = c->x + w * 128;
            int st = 1, n = e - s, at = s;
            if (c->tns[w][f].down) { st = -1; at = e - 1; }
            for (int i = 0; i < n; i++, at += st) {
                float v = x[at];
                for (int j = 1; j <= ord && j <= i; j++) v -= lpc[j] * x[at - j * st];
                x[at] = v > 1e15f ? 1e15f : v < -1e15f ? -1e15f : v;       /* an unstable filter (damaged data) stays finite */
            }
        }
    }
}

/* the windowed overlap-add: 1024 samples to out */
static void filterbank(const ics *c, chan *ch, float *X, float *out)
{
    const float *wl0 = win_long[ch->shape], *ws0 = win_short[ch->shape], *wl1 = win_long[c->shape], *ws1 = win_short[c->shape];
    float *ov = ch->over;
    if (c->seq != 2) {
        dct4(X, 1024);
        /* first half: x[n] = u[n + 512] (n < 512), -u[1535 - n] */
        for (int n = 0; n < 1024; n++) {
            float v = n < 512 ? X[n + 512] : -X[1535 - n];
            float w = c->seq != 3 ? wl0[n] : n < 448 ? 0 : n < 576 ? ws0[n - 448] : 1;
            out[n] = ov[n] + v * w;
        }
        /* second half: -u[511 - n] (n < 512), -u[n - 512] */
        for (int n = 0; n < 1024; n++) {
            float v = n < 512 ? -X[511 - n] : -X[n - 512];
            float w = c->seq != 1 ? wl1[1023 - n] : n < 448 ? 1 : n < 576 ? ws1[127 - (n - 448)] : 0;
            ov[n] = v * w;
        }
    } else {
        float t[2048];
        memset(t, 0, sizeof t);
        for (int w = 0; w < 8; w++) {
            float *u = X + 128 * w, *o = t + 448 + 128 * w;
            const float *w0 = w ? ws1 : ws0;
            dct4(u, 128);
            for (int n = 0; n < 128; n++) o[n] += (n < 64 ? u[n + 64] : -u[191 - n]) * w0[n];
            for (int n = 0; n < 128; n++) o[128 + n] += (n < 64 ? -u[63 - n] : -u[n - 64]) * ws1[127 - n];
        }
        for (int n = 0; n < 1024; n++) { out[n] = ov[n] + t[n]; ov[n] = t[1024 + n]; }
    }
    ch->shape = c->shape;
}

/* ==== the stream =============================================================================== */
static void add_el(aacdec_t *a, int type, int tag, u32 sp0, u32 sp1, u32 *sp, int *n)
{   /* sp: the speaker bit of each channel, in coding order */
    if (a->nel >= 16 || *n + (sp1 ? 2 : 1) > AAC_MAXCH) return;
    a->el[a->nel].type = (u8)type; a->el[a->nel].tag = (u8)tag;
    a->el[a->nel].ch[0] = (u8)*n; sp[(*n)++] = sp0;
    if (sp1) { a->el[a->nel].ch[1] = (u8)*n; sp[(*n)++] = sp1; }
    a->nel++;
}
enum { FL = 1, FR = 2, FC = 4, LFE = 8, BL = 0x10, BR = 0x20, FLC = 0x40, FRC = 0x80, BC = 0x100, SL = 0x200, SR = 0x400 };
static int layout(aacdec_t *a, u32 *sp, int n)                          /* coding order -> WAVE order (ascending speaker bits) */
{
    if (!n) return -1;
    u32 mask = 0;
    for (int i = 0; i < n; i++) { if (!sp[i] || (mask & sp[i])) mask = 0xFFFFFFFFu; if (mask != 0xFFFFFFFFu) mask |= sp[i]; }
    u8 to[AAC_MAXCH];
    for (int i = 0; i < n; i++) { to[i] = 0; for (int j = 0; j < n; j++) to[i] += mask == 0xFFFFFFFFu ? j < i : sp[j] < sp[i]; }
    for (int i = 0; i < a->nel; i++) for (int k = 0; k < (a->el[i].type == 1 ? 2 : 1); k++) a->el[i].ch[k] = to[a->el[i].ch[k]];
    a->channels = (u32)n; a->mask = mask == 0xFFFFFFFFu ? 0 : mask;
    return 0;
}
static int config(aacdec_t *a, int cfg)
{
    u32 sp[AAC_MAXCH];
    int n = 0;
    if (cfg < 1 || cfg > 7) return -1;
    if (cfg == 1 || cfg >= 3) add_el(a, 0, 0, FC, 0, sp, &n);
    if (cfg >= 2) add_el(a, 1, 0, FL, FR, sp, &n);
    if (cfg == 7) add_el(a, 1, 0, SL, SR, sp, &n);             /* (the standard: inner and outer front pairs; what encoders write: 7.1 surround) */
    if (cfg == 4) add_el(a, 0, 1, BC, 0, sp, &n);
    if (cfg >= 5) add_el(a, 1, 1, BL, BR, sp, &n);
    if (cfg >= 6) add_el(a, 3, 0, LFE, 0, sp, &n);
    return layout(a, sp, n);
}
static int program_config(aacdec_t *a, abits *b, int use)
{
    get(b, 4); get(b, 2);
    u32 sfi = get(b, 4), nf = get(b, 4), ns = get(b, 4), nb = get(b, 4), nl = get(b, 2), na = get(b, 3), nc = get(b, 4);
    if (get(b, 1)) get(b, 4);
    if (get(b, 1)) get(b, 4);
    if (get(b, 1)) get(b, 3);
    u32 sp[AAC_MAXCH];
    int n = 0;
    if (use) { a->nel = 0; a->by_tag = 1; if (sfi < 13) a->sfi = (int)sfi; }
    u32 cpes = 0;
    abits look = *b;                                                       /* two front pairs: the first is the inner one */
    for (u32 i = 0; i < nf; i++) { cpes += get(&look, 1); get(&look, 4); }
    int front = 0;
    for (u32 i = 0; i < nf + ns + nb; i++) {
        u32 cpe = get(b, 1), tag = get(b, 4);
        if (!use) continue;
        if (i < nf) { if (!cpe) add_el(a, 0, (int)tag, FC, 0, sp, &n); else if (cpes >= 2 && !front++) add_el(a, 1, (int)tag, FLC, FRC, sp, &n); else add_el(a, 1, (int)tag, FL, FR, sp, &n); }
        else if (i < nf + ns) { if (cpe) add_el(a, 1, (int)tag, SL, SR, sp, &n); else add_el(a, 0, (int)tag, BC, 0, sp, &n); }
        else { if (cpe) add_el(a, 1, (int)tag, BL, BR, sp, &n); else add_el(a, 0, (int)tag, BC, 0, sp, &n); }
    }
    for (u32 i = 0; i < nl; i++) { u32 tag = get(b, 4); if (use) add_el(a, 3, (int)tag, LFE, 0, sp, &n); }
    for (u32 i = 0; i < na; i++) get(b, 4);
    for (u32 i = 0; i < nc; i++) get(b, 5);
    b->pos = (b->pos + 7) & ~7u;
    b->pos += get(b, 8) * 8;
    if (over(b)) return -1;
    return use ? layout(a, sp, n) : 0;
}

aacdec_t *aac_new(const u8 *asc, u32 n)
{
    abits b = { asc, n > 4096 ? 0 : n * 8, 0 };
    if (n < 2 || n > 4096 || tables()) return NULL;
    u32 aot = get(&b, 5);
    if (aot == 31) aot = 32 + get(&b, 6);
    u32 fi = get(&b, 4), rate = fi == 15 ? get(&b, 24) : fi < 13 ? rates[fi] : 0, cfg = get(&b, 4);
    if (aot == 5 || aot == 29) {                                          /* HE-AAC, signalled up front: the core follows */
        if (get(&b, 4) == 15) get(&b, 24);
        aot = get(&b, 5);
        if (aot == 31) aot = 32 + get(&b, 6);
    }
    if (aot != 2 || !rate || rate > 192000 || get(&b, 1)) return NULL;        /* AAC-LC with 1024-sample frames only */
    if (get(&b, 1)) get(&b, 14);
    get(&b, 1);
    aacdec_t *a = codec_alloc(sizeof *a);
    if (!a) return NULL;
    a->rate = rate; a->seed = 1;
    if (fi == 15) {                                                       /* the band tables of the nearest standard rate */
        static const u32 lim[12] = { 92017, 75132, 55426, 46009, 37566, 27713, 23004, 18783, 13856, 11502, 9391, 0 };
        for (fi = 0; fi < 11 && rate < lim[fi]; fi++) { }
    }
    a->sfi = (int)fi;
    if (cfg ? config(a, (int)cfg) : program_config(a, &b, 1)) { codec_free(a); return NULL; }
    return a;
}
void aac_free(aacdec_t *a) { if (a) codec_free(a); }
void aac_reset(aacdec_t *a) { memset(a->c, 0, sizeof a->c); }
void aac_format(const aacdec_t *a, u32 *rate, u32 *channels, u32 *mask) { *rate = a->rate; *channels = a->channels; *mask = a->channels == 1 ? 4 : a->mask; }

static int decode_block(aacdec_t *a, abits *b)
{
    u32 done = 0;                                                         /* elements that have been there */
    for (;;) {
        u32 id = get(b, 3);
        if (over(b)) return -1;
        if (id == 7) return 0;
        if (id == 6) {                                                    /* fill: SBR and other extensions are passed over */
            u32 n = get(b, 4);
            if (n == 15) n += get(b, 8) - 1;
            b->pos += n * 8;
            continue;
        }
        u32 tag = get(b, 4);
        if (id == 4) {
            u32 al = get(b, 1), n = get(b, 8);
            if (n == 255) n += get(b, 8);
            if (al) b->pos = (b->pos + 7) & ~7u;
            b->pos += n * 8;
            continue;
        }
        if (id == 5) { b->pos -= 4; if (program_config(a, b, 0)) return -1; continue; }      /* the configuration again */
        if (id == 2) return -1;                                             /* coupling channel */
        int e = -1;
        for (int i = 0; i < a->nel && e < 0; i++) if (a->el[i].type == id && !(done >> i & 1) && (!a->by_tag || a->el[i].tag == tag)) e = i;
        ics *l = &a->i[0], *r = &a->i[1];
        u8 ms[8][64];
        int common = 0, msp = 0;
        if (id == 1) {
            memset(ms, 0, sizeof ms);
            if ((common = (int)get(b, 1))) {
                if (ics_info(a, b, l)) return -1;
                msp = (int)get(b, 2);
                if (msp == 3) return -1;
                for (int g = 0; g < l->groups && msp; g++) for (int k = 0; k < l->max_sfb; k++) ms[g][k] = msp == 2 ? 1 : (u8)get(b, 1);
                r->seq = l->seq; r->shape = l->shape; r->max_sfb = l->max_sfb; r->groups = l->groups; r->nswb = l->nswb; r->swb = l->swb;
                memcpy(r->glen, l->glen, sizeof l->glen);
            }
        }
        if (channel_stream(a, b, l, common)) return -1;
        if (id == 1 && channel_stream(a, b, r, common)) return -1;
        if (e < 0) continue;                                                /* more elements than the configuration has */
        done |= 1u << e;
        if (id == 1 && common) stereo(a, l, r, ms);
        else { stereo(a, l, NULL, NULL); if (id == 1) stereo(a, r, NULL, NULL); }
        for (int k = 0; k < (id == 1 ? 2 : 1); k++) {
            const int o = a->el[e].ch[k];
            tns(a, &a->i[k]);
            filterbank(&a->i[k], &a->c[o], a->i[k].x, a->out[o]);
        }
    }
}
int aac_decode(aacdec_t *a, const u8 *p, u32 n, float *out)
{
    abits b = { p, n > 0x100000 ? 0x800000 : n * 8, 0 };
    memset(a->out, 0, sizeof a->out);
    int r = decode_block(a, &b);
    if (r) memset(a->c, 0, sizeof a->c);                                     /* damaged: what was decoded, then silence */
    for (u32 c = 0; c < a->channels; c++)
        for (int i = 0; i < 1024; i++) {
            float v = a->out[c][i] * (1.0f / 32768);
            out[(u32)i * a->channels + c] = v > 8 ? 8 : v < -8 ? -8 : v == v ? v : 0;
        }
    return r;
}
#endif
