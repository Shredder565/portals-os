/*
 * h264mb.c - the macroblock layer of the H.264 decoder: slice data with
 * CAVLC (9.2) and CABAC (9.3), macroblock and sub-macroblock types, motion
 * vector prediction, skip and direct modes (8.4.1), residual data with
 * dequantisation (8.5), and the reconstruction of each macroblock.
 */
#include "h264int.h"
#if PORTALS_H264
#include "h264tab.h"

static const u8 zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static u8 zz8[64];
static const u8 zorder[16] = { 0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15 };     /* raster 4x4 block <-> decoding order */

/* ==== CAVLC tables ============================================================================= */
/* coeff_token: [class][leading zeros][next 3 bits] -> length << 8 | total << 2 | trailing ones; 0: no such code */
static u16 lut_token[3][16][8], lut_token_c[256];
static u8 lut_zeros[16][512][2], lut_zeros_c[4][8][2], lut_run[8][8][2];       /* { length, value } */

static void lut_fill(u8 (*t)[2], int bits, u32 code, int len, int val)
{
    if (!len || len > bits) return;
    for (u32 i = code << (bits - len), e = (code + 1) << (bits - len); i < e; i++) { t[i][0] = (u8)len; t[i][1] = (u8)val; }
}
void h264_mb_init(void)
{
    static int done;
    if (done) return;
    int x = 0, y = 0;
    for (int i = 0; i < 64; i++) {                             /* the 8x8 zigzag */
        zz8[i] = (u8)(y * 8 + x);
        if ((x + y) & 1) { if (y == 7) x++; else if (!x) y++; else { x--; y++; } }
        else { if (x == 7) y++; else if (!y) x++; else { x++; y--; } }
    }
    for (int n = 0; n < 3; n++)
        for (int t = 0; t <= 16; t++) for (int o = 0; o < 4; o++) {
            u32 code = vlc_coeff[n][t][o][0], len = vlc_coeff[n][t][o][1];
            if (!len) continue;
            u32 bl = 32 - (u32)__builtin_clz(code), lz = len - bl;     /* at most 3 bits follow the first 1 */
            u32 rest = code - (1u << (bl - 1)), sh = 3 - (bl - 1);
            for (u32 i = 0; i < 1u << sh; i++) lut_token[n][lz][rest << sh | i] = (u16)(len << 8 | (u32)t << 2 | (u32)o);
        }
    for (int t = 0; t <= 4; t++) for (int o = 0; o < 4; o++) {
        u32 code = vlc_coeff[4][t][o][0], len = vlc_coeff[4][t][o][1];
        if (len) for (u32 i = code << (8 - len); i < (code + 1) << (8 - len); i++) lut_token_c[i] = (u16)(len << 8 | (u32)t << 2 | (u32)o);
    }
    for (int t = 1; t < 16; t++) for (int z = 0; z <= 16 - t; z++) lut_fill(lut_zeros[t], 9, vlc_zeros[t][z][0], vlc_zeros[t][z][1], z);
    for (int t = 1; t < 4; t++) for (int z = 0; z <= 4 - t; z++) lut_fill(lut_zeros_c[t], 3, vlc_zeros_cdc[t][z][0], vlc_zeros_cdc[t][z][1], z);
    for (int l = 1; l < 8; l++) for (int r = 0; r <= (l < 7 ? l : 6); r++) lut_fill(lut_run[l], 3, vlc_run[l][r][0], vlc_run[l][r][1], r);
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
}

/* residual_block_cavlc: up to max coefficients into out[scan[i]], times dq[scan[i]] (rounded >> sh) if dq.
 * nc: the predicted number of coefficients, -1 for chroma DC. Returns the number, or -1. */
static int cavlc_block(bits_t *b, int nc, int max, const u8 *scan, const u32 *dq, int sh, s16 *out)
{
    u32 v = bs_peek32(b), tok;
    if (nc < 0) tok = lut_token_c[v >> 24];
    else if (nc >= 8) {
        v >>= 26;
        tok = 6 << 8 | (v == 3 ? 0 : ((v >> 2) + 1) << 2 | (v & 3));
    } else {
        int lz = v ? __builtin_clz(v) : 16;
        tok = lz > 15 ? 0 : lut_token[nc < 2 ? 0 : nc < 4 ? 1 : 2][lz][(v << lz) >> 28 & 7];
    }
    if (!tok) return -1;
    bs_skip(b, tok >> 8);
    int total = (tok >> 2) & 31, ones = tok & 3;
    if (!total) return 0;
    if (total > max || ones > total) return -1;
    s32 lev[16];
    int sl = total > 10 && ones < 3;
    for (int i = 0; i < total; i++) {
        if (i < ones) { lev[i] = bs_bit(b) ? -1 : 1; continue; }
        v = bs_peek32(b);
        if (!v) return -1;
        u32 pre = (u32)__builtin_clz(v);
        if (pre > 25) return -1;
        bs_skip(b, pre + 1);
        u32 code = (pre < 15 ? pre : 15) << sl, size = pre == 14 && !sl ? 4 : pre >= 15 ? pre - 3 : (u32)sl;
        code += bs_get(b, size);
        if (pre >= 15 && !sl) code += 15;
        if (pre >= 16) code += (1u << (pre - 3)) - 4096;
        if (i == ones && ones < 3) code += 2;
        s32 l = code & 1 ? -(s32)((code + 1) >> 1) : (s32)((code + 2) >> 1);
        lev[i] = l;
        if (!sl) sl = 1;
        if (iabs(l) > 3 << (sl - 1) && sl < 6) sl++;
    }
    int zeros = 0;
    if (total < max) {
        const u8 *e = nc < 0 ? lut_zeros_c[total][bs_peek32(b) >> 29] : lut_zeros[total][bs_peek32(b) >> 23];
        if (!e[0]) return -1;
        bs_skip(b, e[0]);
        zeros = e[1];
    }
    int pos = zeros + total - 1;
    if (pos >= max) return -1;
    for (int i = 0; i < total; i++) {
        int k = scan[pos];
        out[k] = dq ? (s16)((s32)((u32)lev[i] * dq[k] + (1u << (sh - 1))) >> sh) : (s16)lev[i];
        if (i == total - 1) break;
        int run = 0;
        if (zeros > 0) {
            v = bs_peek32(b);
            const u8 *e = lut_run[zeros < 7 ? zeros : 7][v >> 29];
            if (e[0]) { run = e[1]; bs_skip(b, e[0]); }
            else {                                              /* zerosLeft > 6, run 7-14: 000 0..01 */
                int lz = v ? __builtin_clz(v) : 32;
                if (zeros < 7 || lz > 10) return -1;
                run = lz + 4; bs_skip(b, (u32)lz + 1);
            }
            if (run > zeros) return -1;
            zeros -= run;
        }
        pos -= run + 1;
    }
    return total;
}

/* ==== CABAC ==================================================================================== */
static inline void cb_fill(cabac_t *c)
{
    while (c->bits < 40) {
        u32 v = 0;
        if (c->p < c->end) v = *c->p++; else c->over++;         /* zeros after the end; the callers look at over */
        c->val = c->val << 8 | v;
        c->bits += 8;
    }
}
static inline int cb_get(cabac_t *c, u8 *st)
{
    if (c->bits < 8) cb_fill(c);
    u32 s = *st, lps = cabac_lps[s >> 1][(c->range >> 6) & 3];
    c->range -= lps;
    u64 lim = (u64)c->range << c->bits;
    if (c->val < lim) {
        *st = (u8)(cabac_trans[s >> 1][1] << 1 | (s & 1));
        if (c->range < 256) { c->range <<= 1; c->bits--; }
        return (int)(s & 1);
    }
    c->val -= lim;
    int sh = __builtin_clz(lps) - 23;
    c->range = lps << sh; c->bits -= sh;
    *st = (u8)(cabac_trans[s >> 1][0] << 1 | ((s & 1) ^ (s < 2)));
    return (int)((s & 1) ^ 1);
}
static inline int cb_bypass(cabac_t *c)
{
    if (c->bits < 8) cb_fill(c);
    c->bits--;
    u64 lim = (u64)c->range << c->bits;
    if (c->val < lim) return 0;
    c->val -= lim;
    return 1;
}
static inline int cb_terminate(cabac_t *c)
{
    if (c->bits < 8) cb_fill(c);
    c->range -= 2;
    if (c->val >= (u64)c->range << c->bits) return 1;
    if (c->range < 256) { c->range <<= 1; c->bits--; }
    return 0;
}
static void cb_start(h264dec *d)
{
    cabac_t *c = &d->cb;
    memset(c, 0, sizeof *c);
    c->p = d->bs.p + ((d->bs.pos + 7) >> 3); c->end = d->bs.p + (d->bs.end >> 3);
    c->range = 510; c->bits = -9;
    if (c->p > c->end) c->p = c->end;
    cb_fill(c);
}
static void cb_contexts(h264dec *d)
{
    int k = d->s.type == 2 ? 0 : d->s.cabac_idc + 1, qp = CLIP3(0, 51, d->s.qp);
    for (int i = 0; i < 460; i++) {
        int v = ((cabac_mn[i][k][0] * qp) >> 4) + cabac_mn[i][k][1];
        v = CLIP3(1, 126, v);
        d->ctx[i] = (u8)(v <= 63 ? (63 - v) << 1 : (v - 64) << 1 | 1);
    }
}
#define G(i) cb_get(&d->cb, &d->ctx[i])

static const u8 sig8[63] = { 0, 1, 2, 3, 4, 5, 5, 4, 4, 3, 3, 4, 4, 4, 5, 5, 4, 4, 4, 4, 3, 3, 6, 7, 7, 7, 8, 9, 10, 9, 8, 7, 7, 6, 11, 12, 13, 11, 6, 7, 8, 9,
                             14, 10, 9, 8, 6, 11, 12, 13, 11, 6, 9, 14, 10, 9, 11, 12, 13, 11, 14, 10, 12 };
static const u8 last8[63] = { 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4,
                              4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7, 8, 8, 8 };
/* the coefficients of a block whose coded_block_flag is 1. cat: 0 I16 DC, 1 I16 AC, 2 luma 4x4, 3 chroma DC, 4 chroma AC, 5 luma 8x8 */
static int cabac_block(h264dec *d, int cat, int max, const u8 *scan, const u32 *dq, int sh, s16 *out)
{
    static const u16 osig[6] = { 105, 120, 134, 149, 152, 402 }, olast[6] = { 166, 181, 195, 210, 213, 417 }, oabs[6] = { 227, 237, 247, 257, 266, 426 };
    cabac_t c = d->cb;                                          /* a local copy lives in registers */
    u8 *cs = d->ctx + osig[cat], *cl = d->ctx + olast[cat], *ca = d->ctx + oabs[cat];
    u8 at[64];
    int n = 0, i;
    if (cat == 5) {
        for (i = 0; i < 63; i++) if (cb_get(&c, cs + sig8[i])) { at[n++] = (u8)i; if (cb_get(&c, cl + last8[i])) break; }
    } else {
        for (i = 0; i < max - 1; i++) {
            int k = cat == 3 && i > 2 ? 2 : i;
            if (cb_get(&c, cs + k)) { at[n++] = (u8)i; if (cb_get(&c, cl + k)) break; }
        }
    }
    if (i == max - 1) at[n++] = (u8)i;
    int eq1 = 0, gt1 = 0, mx = 4 - (cat == 3);
    for (i = n - 1; i >= 0; i--) {
        u32 v = 0;
        if (cb_get(&c, ca + (gt1 ? 0 : eq1 < 3 ? 1 + eq1 : 4))) {
            u8 *g = ca + 5 + (gt1 < mx ? gt1 : mx);
            v = 1;
            while (v < 14 && cb_get(&c, g)) v++;
            if (v == 14) {
                int k = 0;
                while (cb_bypass(&c)) { v += 1u << k; if (++k > 18) { d->cb = c; return -1; } }
                while (k--) v += (u32)cb_bypass(&c) << k;
            }
            gt1++;
        } else eq1++;
        s32 l = cb_bypass(&c) ? -(s32)(v + 1) : (s32)(v + 1);
        int k = scan[at[i]];
        out[k] = dq ? (s16)((s32)((u32)l * dq[k] + (1u << (sh - 1))) >> sh) : (s16)l;
    }
    d->cb = c;
    return n;
}

/* ==== residual data ============================================================================ */
/* the number of coefficients / coded flag of the neighbouring blocks. pl: 0 luma, 1 Cb, 2 Cr; (x, y): 4x4 block in it.
 * *a, *b: the nnz to the left and above, -1 not available */
static inline void nnz_nb(const h264dec *d, int pl, int x, int y, int *a, int *b)
{
    int w = pl ? 2 : 4, o = pl ? 12 + 4 * pl : 0;
    *a = x ? d->m->nnz[o + y * w + x - 1] : d->a ? d->a->nnz[o + y * w + w - 1] : -1;
    *b = y ? d->m->nnz[o + (y - 1) * w + x] : d->b ? d->b->nnz[o + (w - 1) * w + x] : -1;
}
static int block_nc(const h264dec *d, int pl, int x, int y)
{
    int a, b;
    nnz_nb(d, pl, x, y, &a, &b);
    if (a >= 0 && b >= 0) return (a + b + 1) >> 1;
    return a >= 0 ? a : b >= 0 ? b : 0;
}
/* one 4x4 block, coded_block_flag included; returns the coefficient count or -1 */
static int block4(h264dec *d, int cat, int pl, int x, int y, int max, const u8 *scan, const u32 *dq, s16 *out)
{
    if (!d->cpps.cabac) return cavlc_block(&d->bs, block_nc(d, pl, x, y), max, scan, dq, 4, out);
    int a, b, un = d->m->type != MB_INTER;
    nnz_nb(d, pl, x, y, &a, &b);
    static const u8 off[5] = { 85, 89, 93, 97, 101 };
    if (!G(off[cat] + (a < 0 ? un : a != 0) + 2 * (b < 0 ? un : b != 0))) return 0;
    return cabac_block(d, cat, max, scan, dq, 4, out);
}
static int dc_flag(h264dec *d, int cat, int bit)                  /* coded_block_flag of a DC block */
{
    int un = d->m->type != MB_INTER;
    int a = d->a ? d->a->cbfdc >> bit & 1 : un, b = d->b ? d->b->cbfdc >> bit & 1 : un;
    if (!G((cat ? 97 : 85) + a + 2 * b)) return 0;
    d->m->cbfdc |= (u8)(1 << bit);
    return 1;
}

static int residual_luma(h264dec *d)
{
    mbi_t *m = d->m;
    const int intra = m->type != MB_INTER, qp = d->qp;
    s16 *cf = d->coef;
    static const u8 scan_ac[15] = { 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
    if (m->type == MB_I16) {
        s16 dc[16];
        memset(dc, 0, sizeof dc);
        int n = d->cpps.cabac ? dc_flag(d, 0, 0) ? cabac_block(d, 0, 16, zz4, NULL, 0, dc) : 0 : cavlc_block(&d->bs, block_nc(d, 0, 0, 0), 16, zz4, NULL, 0, dc);
        if (n < 0) return -1;
        if (n) {                                                /* the 4x4 Hadamard transform and its own scaling (8.5.10) */
            s32 t[16];
            for (int i = 0; i < 4; i++) {
                int a = dc[4 * i], b = dc[4 * i + 1], c = dc[4 * i + 2], e = dc[4 * i + 3];
                t[4 * i] = a + b + c + e; t[4 * i + 1] = a + b - c - e; t[4 * i + 2] = a - b - c + e; t[4 * i + 3] = a - b + c - e;
            }
            u32 q = d->dq4[0][qp][0];                            /* LevelScale << qp / 6 */
            for (int i = 0; i < 4; i++) {
                s32 a = t[i], b = t[4 + i], c = t[8 + i], e = t[12 + i], r[4] = { a + b + c + e, a + b - c - e, a - b - c + e, a - b + c - e };
                for (int y = 0; y < 4; y++) cf[zorder[y * 4 + i] * 16] = (s16)((s32)((u32)r[y] * q + 32) >> 6);
            }
        }
    }
    for (int b8 = 0; b8 < 4; b8++) {
        int bx = (b8 & 1) * 2, by = (b8 >> 1) * 2;
        if (!(m->cbp >> b8 & 1)) continue;
        if (m->t8) {
            const u32 *dq = d->dq8[!intra][qp];
            int n;
            if (d->cpps.cabac) {
                if ((n = cabac_block(d, 5, 64, zz8, dq, 6, cf + b8 * 64)) < 0) return -1;
                for (int k = 0; k < 4; k++) m->nnz[(by + (k >> 1)) * 4 + bx + (k & 1)] = (u8)n;
            } else {
                n = 0;
                for (int k = 0; k < 4; k++) {                     /* four interleaved blocks of 16 */
                    u8 scan[16];
                    for (int i = 0; i < 16; i++) scan[i] = zz8[4 * i + k];
                    int x = bx + (k & 1), y = by + (k >> 1), c = cavlc_block(&d->bs, block_nc(d, 0, x, y), 16, scan, dq, 6, cf + b8 * 64);
                    if (c < 0) return -1;
                    m->nnz[y * 4 + x] = (u8)c;
                    n += c;
                }
            }
            if (n) m->nz |= (u16)(0x33 << (by * 4 + bx));
        } else {
            const u32 *dq = d->dq4[intra ? 0 : 3][qp];
            for (int k = 0; k < 4; k++) {
                int x = bx + (k & 1), y = by + (k >> 1), i = b8 * 4 + k;
                int c = m->type == MB_I16 ? block4(d, 1, 0, x, y, 15, scan_ac, dq, cf + i * 16) : block4(d, 2, 0, x, y, 16, zz4, dq, cf + i * 16);
                if (c < 0) return -1;
                m->nnz[y * 4 + x] = (u8)c;
                if (c) m->nz |= (u16)(1 << (y * 4 + x));
            }
        }
    }
    return 0;
}
static int residual_chroma(h264dec *d)
{
    mbi_t *m = d->m;
    static const u8 scan_ac[15] = { 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 }, seq[4] = { 0, 1, 2, 3 };
    const int intra = m->type != MB_INTER, cc = m->cbp >> 4;
    if (!cc) return 0;
    for (int c = 0; c < 2; c++) {
        s16 dc[4] = { 0, 0, 0, 0 };
        int n = d->cpps.cabac ? dc_flag(d, 3, 1 + c) ? cabac_block(d, 3, 4, seq, NULL, 0, dc) : 0 : cavlc_block(&d->bs, -1, 4, seq, NULL, 0, dc);
        if (n < 0) return -1;
        if (n) {
            u32 q = d->dq4[(intra ? 1 : 4) + c][m->qpc[c]][0];
            s32 a = dc[0], b = dc[1], e = dc[2], f = dc[3], r[4] = { a + b + e + f, a - b + e - f, a + b - e - f, a - b - e + f };
            for (int i = 0; i < 4; i++) d->coef[256 + 64 * c + 16 * i] = (s16)((s32)((u32)r[i] * q) >> 5);
        }
    }
    if (cc & 2)
        for (int c = 0; c < 2; c++) {
            const u32 *dq = d->dq4[(intra ? 1 : 4) + c][m->qpc[c]];
            for (int i = 0; i < 4; i++) {
                int n = block4(d, 4, 1 + c, i & 1, i >> 1, 15, scan_ac, dq, d->coef + 256 + 64 * c + 16 * i);
                if (n < 0) return -1;
                m->nnz[16 + 4 * c + i] = (u8)n;
            }
        }
    return 0;
}

/* ==== reconstruction =========================================================================== */
static inline void add4(u8 *p, int st, s16 *c, int nz)            /* nz: AC coefficients may be there */
{
    if (nz) h264_idct4(p, st, c); else if (c[0]) h264_idct4_dc(p, st, c);
}
static void recon_luma_residual(h264dec *d)
{
    u8 *p = d->cur->pl[0] + d->mby * 16 * d->ls + d->mbx * 16;
    const mbi_t *m = d->m;
    if (m->t8) { for (int i = 0; i < 4; i++) if (m->cbp >> i & 1) h264_idct8(p + (i >> 1) * 8 * d->ls + (i & 1) * 8, d->ls, d->coef + 64 * i); }
    else for (int r = 0; r < 16; r++) add4(p + (r >> 2) * 4 * d->ls + (r & 3) * 4, d->ls, d->coef + zorder[r] * 16, m->nnz[r]);
}
static void recon_chroma_residual(h264dec *d)
{
    for (int c = 0; c < 2; c++) {
        u8 *p = d->cur->pl[1 + c] + d->mby * 8 * d->cs + d->mbx * 8;
        for (int i = 0; i < 4; i++) add4(p + (i >> 1) * 4 * d->cs + (i & 1) * 4, d->cs, d->coef + 256 + 64 * c + 16 * i, d->m->nnz[16 + 4 * c + i]);
    }
}
static inline int for_intra(const h264dec *d, const mbi_t *n) { return n && (!d->cpps.constrained_intra || n->type != MB_INTER); }

static int recon_intra(h264dec *d, int i16mode)
{
    mbi_t *m = d->m;
    const int st = d->ls, L = for_intra(d, d->a), T = for_intra(d, d->b), TR = for_intra(d, d->c), TL = for_intra(d, d->d);
    u8 *p = d->cur->pl[0] + d->mby * 16 * st + d->mbx * 16;
    /* DC and the modes that need one side only choose by what is there; the others must have their samples */
    static const u8 need[9] = { 2, 1, 0, 2, 7, 7, 7, 2, 1 };         /* 1 left, 2 top, 4 corner */
    if (m->type == MB_I16) {
        if (h264_pred16(p, st, i16mode, L ? (TL ? 2 : 1) : 0, T)) return -1;
        recon_luma_residual(d);
    } else if (m->type == MB_I4) {
        for (int k = 0; k < 16; k++) {
            int r = zorder[k], x = r & 3, y = r >> 2, l = x || L, t = y || T, tl = x && y ? 1 : x ? T : y ? L : TL, mode = m->ipm[r];
            if (need[mode] & ~(l | t << 1 | tl << 2)) return -1;
            if (mode == 2) mode = l && t ? 2 : l ? 9 : t ? 10 : 11;
            /* above right: in the row above, or a block decoded earlier */
            int tr = y ? x < 3 && zorder[r - 3] < k : x < 3 ? T : TR;
            u8 *q = p + y * 4 * st + x * 4;
            h264_pred4(q, st, mode, tr);
            add4(q, st, d->coef + 16 * k, m->nnz[r]);
        }
    } else {
        for (int k = 0; k < 4; k++) {
            int x = k & 1, y = k >> 1, l = x || L, t = y || T, tl = x && y ? 1 : x ? T : y ? L : TL, mode = m->ipm[y * 8 + x * 2];
            if (need[mode] & ~(l | t << 1 | tl << 2)) return -1;
            if (mode == 2) mode = l && t ? 2 : l ? 9 : t ? 10 : 11;
            u8 *q = p + y * 8 * st + x * 8;
            h264_pred8(q, st, mode, l, t, tl, k == 0 ? T : k == 1 ? TR : k == 2);
            if (m->cbp >> k & 1) h264_idct8(q, st, d->coef + 64 * k);
        }
    }
    if (d->csps.chroma_idc)
        for (int c = 1; c < 3; c++) if (h264_predc(d->cur->pl[c] + d->mby * 8 * d->cs + d->mbx * 8, d->cs, m->cmode, L ? (TL ? 2 : 1) : 0, T)) return -1;
    return 0;
}

/* ==== motion vectors =========================================================================== */
/* the vectors and references around the macroblock into the caches */
static void load_motion(h264dec *d)
{
    const frame_t *f = d->cur;
    const int bx = d->mbx * 4, by = d->mby * 4, lists = d->s.type == 1 ? 2 : 1;
    if (lists == 1) memset(d->refc[1], -1, sizeof d->refc[1]);
    for (int l = 0; l < lists; l++) {
        s8 *rc = d->refc[l];
        s16 (*mc)[2] = d->mvc[l];
        const s16 (*mv)[2] = (const s16 (*)[2])f->mv[l];
        const s8 *ri = f->ri[l];
#define PUT(ci, cond, X, Y) do { if (cond) { rc[ci] = ri[((Y) >> 1) * d->b8s + ((X) >> 1)]; memcpy(mc[ci], mv[(Y) * d->b4s + (X)], 4); } \
                                 else { rc[ci] = -2; memset(mc[ci], 0, 4); } } while (0)
        for (int x = 0; x < 4; x++) PUT(CI(x, -1), d->b, bx + x, by - 1);
        for (int y = 0; y < 4; y++) PUT(CI(-1, y), d->a, bx - 1, by + y);
        PUT(CI(4, -1), d->c, bx + 4, by - 1);
        PUT(CI(-1, -1), d->d, bx - 1, by - 1);
#undef PUT
        for (int y = 0; y < 4; y++) { memset(rc + CI(0, y), -1, 4); memset(mc[CI(0, y)], 0, 16); rc[CI(4, y)] = -2; memset(mc[CI(4, y)], 0, 4); }
        if (d->cpps.cabac) {
            memset(d->mvdc[l], 0, sizeof d->mvdc[l]);
            if (d->b) memcpy(d->mvdc[l][CI(0, -1)], d->b->mvd[l][12], 8);
            if (d->a) for (int y = 0; y < 4; y++) memcpy(d->mvdc[l][CI(-1, y)], d->a->mvd[l][4 * y + 3], 2);
        }
    }
    if (d->cpps.cabac) {
        memset(d->dirc, 0, sizeof d->dirc);
        for (int i = 0; i < 4 && lists == 2; i++) {
            if (d->b) d->dirc[CI(i, -1)] = d->b->direct >> (2 + (i >> 1)) & 1;
            if (d->a) d->dirc[CI(-1, i)] = d->a->direct >> ((i & 2) + 1) & 1;
        }
    }
}
/* write the motion of the macroblock back to the picture */
static void store_motion(h264dec *d)
{
    frame_t *f = d->cur;
    const int b4 = d->mby * 4 * d->b4s + d->mbx * 4, b8 = d->mby * 2 * d->b8s + d->mbx * 2;
    for (int l = 0; l < 2; l++) {
        if (l && d->s.type != 1) {
            for (int y = 0; y < 4; y++) memset(f->mv[1][b4 + y * d->b4s], 0, 16);
            for (int y = 0; y < 2; y++) { memset(f->ri[1] + b8 + y * d->b8s, -1, 2); memset(f->rid[1] + b8 + y * d->b8s, -1, 8); }
            continue;
        }
        for (int y = 0; y < 4; y++) memcpy(f->mv[l][b4 + y * d->b4s], d->mvc[l][CI(0, y)], 16);
        for (int i = 0; i < 4; i++) {
            int r = d->refc[l][CI((i & 1) * 2, i & 2)], o = b8 + (i >> 1) * d->b8s + (i & 1);
            f->ri[l][o] = (s8)r;
            f->rid[l][o] = r < 0 ? -1 : d->s.ref[l][r]->id;
        }
    }
    if (d->cpps.cabac && !d->m->skip)
        for (int l = 0; l < (d->s.type == 1 ? 2 : 1); l++) for (int y = 0; y < 4; y++) memcpy(d->m->mvd[l][4 * y], d->mvdc[l][CI(0, y)], 8);
}
static void store_intra_motion(h264dec *d)
{
    frame_t *f = d->cur;
    const int b4 = d->mby * 4 * d->b4s + d->mbx * 4, b8 = d->mby * 2 * d->b8s + d->mbx * 2;
    for (int l = 0; l < 2; l++) {
        for (int y = 0; y < 4; y++) memset(f->mv[l][b4 + y * d->b4s], 0, 16);
        for (int y = 0; y < 2; y++) { memset(f->ri[l] + b8 + y * d->b8s, -1, 2); memset(f->rid[l] + b8 + y * d->b8s, -1, 8); }
    }
}

static inline int median(int a, int b, int c) { int mn = a < b ? a : b, mx = a < b ? b : a; return c < mn ? mn : c > mx ? mx : c; }
/* neighbours A, B, C (D in its place) of a partition at block (x, y), w blocks wide */
static inline int nb_c(const h264dec *d, int l, int x, int y, int w)
{
    int i = CI(x, y), c = i - 8 + w;
    if (d->refc[l][c] == -2 || (y > 0 && x + w < 4 && zorder[(y - 1) * 4 + x + w] > zorder[y * 4 + x])) c = i - 9;
    return c;
}
static void pred_mv(const h264dec *d, int l, int x, int y, int w, int ref, s16 out[2])
{
    const s8 *rc = d->refc[l];
    int a = CI(x, y) - 1, b = CI(x, y) - 8, c = nb_c(d, l, x, y, w);
    int n = (rc[a] == ref) + (rc[b] == ref) + (rc[c] == ref);
    if (n == 1) { memcpy(out, d->mvc[l][rc[a] == ref ? a : rc[b] == ref ? b : c], 4); return; }
    if (n == 0 && rc[b] == -2 && rc[c] == -2 && rc[a] != -2) { memcpy(out, d->mvc[l][a], 4); return; }
    for (int i = 0; i < 2; i++) out[i] = (s16)median(d->mvc[l][a][i], d->mvc[l][b][i], d->mvc[l][c][i]);
}
static inline void fill_mv(h264dec *d, int l, int x, int y, int w, int h, const s16 mv[2])
{
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) memcpy(d->mvc[l][CI(x + i, y + j)], mv, 4);
}
static inline void fill_ref(h264dec *d, int l, int x, int y, int w, int h, int r)
{
    for (int j = 0; j < h; j++) memset(d->refc[l] + CI(x, y + j), r, (size_t)w);
}

static void p_skip(h264dec *d)
{
    s16 mv[2] = { 0, 0 };
    const int a = CI(-1, 0), b = CI(0, -1);
    const s8 *rc = d->refc[0];
#define ZERO(i) (rc[i] == 0 && !d->mvc[0][i][0] && !d->mvc[0][i][1])
    if (rc[a] != -2 && rc[b] != -2 && !ZERO(a) && !ZERO(b)) pred_mv(d, 0, 0, 0, 4, 0, mv);
#undef ZERO
    fill_ref(d, 0, 0, 0, 4, 4, 0);
    fill_mv(d, 0, 0, 0, 4, 4, mv);
    d->shape = 0;
}

/* direct prediction (8.4.1.2) of the 8x8 blocks in mask; sets their sub shapes */
static void direct(h264dec *d, int mask)
{
    const slice_t *s = &d->s;
    const frame_t *col = s->ref[1][0];
    const int b4 = d->mby * 4 * d->b4s + d->mbx * 4, b8 = d->mby * 2 * d->b8s + d->mbx * 2, inf = d->csps.direct8;
    int ref[2] = { -1, -1 };
    s16 mv[2][2] = { { 0, 0 }, { 0, 0 } };
    if (s->spatial_direct) {
        for (int l = 0; l < 2; l++) {
            u8 r = 255;                                        /* MinPositive: -1 and -2 are large as unsigned */
            const s8 *rc = d->refc[l];
            u8 a = (u8)rc[CI(-1, 0)], b = (u8)rc[CI(0, -1)], c = (u8)rc[nb_c(d, l, 0, 0, 4)];
            if (a < r) r = a;
            if (b < r) r = b;
            if (c < r) r = c;
            ref[l] = r < 128 ? r : -1;
        }
        if (ref[0] < 0 && ref[1] < 0) ref[0] = ref[1] = 0;
        else for (int l = 0; l < 2; l++) if (ref[l] >= 0) pred_mv(d, l, 0, 0, 4, ref[l], mv[l]);
    }
    for (int i = 0; i < 4; i++) {
        if (!(mask >> i & 1)) continue;
        int bx = (i & 1) * 2, by = i & 2, o8 = b8 + (i >> 1) * d->b8s + (i & 1);
        int cl = col->ri[0][o8] < 0, cr = col->ri[cl][o8];
        s32 cid = col->rid[cl][o8];
        int r0 = ref[0], r1 = ref[1];
        if (!s->spatial_direct) {
            r0 = r1 = 0;
            if (cr >= 0) { int k; for (k = 0; k < s->nref[0]; k++) if (s->colmap_id[k] == cid) break; r0 = k < s->nref[0] ? k : 0; }
        }
        fill_ref(d, 0, bx, by, 2, 2, r0);
        fill_ref(d, 1, bx, by, 2, 2, r1);
        int colzero_ok = s->ref[1][0]->ref != 2 && cr == 0;
        for (int k = 0; k < 4; k++) {
            int x = bx + (k & 1), y = by + (k >> 1);
            const s16 *cm = col->mv[cl][inf ? b4 + (by ? 3 : 0) * d->b4s + (bx ? 3 : 0) : b4 + y * d->b4s + x];
            s16 m0[2], m1[2];
            if (s->spatial_direct) {
                int cz = colzero_ok && cm[0] >= -1 && cm[0] <= 1 && cm[1] >= -1 && cm[1] <= 1;
                memcpy(m0, mv[0], 4); memcpy(m1, mv[1], 4);
                if (cz && r0 == 0) m0[0] = m0[1] = 0;
                if (cz && r1 == 0) m1[0] = m1[1] = 0;
            } else {
                int dsf = s->dsf[r0], cx = cr < 0 ? 0 : cm[0], cy = cr < 0 ? 0 : cm[1];
                if (dsf == -9999) { m0[0] = (s16)cx; m0[1] = (s16)cy; m1[0] = m1[1] = 0; }
                else { m0[0] = (s16)((dsf * cx + 128) >> 8); m0[1] = (s16)((dsf * cy + 128) >> 8); m1[0] = (s16)(m0[0] - cx); m1[1] = (s16)(m0[1] - cy); }
            }
            memcpy(d->mvc[0][CI(x, y)], m0, 4);
            memcpy(d->mvc[1][CI(x, y)], m1, 4);
        }
        d->sub[i] = 0;
        if (!inf) {
            const s16 (*p)[2] = (const s16 (*)[2])d->mvc[0], (*q)[2] = (const s16 (*)[2])d->mvc[1];
            int c = CI(bx, by);
            if (memcmp(p[c], p[c + 1], 4) || memcmp(p[c], p[c + 8], 4) || memcmp(p[c], p[c + 9], 4) ||
                memcmp(q[c], q[c + 1], 4) || memcmp(q[c], q[c + 8], 4) || memcmp(q[c], q[c + 9], 4)) d->sub[i] = 3;
        }
    }
    d->shape = 3;
}
/* a whole macroblock of direct prediction: one 16x16 block if all its vectors agree */
static void direct_merge(h264dec *d)
{
    for (int i = 0; i < 4; i++) if (d->sub[i]) return;
    for (int l = 0; l < 2; l++) {
        int c = CI(0, 0);
        for (int i = 1; i < 4; i++) {
            int k = CI((i & 1) * 2, i & 2);
            if (d->refc[l][k] != d->refc[l][c] || memcmp(d->mvc[l][k], d->mvc[l][c], 4)) return;
        }
    }
    d->shape = 0;
}

/* ==== syntax elements ========================================================================== */
static int more_data(const bits_t *b)                               /* more_rbsp_data(): anything before the stop bit */
{
    if (b->pos >= b->end) return 0;
    u32 last = b->end;                                              /* h264_nal cut the NAL after its last non-zero byte */
    u32 z = (u32)__builtin_ctz(b->p[(last >> 3) - 1] | 256);
    return b->pos < last - z - 1;
}

static int cabac_itype(h264dec *d, int base, int islice)
{
    if (islice) {
        int c = (d->a && d->a->type != MB_I4 && d->a->type != MB_I8) + (d->b && d->b->type != MB_I4 && d->b->type != MB_I8);
        if (!G(base + c)) return 0;
        base += 2;
    } else if (!G(base)) return 0;
    if (cb_terminate(&d->cb)) return 25;
    int t = 1 + 12 * G(base + 1);
    if (G(base + 2)) t += 4 + 4 * G(base + 2 + islice);
    t += 2 * G(base + 3 + islice);
    t += G(base + 3 + 2 * islice);
    return t;
}
static int cabac_btype(h264dec *d)                                  /* 0-22, or 23 + an intra type */
{
    int c = (d->a && !d->a->btype0) + (d->b && !d->b->btype0);
    if (!G(27 + c)) return 0;
    if (!G(30)) return 1 + G(32);
    int b = G(31) << 3; b |= G(32) << 2; b |= G(32) << 1; b |= G(32);
    if (b < 8) return b + 3;
    if (b == 13) return 23 + cabac_itype(d, 32, 0);
    if (b == 14) return 11;
    if (b == 15) return 22;
    b = b << 1 | G(32);
    return b - 4;
}
static int read_ref(h264dec *d, int l, int x, int y)
{
    int n = d->s.nref[l];
    if (n == 1) return 0;
    if (!d->cpps.cabac) { u32 r = n == 2 ? !bs_bit(&d->bs) : bs_ue(&d->bs); return r < (u32)n ? (int)r : -1; }
    int i = CI(x, y), c = (d->refc[l][i - 1] > 0 && !d->dirc[i - 1]) + 2 * (d->refc[l][i - 8] > 0 && !d->dirc[i - 8]), r = 0;
    while (G(54 + c)) { c = (c >> 2) + 4; if (++r >= 32) return -1; }
    return r < n ? r : -1;
}
static int cabac_mvd(h264dec *d, int base, int sum)
{
    if (!G(base + (sum < 3 ? 0 : sum > 32 ? 2 : 1))) return 0;
    int v = 1, c = 3;
    while (v < 9 && G(base + c)) { if (c < 6) c++; v++; }
    if (v >= 9) {
        int k = 3;
        while (cb_bypass(&d->cb)) { v += 1 << k; if (++k > 20) return 1 << 21; }
        while (k--) v += cb_bypass(&d->cb) << k;
    }
    return cb_bypass(&d->cb) ? -v : v;
}
/* mvd + prediction of one partition */
static void read_mv(h264dec *d, int l, int x, int y, int w, int h, const s16 pred[2])
{
    int i = CI(x, y), dx, dy;
    if (d->cpps.cabac) {
        const u8 *A = d->mvdc[l][i - 1], *B = d->mvdc[l][i - 8];
        dx = cabac_mvd(d, 40, A[0] + B[0]);
        dy = cabac_mvd(d, 47, A[1] + B[1]);
        u8 m[2] = { (u8)(iabs(dx) > 70 ? 70 : iabs(dx)), (u8)(iabs(dy) > 70 ? 70 : iabs(dy)) };
        for (int j = 0; j < h; j++) for (int k = 0; k < w; k++) memcpy(d->mvdc[l][i + 8 * j + k], m, 2);
    } else { dx = bs_se(&d->bs); dy = bs_se(&d->bs); }
    s16 mv[2] = { (s16)((u32)pred[0] + (u32)dx), (s16)((u32)pred[1] + (u32)dy) };
    fill_mv(d, l, x, y, w, h, mv);
}

/* B macroblock types 1-21: the partition shape and which lists the partitions use (bit 0 L0, bit 1 L1) */
static const u8 btypes[23][3] = {
    { 0, 0, 0 }, { 0, 1, 0 }, { 0, 2, 0 }, { 0, 3, 0 }, { 1, 1, 1 }, { 2, 1, 1 }, { 1, 2, 2 }, { 2, 2, 2 }, { 1, 1, 2 }, { 2, 1, 2 }, { 1, 2, 1 }, { 2, 2, 1 },
    { 1, 1, 3 }, { 2, 1, 3 }, { 1, 2, 3 }, { 2, 2, 3 }, { 1, 3, 1 }, { 2, 3, 1 }, { 1, 3, 2 }, { 2, 3, 2 }, { 1, 3, 3 }, { 2, 3, 3 }, { 3, 0, 0 }
};
/* B sub-macroblock types: shape, lists */
static const u8 bsub[13][2] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 1 }, { 2, 1 }, { 1, 2 }, { 2, 2 }, { 1, 3 }, { 2, 3 }, { 3, 1 }, { 3, 2 }, { 3, 3 } };

/* the inter prediction syntax of a macroblock; *no8: transform_size_8x8_flag cannot follow. 0, or -1 */
static int inter_syntax(h264dec *d, int shape, const u8 use[2], int *no8)
{
    const int lists = d->s.type == 1 ? 2 : 1;
    d->shape = shape;
    if (shape == 3) {
        int su[4], sh[4], dm = 0;
        for (int i = 0; i < 4; i++) {
            u32 t;
            if (lists == 1) {
                if (d->cpps.cabac) t = G(21) ? 0 : !G(22) ? 1 : G(23) ? 2 : 3; else t = bs_ue(&d->bs);
                if (t > 3) return -1;
                sh[i] = (int)t; su[i] = 1;
            } else {
                if (d->cpps.cabac) {
                    if (!G(36)) t = 0;
                    else if (!G(37)) t = 1 + (u32)G(39);
                    else {
                        t = 3;
                        if (G(38)) { if (G(39)) t = 11 + (u32)G(39); else t = 7; }
                        if (t < 11) { t += 2 * (u32)G(39); t += (u32)G(39); }
                    }
                } else t = bs_ue(&d->bs);
                if (t > 12) return -1;
                sh[i] = bsub[t][0]; su[i] = bsub[t][1];
                if (!t) dm |= 1 << i;
            }
            if (sh[i] || (su[i] == 0 && !d->csps.direct8)) *no8 = 1;
        }
        if (dm) {
            direct(d, dm);
            d->m->direct = (u8)dm;
            if (d->cpps.cabac) for (int i = 0; i < 4; i++) if (dm >> i & 1) { int c = CI((i & 1) * 2, i & 2); memset(d->dirc + c, 1, 2); memset(d->dirc + c + 8, 1, 2); }
        }
        for (int i = 0; i < 4; i++) if (!(dm >> i & 1)) d->sub[i] = sh[i];
        for (int l = 0; l < lists; l++)
            for (int i = 0; i < 4; i++) {
                if (dm >> i & 1) continue;
                int r = -1, x = (i & 1) * 2, y = i & 2;
                if (su[i] >> l & 1) { r = read_ref(d, l, x, y); if (r < 0) return -1; }
                fill_ref(d, l, x, y, 2, 2, r);
            }
        for (int l = 0; l < lists; l++)
            for (int i = 0; i < 4; i++) {
                if ((dm >> i & 1) || !(su[i] >> l & 1)) continue;
                int x = (i & 1) * 2, y = i & 2, w = sh[i] == 0 || sh[i] == 1 ? 2 : 1, h = sh[i] == 0 || sh[i] == 2 ? 2 : 1, r = d->refc[l][CI(x, y)];
                for (int yy = 0; yy < 2; yy += h) for (int xx = 0; xx < 2; xx += w) {
                    s16 pr[2];
                    pred_mv(d, l, x + xx, y + yy, w, r, pr);
                    read_mv(d, l, x + xx, y + yy, w, h, pr);
                }
            }
        return 0;
    }
    int n = shape ? 2 : 1, w = shape == 2 ? 2 : 4, h = shape == 1 ? 2 : 4;
    for (int l = 0; l < lists; l++)
        for (int i = 0; i < n; i++) {
            int r = -1, x = shape == 2 ? 2 * i : 0, y = shape == 1 ? 2 * i : 0;
            if (use[i] >> l & 1) { r = read_ref(d, l, x, y); if (r < 0) return -1; }
            fill_ref(d, l, x, y, w, h, r);
        }
    for (int l = 0; l < lists; l++)
        for (int i = 0; i < n; i++) {
            if (!(use[i] >> l & 1)) continue;
            int x = shape == 2 ? 2 * i : 0, y = shape == 1 ? 2 * i : 0, r = d->refc[l][CI(x, y)], k = -1;
            if (shape == 1) k = i ? CI(-1, 2) : CI(0, -1);
            else if (shape == 2) k = i ? nb_c(d, l, 2, 0, 2) : CI(-1, 0);
            s16 pr[2];
            if (k >= 0 && d->refc[l][k] == r) memcpy(pr, d->mvc[l][k], 4);
            else pred_mv(d, l, x, y, w, r, pr);
            read_mv(d, l, x, y, w, h, pr);
        }
    return 0;
}

/* coded_block_pattern from its Exp-Golomb code: [intra 4x4 / inter][code], luma | chroma << 4 */
static const u8 cbp_intra[48] = { 47, 31, 15, 0, 23, 27, 29, 30, 7, 11, 13, 14, 39, 43, 45, 46, 16, 3, 5, 10, 12, 19, 21, 26, 28, 35, 37, 42, 44, 1, 2, 4, 8, 17, 18, 20, 24,
                                  6, 9, 22, 25, 32, 33, 34, 36, 40, 38, 41 };
static const u8 cbp_inter[48] = { 0, 16, 1, 2, 4, 8, 32, 3, 5, 10, 12, 15, 47, 7, 11, 13, 14, 6, 9, 31, 35, 37, 42, 44, 33, 34, 36, 40, 39, 43, 45, 46, 17, 18, 20, 24, 19, 21, 26,
                                  28, 23, 27, 29, 30, 22, 25, 38, 41 };
static const u8 cbp_mono[2][16] = { { 15, 0, 7, 11, 13, 14, 3, 5, 10, 12, 1, 2, 4, 8, 6, 9 }, { 0, 1, 2, 4, 8, 3, 5, 10, 12, 15, 7, 11, 13, 14, 6, 9 } };

static int read_cbp(h264dec *d)
{
    const int mono = d->csps.chroma_idc == 0;
    if (!d->cpps.cabac) {
        u32 v = bs_ue(&d->bs);
        int inter = d->m->type == MB_INTER;
        if (v > (mono ? 15u : 47u)) return -1;
        return mono ? cbp_mono[inter][v] : inter ? cbp_inter[v] : cbp_intra[v];
    }
    int c = 0;
    const int A = d->a ? d->a->cbp : 15, B = d->b ? d->b->cbp : 15;
    for (int i = 0; i < 4; i++) {
        int a = i & 1 ? !(c >> (i - 1) & 1) : !(A >> (i + 1) & 1), b = i & 2 ? !(c >> (i - 2) & 1) : !(B >> (i + 2) & 1);
        c |= G(73 + a + 2 * b) << i;
    }
    if (mono) return c;
    int ca = d->a ? d->a->cbp >> 4 : 0, cb = d->b ? d->b->cbp >> 4 : 0;
    if (G(77 + (ca != 0) + 2 * (cb != 0))) c |= (1 + G(81 + (ca == 2) + 2 * (cb == 2))) << 4;
    return c;
}

static void set_qp(h264dec *d)
{
    d->m->qp = (s8)d->qp;
    d->m->qpc[0] = (s8)d->cqp[0][d->qp]; d->m->qpc[1] = (s8)d->cqp[1][d->qp];
}

/* a macroblock that is not skipped */
static int macroblock(h264dec *d)
{
    mbi_t *m = d->m;
    bits_t *b = &d->bs;
    const int cabac = d->cpps.cabac;
    int t = -1, it = -1, i16mode = 0, no8 = 0, t8flag = 0;
    /* mb_type: it is the intra type 0-25, or t the inter type */
    if (d->s.type == 2) it = cabac ? cabac_itype(d, 3, 1) : (int)bs_ue(b);
    else if (d->s.type == 0) {
        if (cabac) {
            if (G(14)) { t = 5; it = cabac_itype(d, 17, 0); }
            else t = !G(15) ? 3 * G(16) : 2 - G(17);
        } else { t = (int)bs_ue(b); if (t >= 5 || t < 0) it = t - 5; }
    } else {
        t = cabac ? cabac_btype(d) : (int)bs_ue(b);
        if (t >= 23 || t < 0) it = t - 23;
    }
    const int inter = it < 0 && d->s.type != 2 && t >= 0;
    if (!inter && (it < 0 || it > 25)) return -1;
    if (!inter) store_intra_motion(d);

    if (!inter && it == 25) {                                    /* I_PCM */
        const u8 *p; u32 left;
        int cs = d->csps.chroma_idc ? 8 : 0;
        if (cabac) {
            cabac_t *c = &d->cb;
            int back = (c->bits - 7) >> 3;                       /* the engine is 9 bits + renormalisation ahead of the data */
            p = c->p - back;
            if (p > c->end || p < d->bs.p) return -1;
            left = (u32)(c->end - p);
        } else {
            u32 at = (b->pos + 7) >> 3;
            if (at > b->end >> 3) return -1;
            p = b->p + at; left = (b->end >> 3) - at;
        }
        u32 need = 256u + 2u * (u32)(cs * cs);
        if (left < need) return -1;
        m->type = MB_PCM; m->cbp = cs ? 0x2F : 0x0F; m->cbfdc = 7; m->nz = 0xFFFF;
        memset(m->nnz, 16, sizeof m->nnz);
        for (int y = 0; y < 16; y++) memcpy(d->cur->pl[0] + (d->mby * 16 + y) * d->ls + d->mbx * 16, p + 16 * y, 16);
        for (int c = 0; c < 2 && cs; c++) for (int y = 0; y < 8; y++) memcpy(d->cur->pl[1 + c] + (d->mby * 8 + y) * d->cs + d->mbx * 8, p + 256 + 64 * c + 8 * y, 8);
        m->qp = 0; m->qpc[0] = (s8)d->cqp[0][0]; m->qpc[1] = (s8)d->cqp[1][0];
        d->last_dqp = 0;
        b->pos = (u32)((p - d->bs.p) + need) * 8;
        if (cabac) cb_start(d);
        return 0;
    }

    int cbp = -1;
    if (!inter) {
        if (it == 0) {
            m->type = MB_I4;
            if (d->cpps.t8x8) t8flag = cabac ? G(399 + (d->a && d->a->t8) + (d->b && d->b->t8)) : (int)bs_bit(b);
            if (t8flag) { m->type = MB_I8; m->t8 = 1; }
            const int step = t8flag ? 4 : 1;
            for (int k = 0; k < 16; k += step) {
                int r = zorder[k], x = r & 3, y = r >> 2;
                /* the neighbouring modes: 2 (DC) for blocks of other macroblock types; both DC if one is missing */
                const mbi_t *na = x ? m : d->a, *nb = y ? m : d->b;
                int p;
                if (!na || !nb || (d->cpps.constrained_intra && (na->type == MB_INTER || nb->type == MB_INTER))) p = 2;
                else {
                    int pa = na->type == MB_I4 || na->type == MB_I8 ? na->ipm[x ? r - 1 : r + 3] : 2;
                    int pb = nb->type == MB_I4 || nb->type == MB_I8 ? nb->ipm[y ? r - 4 : r + 12] : 2;
                    p = pa < pb ? pa : pb;
                }
                int prev = cabac ? G(68) : (int)bs_bit(b);
                if (!prev) {
                    int rem;
                    if (cabac) { rem = G(69); rem |= G(69) << 1; rem |= G(69) << 2; } else rem = (int)bs_get(b, 3);
                    p = rem < p ? rem : rem + 1;
                }
                m->ipm[r] = (s8)p;
                if (t8flag) m->ipm[r + 1] = m->ipm[r + 4] = m->ipm[r + 5] = (s8)p;
            }
        } else {
            m->type = MB_I16;
            i16mode = (it - 1) & 3;
            cbp = (it >= 13 ? 15 : 0) | ((it - 1) / 4 % 3) << 4;
            if (!d->csps.chroma_idc && cbp >> 4) return -1;
        }
        if (d->csps.chroma_idc) {
            u32 cm;
            if (cabac) {
                cm = (u32)G(64 + (d->a && d->a->cmode) + (d->b && d->b->cmode));
                if (cm && G(67)) cm = 2 + (u32)G(67);
            } else cm = bs_ue(b);
            if (cm > 3) return -1;
            m->cmode = (u8)cm;
        }
    } else {
        m->type = MB_INTER;
        load_motion(d);
        if (d->s.type == 1 && t == 0) {
            direct(d, 15);
            direct_merge(d);
            m->btype0 = 1; m->direct = 15;
            if (!d->csps.direct8) no8 = 1;
        } else {
            u8 use[2] = { 1, 1 };
            int shape = t;
            if (d->s.type == 0) { if (t == 4) { if (cabac) return -1; shape = 3; } }          /* P_8x8ref0: all references are 0 */
            else { shape = btypes[t][0]; use[0] = btypes[t][1]; use[1] = btypes[t][2]; }
            int n0 = d->s.nref[0], r;
            if (d->s.type == 0 && t == 4) d->s.nref[0] = 1;
            r = inter_syntax(d, shape, use, &no8);
            d->s.nref[0] = n0;
            if (r) return -1;
        }
        store_motion(d);
        m->flat = d->shape == 0;
    }
    if (cbp < 0) {
        cbp = read_cbp(d);
        if (cbp < 0) return -1;
        if ((cbp & 15) && d->cpps.t8x8 && inter && !no8)
            m->t8 = (u8)(cabac ? G(399 + (d->a && d->a->t8) + (d->b && d->b->t8)) : (int)bs_bit(b));
    }
    m->cbp = (u8)cbp;
    if (cbp || m->type == MB_I16) {
        int dq;
        if (cabac) {
            int c = d->last_dqp != 0, v = 0;
            while (G(60 + c)) { c = 2 + (c >> 1); if (++v > 104) return -1; }
            dq = v & 1 ? (v + 1) >> 1 : -(v >> 1);
        } else dq = bs_se(b);
        if (dq < -26 || dq > 25) return -1;
        d->last_dqp = dq;
        d->qp = (d->qp + dq + 52) % 52;
        set_qp(d);
        if (residual_luma(d) || residual_chroma(d)) { memset(d->coef, 0, 384 * sizeof(s16)); return -1; }
    } else { d->last_dqp = 0; set_qp(d); }
    if (cabac ? d->cb.over > 8 : b->pos > b->end) { memset(d->coef, 0, 384 * sizeof(s16)); return -1; }
    if (inter) { h264_inter(d); if (cbp & 15) recon_luma_residual(d); }
    else if (recon_intra(d, i16mode)) { memset(d->coef, 0, 384 * sizeof(s16)); return -1; }
    if (cbp >> 4) recon_chroma_residual(d);
    return 0;
}

static void skip_mb(h264dec *d)
{
    mbi_t *m = d->m;
    m->type = MB_INTER; m->skip = 1;
    set_qp(d);
    load_motion(d);
    if (d->s.type == 1) { direct(d, 15); direct_merge(d); m->btype0 = 1; m->direct = 15; } else p_skip(d);
    store_motion(d);
    m->flat = d->shape == 0;
    d->last_dqp = 0;
    h264_inter(d);
}

/* point at macroblock n and its neighbours in the same slice */
static void at_mb(h264dec *d, int n)
{
    const int w = d->mbw, x = n % w, y = n / w;
    d->mbn = n; d->mbx = x; d->mby = y;
    mbi_t *m = d->m = d->mbi + n;
    memset(m, 0, sizeof *m);
    const u16 sl = (u16)d->s.num;
    m->slice = sl;
    m->db_idc = (u8)d->s.db_idc; m->db_off_a = (s8)d->s.db_a; m->db_off_b = (s8)d->s.db_b;
    d->a = x && m[-1].slice == sl ? m - 1 : NULL;
    d->b = y && m[-w].slice == sl ? m - w : NULL;
    d->c = y && x < w - 1 && m[-w + 1].slice == sl ? m - w + 1 : NULL;
    d->d = y && x && m[-w - 1].slice == sl ? m - w - 1 : NULL;
}
static void mb_done(h264dec *d, int n)
{
    d->decoded++;
    if (n == d->contig) {
        d->contig++;
        if (d->threaded && d->contig % d->mbw == 0 && d->contig < d->mbs && d->contig > d->mbw) {
            /* the row above this one has all that depends on its unfiltered samples: let the filter have it */
            __atomic_store_n(&d->rows_ready, (u32)(d->contig / d->mbw - 1), __ATOMIC_RELEASE);
            codec_wake(&d->rows_ready);
        }
    }
}

int h264_slice_data(h264dec *d)
{
    int n = d->s.first_mb, prev_skip = 0;
    d->qp = d->s.qp; d->last_dqp = 0;
    if (d->cpps.cabac) {
        while (d->bs.pos & 7) if (!bs_bit(&d->bs)) return H264_E_DATA;       /* cabac_alignment_one_bit */
        cb_start(d);
        cb_contexts(d);
        for (;; n++) {
            if (n >= d->mbs || d->mbi[n].slice) return H264_E_DATA;           /* a macroblock is decoded once */
            at_mb(d, n);
            int skip = 0;
            if (d->s.type != 2) skip = G((d->s.type ? 24 : 11) + (d->a && !d->a->skip) + (d->b && !d->b->skip));
            if (skip) skip_mb(d);
            else if (macroblock(d)) { d->m->slice = 0; return H264_E_DATA; }
            if (d->cb.over > 8) { d->m->slice = 0; return H264_E_DATA; }
            mb_done(d, n);
            if (cb_terminate(&d->cb)) return 0;
        }
    }
    for (;;) {
        if (d->s.type != 2 && !prev_skip) {
            u32 run = bs_ue(&d->bs);
            if (run > (u32)(d->mbs - n)) return H264_E_DATA;
            for (u32 i = 0; i < run; i++, n++) {
                if (d->mbi[n].slice) return H264_E_DATA;
                at_mb(d, n);
                skip_mb(d);
                mb_done(d, n);
            }
            if (!more_data(&d->bs)) return d->bs.pos > d->bs.end ? H264_E_DATA : 0;
        }
        if (n >= d->mbs || d->mbi[n].slice) return H264_E_DATA;
        at_mb(d, n);
        if (macroblock(d)) { d->m->slice = 0; return H264_E_DATA; }
        mb_done(d, n);
        n++;
        if (!more_data(&d->bs)) return d->bs.pos > d->bs.end ? H264_E_DATA : 0;
    }
}
#endif
