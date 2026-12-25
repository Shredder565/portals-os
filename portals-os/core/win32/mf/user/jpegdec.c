/*
 * jpegdec.c - a JPEG decoder (ITU-T T.81 sequential and progressive DCT,
 * Huffman, 8-bit; SOF0, SOF1 and SOF2) for Motion JPEG video (srcreader.c) and still
 * pictures: 1 (grey) or 3 (YCbCr) components, any sampling factors up to 4,
 * interleaved and non-interleaved scans, restart markers, Motion JPEG frames
 * without a DHT segment (the standard tables of Annex K, AVI1 style),
 * Adobe-style RGB (no transform). Integer IDCT (Loeffler-Ligtenberg-
 * Moschytz, 12-bit fixed point), libjpeg's "fancy" triangle upsampling for
 * 4:2:2 and 4:2:0 chroma, JFIF YCbCr -> RGB. Output: 32-bit BGRX rows.
 * Not supported: lossless JPEG, arithmetic coding, 12-bit samples, CMYK
 * (errors, never a wrong picture). The input may come from the internet: every
 * table, factor and length is checked.
 * tests/media/run-host.sh compares the output with Pillow's (libjpeg).
 */
#include "codec.h"
#include "jpegtab.h"

typedef struct {
    int present;
    u8 vals[256];
    u16 lut[512];                       /* 9-bit lookahead: len << 8 | symbol, 0 = longer code */
    s32 maxcode[18];
    s32 valptr[17];
    s32 mincode[17];
} jhuff_t;

typedef struct {
    int id, h, v, tq, td, ta;
    int bw, bh;                         /* blocks across / down in the component's plane */
    u8 *plane; int stride;
    int dcpred;
    s16 *coef;                          /* progressive: the coefficients of all blocks until the last scan */
} jcomp_t;

typedef struct {
    const u8 *p, *end;
    u32 buf; int cnt;                   /* bit buffer: cnt valid bits at the top */
    int marker;                         /* a marker was met: zeros from now on */
    u16 q[4][64];
    jhuff_t dc[4], ac[4];
    jcomp_t c[4];
    int nc, width, height, hmax, vmax, mcux, mcuy, restart, adobe, transform;
    int progressive, ss, se, ah, al, eobrun;
} jdec_t;

static const u8 zigzag[64 + 16] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55,
    62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63    /* bad streams: k runs past 63 */
};

static int build_huff(jhuff_t *h, const u8 *bits, const u8 *vals)
{
    int k = 0, code = 0;
    memset(h, 0, sizeof *h);
    for (int l = 1; l <= 16; l++) k += bits[l - 1];
    if (k > 256) return -1;
    memcpy(h->vals, vals, (size_t)k);
    k = 0;
    for (int l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        int n = bits[l - 1];
        if (code + n > (1 << l)) return -1;               /* more codes than this length has */
        for (int i = 0; i < n; i++, k++, code++) {
            if (l <= 9) {
                int shift = 9 - l;
                for (int j = 0; j < (1 << shift); j++) h->lut[(code << shift) | j] = (u16)(l << 8 | h->vals[k]);
            }
        }
        h->maxcode[l] = n ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    h->present = 1;
    return 0;
}

/* ---- entropy-coded data ---- */
static void fill(jdec_t *d)
{
    while (d->cnt <= 24) {
        u32 b = 0;
        if (!d->marker && d->p < d->end) {
            b = *d->p++;
            if (b == 0xFF) {
                int n = d->p < d->end ? *d->p : 0;
                if (n == 0) d->p++;                              /* stuffed zero byte */
                else { d->marker = 1; d->p--; b = 0; }             /* a marker: leave it for the caller */
            }
        }
        d->buf |= b << (24 - d->cnt);
        d->cnt += 8;
    }
}
static inline int getbit_(jdec_t *d) { if (d->cnt < 1) fill(d); int v = (int)(d->buf >> 31); d->buf <<= 1; d->cnt--; return v; }
static inline int getbits_(jdec_t *d, int n)
{
    if (!n) return 0;
    if (d->cnt < n) fill(d);
    int v = (int)(d->buf >> (32 - n));
    d->buf <<= n; d->cnt -= n;
    return v;
}
static inline int extend(int v, int n) { return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v; }

static int decode_huff(jdec_t *d, const jhuff_t *h)
{
    if (d->cnt < 16) fill(d);
    int e = h->lut[d->buf >> 23];
    if (e) { int l = e >> 8; d->buf <<= l; d->cnt -= l; return e & 0xFF; }
    int code = (int)(d->buf >> 23), l = 9;               /* 9 bits did not finish the code */
    d->buf <<= 9; d->cnt -= 9;
    while (l < 16 && code > h->maxcode[l]) { code = (code << 1) | getbit_(d); l++; }
    if (code > h->maxcode[l]) return 0;                  /* bad code: a zero symbol */
    return h->vals[h->valptr[l] + code - h->mincode[l]];
}

/* ---- IDCT ---- */
#define F2F(x) ((int)((x) * 4096 + 0.5))
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7) \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3; \
    p2 = s2; p3 = s6; \
    p1 = (p2 + p3) * F2F(0.5411961f); \
    t2 = p1 + p3 * F2F(-1.847759065f); \
    t3 = p1 + p2 * F2F(0.765366865f); \
    p2 = s0; p3 = s4; \
    t0 = (p2 + p3) * 4096; t1 = (p2 - p3) * 4096; \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2; \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1; \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2; \
    p5 = (p3 + p4) * F2F(1.175875602f); \
    t0 = t0 * F2F(0.298631336f); t1 = t1 * F2F(2.053119869f); \
    t2 = t2 * F2F(3.072711026f); t3 = t3 * F2F(1.501321110f); \
    p1 = p5 + p1 * F2F(-0.899976223f); p2 = p5 + p2 * F2F(-2.562915447f); \
    p3 = p3 * F2F(-1.961570560f); p4 = p4 * F2F(-0.390180644f); \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static inline u8 clamp8(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void idct_block(const int *in, u8 *out, int stride)
{
    int tmp[64];
    for (int i = 0; i < 8; i++) {                         /* columns */
        const int *s = in + i;
        if (!s[8] && !s[16] && !s[24] && !s[32] && !s[40] && !s[48] && !s[56]) {
            int dc = s[0] * 4;
            for (int k = 0; k < 8; k++) tmp[k * 8 + i] = dc;
            continue;
        }
        IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
        x0 += 512; x1 += 512; x2 += 512; x3 += 512;
        tmp[0 * 8 + i] = (x0 + t3) >> 10; tmp[7 * 8 + i] = (x0 - t3) >> 10;
        tmp[1 * 8 + i] = (x1 + t2) >> 10; tmp[6 * 8 + i] = (x1 - t2) >> 10;
        tmp[2 * 8 + i] = (x2 + t1) >> 10; tmp[5 * 8 + i] = (x2 - t1) >> 10;
        tmp[3 * 8 + i] = (x3 + t0) >> 10; tmp[4 * 8 + i] = (x3 - t0) >> 10;
    }
    for (int i = 0; i < 8; i++) {                         /* rows */
        const int *s = tmp + i * 8;
        u8 *o = out + i * stride;
        IDCT_1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7])
        x0 += 65536 + (128 << 17); x1 += 65536 + (128 << 17); x2 += 65536 + (128 << 17); x3 += 65536 + (128 << 17);
        o[0] = clamp8((x0 + t3) >> 17); o[7] = clamp8((x0 - t3) >> 17);
        o[1] = clamp8((x1 + t2) >> 17); o[6] = clamp8((x1 - t2) >> 17);
        o[2] = clamp8((x2 + t1) >> 17); o[5] = clamp8((x2 - t1) >> 17);
        o[3] = clamp8((x3 + t0) >> 17); o[4] = clamp8((x3 - t0) >> 17);
    }
}

static int decode_block(jdec_t *d, jcomp_t *c, u8 *out)
{
    int blk[64];
    memset(blk, 0, sizeof blk);
    const jhuff_t *dc = &d->dc[c->td], *ac = &d->ac[c->ta];
    if (!dc->present || !ac->present) return -1;
    const u16 *q = d->q[c->tq];
    int t = decode_huff(d, dc);
    if (t > 15) return -1;
    int diff = t ? extend(getbits_(d, t), t) : 0;
    c->dcpred = (s16)(c->dcpred + diff);
    blk[0] = c->dcpred * q[0];
    for (int k = 1; k < 64;) {
        int rs = decode_huff(d, ac), r = rs >> 4, s = rs & 15;
        if (!s) { if (r != 15) break; k += 16; continue; }
        k += r;
        if (k > 63) break;
        blk[zigzag[k]] = extend(getbits_(d, s), s) * q[k];
        k++;
    }
    idct_block(blk, out, c->stride);
    return 0;
}

/* one block of a progressive scan (T.81 G.1.2): coefficients ss..se, first bits (ah = 0) or one more bit */
static int decode_prog(jdec_t *d, jcomp_t *c, s16 *b)
{
    if (d->ss == 0) {                                     /* DC */
        if (d->ah) { if (getbit_(d)) b[0] = (s16)(b[0] | (s16)(1 << d->al)); return 0; }
        const jhuff_t *dc = &d->dc[c->td];
        if (!dc->present) return -1;
        int t = decode_huff(d, dc);
        if (t > 15) return -1;
        c->dcpred = (s16)(c->dcpred + (t ? extend(getbits_(d, t), t) : 0));
        b[0] = (s16)(c->dcpred * (1 << d->al));
        return 0;
    }
    const jhuff_t *ac = &d->ac[c->ta];
    if (!ac->present) return -1;
    int k = d->ss, bit = 1 << d->al;
    if (!d->ah) {
        if (d->eobrun) { d->eobrun--; return 0; }
        while (k <= d->se) {
            int rs = decode_huff(d, ac), r = rs >> 4, s = rs & 15;
            if (!s) { if (r < 15) { d->eobrun = (1 << r) - 1 + (r ? getbits_(d, r) : 0); break; } k += 16; continue; }
            k += r;
            if (k > d->se) break;
            b[zigzag[k++]] = (s16)(extend(getbits_(d, s), s) * bit);
        }
        return 0;
    }
    if (!d->eobrun) while (k <= d->se) {
        int rs = decode_huff(d, ac), r = rs >> 4, s = rs & 15, v = 0;
        if (s) v = getbit_(d) ? bit : -bit;
        else if (r < 15) { d->eobrun = (1 << r) + (r ? getbits_(d, r) : 0); break; }
        for (; k <= d->se; k++) {
            s16 *z = &b[zigzag[k]];
            if (*z) { if (getbit_(d) && !(*z & bit)) *z = (s16)(*z + (*z > 0 ? bit : -bit)); }
            else if (!r--) { if (v) *z = (s16)v; k++; break; }
        }
    }
    if (d->eobrun) {
        for (; k <= d->se; k++) { s16 *z = &b[zigzag[k]]; if (*z && getbit_(d) && !(*z & bit)) *z = (s16)(*z + (*z > 0 ? bit : -bit)); }
        d->eobrun--;
    }
    return 0;
}
static int one_block(jdec_t *d, jcomp_t *c, int bx, int by)
{
    if (d->progressive) return decode_prog(d, c, c->coef + ((size_t)by * (size_t)c->bw + (size_t)bx) * 64);
    return decode_block(d, c, c->plane + (size_t)by * 8 * (size_t)c->stride + (size_t)bx * 8);
}
static void finish_progressive(jdec_t *d)
{
    for (int i = 0; i < d->nc; i++) {
        jcomp_t *c = &d->c[i];
        const u16 *q = d->q[c->tq];
        for (int y = 0; y < c->bh; y++) for (int x = 0; x < c->bw; x++) {
            const s16 *b = c->coef + ((size_t)y * (size_t)c->bw + (size_t)x) * 64;
            int blk[64];
            for (int k = 0; k < 64; k++) blk[zigzag[k]] = b[zigzag[k]] * q[k];
            idct_block(blk, c->plane + (size_t)y * 8 * (size_t)c->stride + (size_t)x * 8, c->stride);
        }
    }
}

static void reset_bits(jdec_t *d) { d->buf = 0; d->cnt = 0; d->marker = 0; d->eobrun = 0; }

/* After restart_interval MCUs: skip to the RSTn marker, reset predictions. */
static void restart(jdec_t *d, const jcomp_t *const *sc, int n)
{
    (void)sc; (void)n;
    reset_bits(d);
    while (d->p + 1 < d->end && !(d->p[0] == 0xFF && d->p[1] >= 0xD0 && d->p[1] <= 0xD7)) d->p++;
    if (d->p + 1 < d->end) d->p += 2;
    for (int i = 0; i < d->nc; i++) d->c[i].dcpred = 0;
}

static int decode_scan(jdec_t *d, jcomp_t **sc, int n)
{
    reset_bits(d);
    for (int i = 0; i < n; i++) sc[i]->dcpred = 0;
    int todo = d->restart;
    if (n == 1) {                                         /* non-interleaved: the component's own blocks */
        jcomp_t *c = sc[0];
        int bw = ((d->width * c->h + d->hmax - 1) / d->hmax + 7) / 8, bh = ((d->height * c->v + d->vmax - 1) / d->vmax + 7) / 8;
        for (int y = 0; y < bh; y++)
            for (int x = 0; x < bw; x++) {
                if (d->restart && !todo--) { restart(d, (const jcomp_t *const *)sc, n); todo = d->restart - 1; }
                if (one_block(d, c, x, y)) return -1;
            }
        return 0;
    }
    for (int my = 0; my < d->mcuy; my++)
        for (int mx = 0; mx < d->mcux; mx++) {
            if (d->restart && !todo--) { restart(d, (const jcomp_t *const *)sc, n); todo = d->restart - 1; }
            for (int i = 0; i < n; i++) {
                jcomp_t *c = sc[i];
                for (int by = 0; by < c->v; by++)
                    for (int bx = 0; bx < c->h; bx++) {
                        if (one_block(d, c, mx * c->h + bx, my * c->v + by)) return -1;
                    }
            }
        }
    return 0;
}

/* ---- colour: upsample a chroma plane row to full width ---- */
static void upsample_row(const jdec_t *d, const jcomp_t *c, int y, u8 *out, int *work)
{
    int fx = d->hmax / c->h, fy = d->vmax / c->v, w = d->width;
    int cw = (d->width * c->h + d->hmax - 1) / d->hmax, ch = (d->height * c->v + d->vmax - 1) / d->vmax;
    int exact = c->h * fx == d->hmax && c->v * fy == d->vmax;
    if (exact && fx == 1 && fy == 1) { memcpy(out, c->plane + y * c->stride, (size_t)w); return; }
    if (exact && fx == 2 && (fy == 1 || fy == 2)) {
        const u8 *row = c->plane + (y / fy) * c->stride;
        if (fy == 2) {                                    /* vertical triangle first: 3 * nearer + farther */
            int cy = y / 2, ny = (y & 1) ? cy + 1 : cy - 1;
            if (ny < 0) ny = 0;
            if (ny >= ch) ny = ch - 1;
            const u8 *far = c->plane + ny * c->stride;
            for (int i = 0; i < cw; i++) work[i] = 3 * row[i] + far[i];
            if (cw == 1) { out[0] = (u8)((work[0] * 4 + 8) >> 4); if (w > 1) out[1] = (u8)((work[0] * 4 + 7) >> 4); return; }
            out[0] = (u8)((work[0] * 4 + 8) >> 4);
            out[1] = (u8)((work[0] * 3 + work[1] + 7) >> 4);
            for (int i = 1; i < cw - 1; i++) {
                out[2 * i] = (u8)((work[i] * 3 + work[i - 1] + 8) >> 4);
                out[2 * i + 1] = (u8)((work[i] * 3 + work[i + 1] + 7) >> 4);
            }
            int i = cw - 1;
            if (2 * i < w) out[2 * i] = (u8)((work[i] * 3 + work[i - 1] + 8) >> 4);
            if (2 * i + 1 < w) out[2 * i + 1] = (u8)((work[i] * 4 + 7) >> 4);
            return;
        }
        if (cw == 1) { out[0] = row[0]; if (w > 1) out[1] = row[0]; return; }
        out[0] = row[0];
        out[1] = (u8)((row[0] * 3 + row[1] + 2) >> 2);
        for (int i = 1; i < cw - 1; i++) {
            out[2 * i] = (u8)((row[i] * 3 + row[i - 1] + 1) >> 2);
            out[2 * i + 1] = (u8)((row[i] * 3 + row[i + 1] + 2) >> 2);
        }
        int i = cw - 1;
        if (2 * i < w) out[2 * i] = (u8)((row[i] * 3 + row[i - 1] + 1) >> 2);
        if (2 * i + 1 < w) out[2 * i + 1] = row[i];
        return;
    }
    const u8 *row = c->plane + (y * c->v / d->vmax) * c->stride;          /* other factors: nearest */
    for (int x = 0; x < w; x++) out[x] = row[x * c->h / d->hmax];
}

int jpeg_info(const u8 *p, int n, jpeg_info_t *info)
{
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return -1;
    int i = 2;
    while (i + 4 <= n) {
        if (p[i] != 0xFF) { i++; continue; }
        int m = p[i + 1];
        if (m == 0xFF) { i++; continue; }
        int len = p[i + 2] << 8 | p[i + 3];
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (i + 9 >= n) return -1;
            info->height = p[i + 5] << 8 | p[i + 6];
            info->width = p[i + 7] << 8 | p[i + 8];
            info->components = p[i + 9];
            return 0;
        }
        i += 2 + len;
    }
    return -1;
}

int jpeg_decode(const u8 *p, int n, u8 *out, int ostride, int maxw, int maxh, jpeg_info_t *info)
{
    jdec_t *d = codec_alloc(sizeof *d);
    if (!d) return -2;
    int err = -1, have_frame = 0, i = 2;
    u8 *planes = NULL;
    int *work = NULL;
    s16 *coefs = NULL;
    int scans = 0;
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) goto done;
    while (i + 4 <= n) {
        if (p[i] != 0xFF) { i++; continue; }
        int m = p[i + 1];
        if (m == 0xFF || m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += m == 0xFF ? 1 : 2; continue; }
        if (m == 0xD9) break;
        int len = p[i + 2] << 8 | p[i + 3];
        const u8 *s = p + i + 4, *e = p + i + 2 + len;
        if (len < 2 || e > p + n) goto done;
        switch (m) {
        case 0xDB:                                            /* DQT */
            while (s < e) {
                int pq = s[0] >> 4, tq = s[0] & 3;
                s++;
                if (e - s < (pq ? 128 : 64)) goto done;
                for (int k = 0; k < 64; k++) { d->q[tq][k] = pq ? (u16)(s[0] << 8 | s[1]) : s[0]; s += pq ? 2 : 1; }
            }
            break;
        case 0xC4:                                            /* DHT */
            while (s + 17 <= e) {
                int tc = s[0] >> 4, th = s[0] & 3, cnt = 0;
                for (int k = 0; k < 16; k++) cnt += s[1 + k];
                if (s + 17 + cnt > e) goto done;
                if (build_huff(tc ? &d->ac[th] : &d->dc[th], s + 1, s + 17)) goto done;
                s += 17 + cnt;
            }
            break;
        case 0xDD: if (len < 4) goto done; d->restart = s[0] << 8 | s[1]; break;     /* DRI */
        case 0xEE:                                            /* APP14 Adobe: colour transform */
            if (len >= 14 && !memcmp(s, "Adobe", 5)) { d->adobe = 1; d->transform = s[11]; }
            break;
        case 0xC0: case 0xC1: case 0xC2: {                    /* SOF0 baseline, SOF1 extended (8-bit), SOF2 progressive */
            if (have_frame || len < 8) goto done;
            d->progressive = m == 0xC2;
            if (s[0] != 8) { err = -3; goto done; }
            d->height = s[1] << 8 | s[2];
            d->width = s[3] << 8 | s[4];
            d->nc = s[5];
            if (d->nc != 1 && d->nc != 3) { err = -3; goto done; }
            if (len < 8 + 3 * d->nc) goto done;
            if (!d->width || !d->height || d->width > 8192 || d->height > 8192) goto done;
            for (int c = 0; c < d->nc; c++) {
                d->c[c].id = s[6 + 3 * c];
                d->c[c].h = s[7 + 3 * c] >> 4;
                d->c[c].v = s[7 + 3 * c] & 15;
                d->c[c].tq = s[8 + 3 * c] & 3;
                if (d->c[c].h < 1 || d->c[c].h > 4 || d->c[c].v < 1 || d->c[c].v > 4) goto done;
                if (d->c[c].h > d->hmax) d->hmax = d->c[c].h;
                if (d->c[c].v > d->vmax) d->vmax = d->c[c].v;
            }
            d->mcux = (d->width + 8 * d->hmax - 1) / (8 * d->hmax);
            d->mcuy = (d->height + 8 * d->vmax - 1) / (8 * d->vmax);
            size_t total = 0;
            for (int c = 0; c < d->nc; c++) {
                d->c[c].bw = d->mcux * d->c[c].h; d->c[c].bh = d->mcuy * d->c[c].v;
                d->c[c].stride = d->c[c].bw * 8;
                total += (size_t)d->c[c].stride * (size_t)d->c[c].bh * 8;
            }
            planes = codec_alloc(total);
            work = codec_alloc(sizeof(int) * (size_t)(d->width + 16));
            if (!planes || !work) { err = -2; goto done; }
            total = 0;
            for (int c = 0; c < d->nc; c++) { d->c[c].plane = planes + total; total += (size_t)d->c[c].stride * (size_t)d->c[c].bh * 8; }
            if (d->progressive) {
                size_t blocks = 0;
                for (int c = 0; c < d->nc; c++) blocks += (size_t)d->c[c].bw * (size_t)d->c[c].bh;
                coefs = codec_alloc(blocks * 64 * sizeof(s16));
                if (!coefs) { err = -2; goto done; }
                blocks = 0;
                for (int c = 0; c < d->nc; c++) { d->c[c].coef = coefs + blocks * 64; blocks += (size_t)d->c[c].bw * (size_t)d->c[c].bh; }
            }
            have_frame = 1;
            break;
        }
        case 0xC3: case 0xC5: case 0xC6: case 0xC7: case 0xC9: case 0xCA: case 0xCB: case 0xCD: case 0xCE: case 0xCF:
            err = -3;                                         /* lossless, hierarchical, arithmetic: not supported */
            goto done;
        case 0xDA: {                                          /* SOS */
            if (!have_frame) goto done;
            int ns = s[0];
            jcomp_t *sc[4];
            if (ns < 1 || ns > d->nc || len < 6 + 2 * ns || ++scans > 100) goto done;
            for (int k = 0; k < ns; k++) {
                int id = s[1 + 2 * k], c;
                for (c = 0; c < d->nc && d->c[c].id != id; c++) {}
                if (c == d->nc) goto done;
                sc[k] = &d->c[c];
                sc[k]->td = s[2 + 2 * k] >> 4 & 3;
                sc[k]->ta = s[2 + 2 * k] & 3;
            }
            d->ss = d->progressive ? s[1 + 2 * ns] & 63 : 0; d->se = d->progressive ? s[2 + 2 * ns] & 63 : 63;
            d->ah = d->progressive ? s[3 + 2 * ns] >> 4 : 0; d->al = d->progressive ? s[3 + 2 * ns] & 15 : 0;
            if (d->progressive && (d->al > 13 || d->se < d->ss || (d->ss && ns != 1) || (!d->ss && d->se))) goto done;
            /* Motion JPEG without DHT: the standard tables */
            if (!d->dc[0].present) build_huff(&d->dc[0], jstd_dc_lum_bits, jstd_dc_vals);
            if (!d->dc[1].present) build_huff(&d->dc[1], jstd_dc_chr_bits, jstd_dc_vals);
            if (!d->ac[0].present) build_huff(&d->ac[0], jstd_ac_lum_bits, jstd_ac_lum_vals);
            if (!d->ac[1].present) build_huff(&d->ac[1], jstd_ac_chr_bits, jstd_ac_chr_vals);
            d->p = e; d->end = p + n;
            if (decode_scan(d, sc, ns)) goto done;
            /* continue after the entropy-coded data: find the next marker */
            const u8 *q = d->p;
            while (q + 1 < p + n && !(q[0] == 0xFF && q[1] != 0 && !(q[1] >= 0xD0 && q[1] <= 0xD7))) q++;
            i = (int)(q - p);
            err = 0;
            continue;
        }
        default: break;
        }
        i += 2 + len;
    }
    if (err || !have_frame) { if (!err) err = -1; goto done; }
    if (d->progressive) finish_progressive(d);
    /* colour conversion into BGRX rows */
    {
        int w = d->width < maxw ? d->width : maxw, h = d->height < maxh ? d->height : maxh;
        u8 *cb = codec_alloc((size_t)d->width * 3 + 48), *cr = cb ? cb + d->width + 16 : NULL, *yf = cb ? cb + 2 * (d->width + 16) : NULL;
        if (!cb) { err = -2; goto done; }
        for (int y = 0; y < h; y++) {
            u8 *o = out + (size_t)y * ostride;
            const u8 *yr = d->c[0].plane + (y * d->c[0].v / d->vmax) * d->c[0].stride;
            if (d->nc == 1) {
                for (int x = 0; x < w; x++) { o[4 * x] = o[4 * x + 1] = o[4 * x + 2] = yr[x]; o[4 * x + 3] = 255; }
                continue;
            }
            if (d->c[0].h != d->hmax || d->c[0].v != d->vmax) { upsample_row(d, &d->c[0], y, yf, work); yr = yf; }
            upsample_row(d, &d->c[1], y, cb, work);
            upsample_row(d, &d->c[2], y, cr, work);
            if (d->adobe && d->transform == 0) {             /* RGB as it is */
                for (int x = 0; x < w; x++) { o[4 * x] = cr[x]; o[4 * x + 1] = cb[x]; o[4 * x + 2] = yr[x]; o[4 * x + 3] = 255; }
                continue;
            }
            for (int x = 0; x < w; x++) {
                int Y = yr[x] << 16, u = cb[x] - 128, v = cr[x] - 128;
                int r = Y + 91881 * v, g = Y - 22554 * u - 46802 * v, b = Y + 116130 * u;   /* 1.402, 0.344136, 0.714136, 1.772 (16.16) */
                o[4 * x] = clamp8((b + 32768) >> 16);
                o[4 * x + 1] = clamp8((g + 32768) >> 16);
                o[4 * x + 2] = clamp8((r + 32768) >> 16);
                o[4 * x + 3] = 255;
            }
        }
        codec_free(cb);
    }
    if (info) { info->width = d->width; info->height = d->height; info->components = d->nc; }
done:
    if (planes) codec_free(planes);
    if (work) codec_free(work);
    if (coefs) codec_free(coefs);
    codec_free(d);
    return err;
}
