/*
 * h264dec.c - H.264 / AVC video decoder (ITU-T H.264, ISO/IEC 14496-10),
 * written for Portals from the standard: Constrained Baseline, Main and High
 * profile, progressive, 8 bits, 4:2:0 (and High's 4:0:0). This file has the
 * NAL layer, the parameter sets and slice headers (7.3), picture order count
 * (8.2.1), reference lists and marking (8.2.4, 8.2.5), the decoded picture
 * buffer with output in picture order (C.4), concealment of missing
 * macroblocks and the public functions of codec.h. h264mb.c has the
 * macroblocks, h264dsp.c the arithmetic.
 *
 * Not decoded, with H264_E_UNSUPPORTED: field pictures and MBAFF, more than
 * 8 bits, 4:2:2/4:4:4, lossless, slice groups (FMO), SP/SI slices, data
 * partitioning. Streams are untrusted: values are range-checked here, and a
 * damaged slice only costs its macroblocks.
 *
 * With two CPUs a second thread runs the deblocking filter one macroblock
 * row behind the decoding.
 */
#include "h264int.h"
#if PORTALS_H264

#define MAX_MBS 36864                          /* level 5.2 */

/* ==== parameter sets =========================================================================== */
static const u8 zz4r[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const u8 def4[2][16] = {                 /* default scaling lists in raster order (tables 7-3, 7-4) */
    { 6, 13, 20, 28, 13, 20, 28, 32, 20, 28, 32, 37, 28, 32, 37, 42 }, { 10, 14, 20, 24, 14, 20, 24, 27, 20, 24, 27, 30, 24, 27, 30, 34 } };
static const u8 def8[2][64] = {
    { 6, 10, 13, 16, 18, 23, 25, 27, 10, 11, 16, 18, 23, 25, 27, 29, 13, 16, 18, 23, 25, 27, 29, 31, 16, 18, 23, 25, 27, 29, 31, 33,
      18, 23, 25, 27, 29, 31, 33, 36, 23, 25, 27, 29, 31, 33, 36, 38, 25, 27, 29, 31, 33, 36, 38, 40, 27, 29, 31, 33, 36, 38, 40, 42 },
    { 9, 13, 15, 17, 19, 21, 22, 24, 13, 13, 17, 19, 21, 22, 24, 25, 15, 17, 19, 21, 22, 24, 25, 27, 17, 19, 21, 22, 24, 25, 27, 28,
      19, 21, 22, 24, 25, 27, 28, 30, 21, 22, 24, 25, 27, 28, 30, 32, 22, 24, 25, 27, 28, 30, 32, 33, 24, 25, 27, 28, 30, 32, 33, 35 } };

static void zigzag8(u8 z[64])
{
    int x = 0, y = 0;
    for (int i = 0; i < 64; i++) {
        z[i] = (u8)(y * 8 + x);
        if ((x + y) & 1) { if (y == 7) x++; else if (!x) y++; else { x--; y++; } }
        else { if (x == 7) y++; else if (!y) x++; else { x++; y--; } }
    }
}
/* scaling_list(): 0 read, 1 use the default, -1 bad */
static int scaling_list(bits_t *b, u8 *out, int n, const u8 *scan)
{
    int last = 8, next = 8;
    for (int i = 0; i < n; i++) {
        if (next) {
            s32 dl = bs_se(b);
            if (dl < -128 || dl > 127) return -1;
            next = (last + dl + 256) & 255;
            if (!i && !next) return 1;
        }
        out[scan[i]] = (u8)(next ? next : last);
        last = out[scan[i]];
    }
    return 0;
}
/* the lists of an SPS or PPS; fb4/fb8: what list 0, 3 (6, 7) fall back to */
static int scaling_matrix(bits_t *b, u8 s4[6][16], u8 s8l[2][64], int n8, const u8 *fb4[2], const u8 *fb8[2])
{
    u8 z8[64];
    zigzag8(z8);
    for (int i = 0; i < 6 + n8; i++) {
        u8 *l = i < 6 ? s4[i] : s8l[i - 6];
        const u32 sz = i < 6 ? 16 : 64;
        const u8 *def = i < 6 ? def4[i >= 3] : def8[i - 6];
        const u8 *fb = i < 6 ? i % 3 ? s4[i - 1] : fb4[i / 3] : fb8[i - 6];
        if (bs_bit(b)) {
            int r = scaling_list(b, l, (int)sz, i < 6 ? zz4r : z8);
            if (r < 0) return -1;
            if (r) memcpy(l, def, sz);
        } else memcpy(l, fb, sz);
    }
    for (int i = n8; i < 2; i++) memcpy(s8l[i], fb8[i], 64);
    return 0;
}

static int max_dpb(const sps_t *s)
{
    static const struct { u8 lv; u32 mbs; } t[] = { { 9, 396 }, { 10, 396 }, { 11, 900 }, { 12, 2376 }, { 13, 2376 }, { 20, 2376 }, { 21, 4752 }, { 22, 8100 },
        { 30, 8100 }, { 31, 18000 }, { 32, 20480 }, { 40, 32768 }, { 41, 32768 }, { 42, 34816 }, { 50, 110400 }, { 51, 184320 }, { 52, 184320 }, { 62, 696320 } };
    u32 m = 696320;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (s->level <= t[i].lv) { m = t[i].mbs; break; }
    if (s->level == 11 && (s->constraints & 0x10) && (s->profile == 66 || s->profile == 77 || s->profile == 88)) m = 396;
    u32 n = m / (u32)(s->mbw * s->mbh);
    return n > 16 ? 16 : n < 1 ? 1 : (int)n;
}

static int parse_sps(h264dec *d, bits_t *b)
{
    sps_t t, *s = &t;
    memset(s, 0, sizeof *s);
    s->profile = (u8)bs_get(b, 8); s->constraints = (u8)bs_get(b, 8); s->level = (u8)bs_get(b, 8);
    u32 id = bs_ue(b);
    if (id > 31) return H264_E_DATA;
    s->chroma_idc = 1; s->matrix = 2;
    memset(s->sl4, 16, sizeof s->sl4); memset(s->sl8, 16, sizeof s->sl8);
    const int p = s->profile;
    if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 || p == 128 || p == 138) {
        u32 ci = bs_ue(b);
        if (ci > 3) return H264_E_DATA;
        if (ci > 1) return H264_E_UNSUPPORTED;
        s->chroma_idc = (u8)ci;
        u32 bl = bs_ue(b), bc = bs_ue(b);
        if (bl > 6 || bc > 6) return H264_E_DATA;
        if (bl || (bc && ci)) return H264_E_UNSUPPORTED;
        if (bs_bit(b)) return H264_E_UNSUPPORTED;                       /* qpprime_y_zero_transform_bypass: lossless */
        if ((s->scaling = (u8)bs_bit(b))) {
            const u8 *f4[2] = { def4[0], def4[1] }, *f8[2] = { def8[0], def8[1] };
            if (scaling_matrix(b, s->sl4, s->sl8, 2, f4, f8)) return H264_E_DATA;
        }
    } else if (p != 66 && p != 77 && p != 88) return H264_E_UNSUPPORTED;
    u32 v = bs_ue(b);
    if (v > 12) return H264_E_DATA;
    s->log2_frame_num = (u8)(v + 4);
    v = bs_ue(b);
    if (v > 2) return H264_E_DATA;
    s->poc_type = (u8)v;
    if (v == 0) { v = bs_ue(b); if (v > 12) return H264_E_DATA; s->log2_poc_lsb = (u8)(v + 4); }
    else if (v == 1) {
        s->delta_pic_zero = (u8)bs_bit(b);
        s->off_non_ref = bs_se(b); s->off_top_bottom = bs_se(b);
        v = bs_ue(b);
        if (v > 255) return H264_E_DATA;
        s->poc_cycle = (int)v;
        for (u32 i = 0; i < v; i++) { s32 o = bs_se(b); if (i < 255) s->off_ref[i] = CLIP3(-(1 << 24), 1 << 24, o); }
        s->off_non_ref = CLIP3(-(1 << 24), 1 << 24, s->off_non_ref); s->off_top_bottom = CLIP3(-(1 << 24), 1 << 24, s->off_top_bottom);
    }
    v = bs_ue(b);
    if (v > 16) return H264_E_DATA;
    s->num_ref_frames = (u8)v;
    s->gaps_allowed = (u8)bs_bit(b);
    u32 w = bs_ue(b), h = bs_ue(b);
    s->frame_mbs_only = (u8)bs_bit(b);
    if (w >= 1024 || h >= 1024) return H264_E_DATA;
    s->mbw = (int)w + 1; s->mbh = ((int)h + 1) * (2 - s->frame_mbs_only);
    if (!s->frame_mbs_only) s->mbaff = (u8)bs_bit(b);
    s->direct8 = (u8)bs_bit(b);
    if (bs_bit(b)) {                                                    /* cropping, in units of 2 luma samples (4 rows for interlaced streams) */
        u32 c[4];
        for (int i = 0; i < 4; i++) { c[i] = bs_ue(b); if (c[i] > 16384) return H264_E_DATA; }
        int ux = s->chroma_idc ? 2 : 1, uy = ux * (2 - s->frame_mbs_only);
        s->crop_l = (int)c[0] * ux; s->crop_r = (int)c[1] * ux; s->crop_t = (int)c[2] * uy; s->crop_b = (int)c[3] * uy;
    }
    if (s->crop_l + s->crop_r >= s->mbw * 16 || s->crop_t + s->crop_b >= s->mbh * 16) return H264_E_DATA;
    if (s->mbw * s->mbh > MAX_MBS) return H264_E_UNSUPPORTED;
    if (b->pos > b->end) return H264_E_DATA;
    int dpb = max_dpb(s);
    s->sar_w = s->sar_h = 1;
    s->dec_buffering = s->reorder = (u8)dpb;
    if (bs_bit(b)) {                                                    /* VUI */
        if (bs_bit(b)) {
            static const u8 sar[17][2] = { { 1, 1 }, { 1, 1 }, { 12, 11 }, { 10, 11 }, { 16, 11 }, { 40, 33 }, { 24, 11 }, { 20, 11 }, { 32, 11 }, { 80, 33 }, { 18, 11 },
                { 15, 11 }, { 64, 33 }, { 160, 99 }, { 4, 3 }, { 3, 2 }, { 2, 1 } };
            u32 a = bs_get(b, 8);
            if (a == 255) { s->sar_w = (int)bs_get(b, 16); s->sar_h = (int)bs_get(b, 16); if (!s->sar_w || !s->sar_h) s->sar_w = s->sar_h = 1; }
            else if (a < 17) { s->sar_w = sar[a][0]; s->sar_h = sar[a][1]; }
        }
        if (bs_bit(b)) bs_skip(b, 1);
        if (bs_bit(b)) {
            bs_skip(b, 3);
            s->full_range = (u8)bs_bit(b);
            if (bs_bit(b)) { bs_skip(b, 16); s->matrix = (u8)bs_get(b, 8); }
        }
        if (bs_bit(b)) { bs_ue(b); bs_ue(b); }
        if (bs_bit(b)) { s->num_units = bs_get(b, 32); s->time_scale = bs_get(b, 32); bs_skip(b, 1); }
        int hrd = 0;
        for (int k = 0; k < 2; k++)
            if (bs_bit(b)) {
                hrd = 1;
                u32 n = bs_ue(b);
                if (n > 31) return H264_E_DATA;
                bs_skip(b, 8);
                for (u32 i = 0; i <= n; i++) { bs_ue(b); bs_ue(b); bs_skip(b, 1); }
                bs_skip(b, 20);
            }
        if (hrd) bs_skip(b, 1);
        bs_skip(b, 1);
        if (bs_bit(b)) {
            bs_skip(b, 1);
            for (int i = 0; i < 4; i++) bs_ue(b);
            u32 re = bs_ue(b), mx = bs_ue(b);
            if (b->pos <= b->end && re <= mx && mx <= 16) { s->vui_restrict = 1; s->reorder = (u8)re; s->dec_buffering = (u8)mx; }
        }
    }
    if (!s->vui_restrict && (s->poc_type == 2 || s->profile == 66 ||
        ((s->profile == 44 || s->profile == 86 || s->profile == 100 || s->profile == 110 || s->profile == 122 || s->profile == 244) && (s->constraints & 0x10)))) s->reorder = 0;
    s->valid = 1;
    if (s->mbaff) return H264_E_UNSUPPORTED;                              /* (a stream that only may have field pictures is let in) */
    if (!d->sps[id]) d->sps[id] = codec_alloc(sizeof *s);
    if (!d->sps[id]) return H264_E_MEMORY;
    *d->sps[id] = t;
    return 0;
}

static int parse_pps(h264dec *d, bits_t *b)
{
    pps_t t, *p = &t;
    memset(p, 0, sizeof *p);
    u32 id = bs_ue(b), sid = bs_ue(b);
    if (id > 255 || sid > 31) return H264_E_DATA;
    p->sps_id = (u8)sid;
    p->cabac = (u8)bs_bit(b); p->bottom_poc = (u8)bs_bit(b);
    if (bs_ue(b)) return H264_E_UNSUPPORTED;                              /* slice groups */
    for (int l = 0; l < 2; l++) { u32 n = bs_ue(b); if (n > 31) return H264_E_DATA; p->nref[l] = (u8)(n + 1); }
    p->wpred = (u8)bs_bit(b); p->wbipred = (u8)bs_get(b, 2);
    if (p->wbipred > 2) return H264_E_DATA;
    s32 q = bs_se(b);
    if (q < -26 || q > 25) return H264_E_DATA;
    p->qp = q + 26;
    bs_se(b);
    s32 c = bs_se(b);
    if (c < -12 || c > 12) return H264_E_DATA;
    p->cqp[0] = p->cqp[1] = c;
    p->deblock_ctl = (u8)bs_bit(b); p->constrained_intra = (u8)bs_bit(b); p->redundant = (u8)bs_bit(b);
    if (b->pos > b->end) return H264_E_DATA;
    const sps_t *s = d->sps[sid];
    if (s) { memcpy(p->sl4, s->sl4, sizeof p->sl4); memcpy(p->sl8, s->sl8, sizeof p->sl8); }
    else { memset(p->sl4, 16, sizeof p->sl4); memset(p->sl8, 16, sizeof p->sl8); }
    u32 z = (u32)__builtin_ctz(b->p[(b->end >> 3) - 1] | 256);              /* more_rbsp_data() */
    if (b->pos < b->end - z - 1) {
        p->t8x8 = (u8)bs_bit(b);
        if ((p->scaling = (u8)bs_bit(b))) {
            const int own = s && s->scaling;
            const u8 *f4[2] = { own ? s->sl4[0] : def4[0], own ? s->sl4[3] : def4[1] }, *f8[2] = { own ? s->sl8[0] : def8[0], own ? s->sl8[1] : def8[1] };
            if (scaling_matrix(b, p->sl4, p->sl8, p->t8x8 ? 2 : 0, f4, f8)) return H264_E_DATA;
        }
        c = bs_se(b);
        if (c < -12 || c > 12) return H264_E_DATA;
        p->cqp[1] = c;
    }
    p->valid = 1;
    if (!d->pps[id]) d->pps[id] = codec_alloc(sizeof *p);
    if (!d->pps[id]) return H264_E_MEMORY;
    *d->pps[id] = t;
    return 0;
}

/* the dequantisation tables and chroma QPs of a PPS */
static void use_pps(h264dec *d, const pps_t *p, const sps_t *sp)
{
    pps_t t = *p;
    if (!t.scaling) { memcpy(t.sl4, sp->sl4, sizeof t.sl4); memcpy(t.sl8, sp->sl8, sizeof t.sl8); }     /* the SPS may have come after the PPS */
    if (d->dq_valid && !memcmp(&t, &d->cpps, sizeof t)) return;
    static const u8 n4[6][3] = { { 10, 16, 13 }, { 11, 18, 14 }, { 13, 20, 16 }, { 14, 23, 18 }, { 16, 25, 20 }, { 18, 29, 23 } };
    static const u8 n8[6][6] = { { 20, 18, 32, 19, 25, 24 }, { 22, 19, 35, 21, 28, 26 }, { 26, 23, 42, 24, 33, 31 }, { 28, 25, 45, 26, 35, 33 }, { 32, 28, 51, 30, 40, 38 }, { 36, 32, 58, 34, 46, 43 } };
    static const u8 cq[52] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 29, 30, 31, 32, 32, 33, 34, 34, 35, 35,
                               36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39 };
    if (!d->dq_valid || memcmp(t.sl4, d->cpps.sl4, sizeof t.sl4) || memcmp(t.sl8, d->cpps.sl8, sizeof t.sl8)) {
        for (int q = 0; q < 52; q++) {
            for (int i = 0; i < 16; i++) {
                int x = i & 3, y = i >> 2, k = !(x & 1) && !(y & 1) ? 0 : (x & y & 1) ? 1 : 2;
                for (int l = 0; l < 6; l++) d->dq4[l][q][i] = (u32)t.sl4[l][i] * n4[q % 6][k] << (q / 6);
            }
            for (int i = 0; i < 64; i++) {
                int x = i & 7, y = i >> 3, k = !(x & 3) && !(y & 3) ? 0 : (x & y & 1) ? 1 : (x & 3) == 2 && (y & 3) == 2 ? 2 :
                    (!(x & 3) && (y & 1)) || ((x & 1) && !(y & 3)) ? 3 : !(x & 1) && !(y & 1) ? 4 : 5;
                for (int l = 0; l < 2; l++) d->dq8[l][q][i] = (u32)t.sl8[l][i] * n8[q % 6][k] << (q / 6);
            }
        }
    }
    for (int c = 0; c < 2; c++) for (int q = 0; q < 52; q++) d->cqp[c][q] = cq[CLIP3(0, 51, q + t.cqp[c])];
    d->cpps = t;
    d->dq_valid = 1;
}

/* ==== frames =================================================================================== */
static void free_frames(h264dec *d)
{
    for (int i = 0; i < H264_MAXFRAMES; i++) if (d->frames[i].mem) codec_free(d->frames[i].mem);
    memset(d->frames, 0, sizeof d->frames);
    if (d->mbi) codec_free(d->mbi);
    d->mbi = NULL;
    d->cur = NULL;
}
/* a free frame with its memory; its samples are undefined but initialised */
static frame_t *new_frame(h264dec *d)
{
    frame_t *f = NULL;
    for (int i = 0; i < H264_MAXFRAMES; i++) {
        frame_t *t = &d->frames[i];
        if (t->ref || t->wait || t->cur) continue;
        if (!f || (!f->mem && t->mem)) f = t;                             /* one that has memory already, if there is one */
    }
    if (!f) return NULL;                                                  /* cannot happen: 16 + 16 + 1 < H264_MAXFRAMES */
    const size_t y = (size_t)d->ls * (size_t)d->mbh * 16, c = y / 4, b4 = (size_t)d->mbs * 16, b8 = (size_t)d->mbs * 4;
    if (!f->mem) {
        u8 *m = codec_alloc(y + 2 * c + b4 * 8 + b8 * 8 + b8 * 2 + 256);
        if (!m) return NULL;
        f->mem = m;
        m += -(uintptr_t)m & 63;
        f->pl[0] = m; f->pl[1] = m + y; f->pl[2] = m + y + c; m += y + 2 * c;
        memset(f->pl[0], 128, y + 2 * c);
        f->mv[0] = (s16 (*)[2])(void *)m; f->mv[1] = f->mv[0] + b4; m += b4 * 8;
        f->rid[0] = (s32 *)(void *)m; f->rid[1] = f->rid[0] + b8; m += b8 * 8;
        f->ri[0] = (s8 *)m; f->ri[1] = f->ri[0] + b8;
        memset(f->rid[0], -1, b8 * 8); memset(f->ri[0], -1, b8 * 2);
    }
    f->id = d->next_id = (d->next_id + 1) & 0x7FFFFFFF;
    f->ref = f->wait = f->cur = f->nonexist = 0;
    f->poc = f->top = f->bot = f->frame_num = f->wrap = f->lt = 0;
    f->pts = 0;
    return f;
}
static size_t frame_bytes(const h264dec *d) { return (size_t)d->ls * (size_t)d->mbh * 16 * 3 / 2; }
static frame_t *latest_ref(h264dec *d)                                    /* for concealment */
{
    frame_t *f = NULL;
    for (int i = 0; i < H264_MAXFRAMES; i++) {
        frame_t *t = &d->frames[i];
        if (t->mem && t->ref && !t->cur && (!f || t->epoch > f->epoch || (t->epoch == f->epoch && t->poc > f->poc))) f = t;
    }
    return f;
}

static int activate(h264dec *d, const sps_t *s)
{
    if (d->mbi && !memcmp(s, &d->csps, sizeof *s)) return 0;
    int same = d->mbi && s->mbw == d->mbw && s->mbh == d->mbh;
    d->csps = *s;
    d->dq_valid = 0;
    d->dpb = s->dec_buffering > s->num_ref_frames ? s->dec_buffering : s->num_ref_frames;
    if (d->dpb < 1) d->dpb = 1;
    d->reorder = s->reorder;
    if (same) return 0;
    free_frames(d);                                                       /* (h264_nal lets the pictures out first) */
    d->mbw = s->mbw; d->mbh = s->mbh; d->mbs = d->mbw * d->mbh;
    d->ls = d->mbw * 16; d->cs = d->mbw * 8; d->b4s = d->mbw * 4; d->b8s = d->mbw * 2;
    d->mbi = codec_alloc(sizeof(mbi_t) * (size_t)d->mbs);
    return d->mbi ? 0 : H264_E_MEMORY;
}

/* ==== output =================================================================================== */
/* the next picture to show, or NULL. all: do not hold any back for reordering */
static frame_t *next_out(h264dec *d, int all)
{
    frame_t *f = NULL;
    int n = 0;
    for (int i = 0; i < H264_MAXFRAMES; i++) {
        frame_t *t = &d->frames[i];
        if (!t->wait || t->cur) continue;
        n++;
        if (!f || t->epoch < f->epoch || (t->epoch == f->epoch && t->poc < f->poc)) f = t;
    }
    return f && (all || f->epoch != d->epoch || n > d->reorder) ? f : NULL;
}
static int pending(const h264dec *d)
{
    int n = 0;
    for (int i = 0; i < H264_MAXFRAMES; i++) n += d->frames[i].wait && !d->frames[i].cur;
    return n;
}

/* ==== the deblocking thread ==================================================================== */
static void *filter_thread(void *arg)
{
    h264dec *d = arg;
    u32 seen = 0;
    for (;;) {
        codec_wait(&d->kick, seen);
        u32 k = __atomic_load_n(&d->kick, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&d->quit, __ATOMIC_ACQUIRE)) return NULL;
        if (k == seen) continue;
        seen = k;                                                         /* a picture has begun */
        const u32 rows = (u32)d->mbh;
        for (u32 y = 0; y < rows; y++) {
            u32 r;
            while ((r = __atomic_load_n(&d->rows_ready, __ATOMIC_ACQUIRE)) <= y) codec_wait(&d->rows_ready, r);
            h264_deblock_row(d, (int)y);
        }
        __atomic_store_n(&d->rows_done, rows, __ATOMIC_RELEASE);
        codec_wake(&d->rows_done);
    }
}

/* ==== reference pictures ======================================================================= */
static void unref_all(h264dec *d) { for (int i = 0; i < H264_MAXFRAMES; i++) if (!d->frames[i].cur) d->frames[i].ref = 0; }

static void sliding_window(h264dec *d)
{
    for (;;) {
        int n = 0;
        frame_t *o = NULL;
        for (int i = 0; i < H264_MAXFRAMES; i++) {
            frame_t *t = &d->frames[i];
            if (!t->ref || t->cur) continue;
            n++;
            if (t->ref == 1 && (!o || t->wrap < o->wrap)) o = t;
        }
        int mx = d->csps.num_ref_frames ? d->csps.num_ref_frames : 1;
        if (n < mx) return;
        if (!o) { for (int i = 0; i < H264_MAXFRAMES; i++) if (d->frames[i].ref && !d->frames[i].cur) { o = &d->frames[i]; break; } if (!o) return; }
        o->ref = 0;
    }
}
static void frame_num_wrap(h264dec *d, int fn)
{
    const int mx = 1 << d->csps.log2_frame_num;
    for (int i = 0; i < H264_MAXFRAMES; i++) {
        frame_t *t = &d->frames[i];
        if (t->ref == 1 && !t->cur) t->wrap = t->frame_num > fn ? t->frame_num - mx : t->frame_num;
    }
}

/* memory_management_control_operations and the sliding window for the picture just decoded (8.2.5) */
static void mark_refs(h264dec *d)
{
    frame_t *c = d->cur;
    d->prev_mmco5 = 0;
    if (!d->cur_ref) return;
    if (d->cur_idr) {
        unref_all(d);
        c->ref = d->idr_lt ? 2 : 1; c->lt = 0;
        d->max_lt = d->idr_lt ? 0 : -1;
        return;
    }
    frame_num_wrap(d, d->cur_frame_num);
    c->ref = 1;
    if (!d->ref_adaptive) { sliding_window(d); return; }
    for (int k = 0; k < d->nmmco; k++) {
        const u32 a = d->mmco[k].a, b = d->mmco[k].b;
        const s64 pn = (s64)d->cur_frame_num - ((s64)a + 1);
        switch (d->mmco[k].op) {
        case 1:
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 1 && !t->cur && t->wrap == pn) t->ref = 0; }
            break;
        case 2:
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 2 && !t->cur && (u32)t->lt == a) t->ref = 0; }
            break;
        case 3: {
            if (b > 15) break;
            frame_t *f = NULL;
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 1 && !t->cur && t->wrap == pn) f = t; }
            if (!f) break;
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 2 && !t->cur && (u32)t->lt == b) t->ref = 0; }
            f->ref = 2; f->lt = (int)b;
            break;
        }
        case 4:
            d->max_lt = (int)(a > 16 ? 16 : a) - 1;
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 2 && !t->cur && t->lt > d->max_lt) t->ref = 0; }
            break;
        case 5:
            unref_all(d);
            d->max_lt = -1; d->prev_mmco5 = 1;
            break;
        case 6:
            if (a > 15) break;
            for (int i = 0; i < H264_MAXFRAMES; i++) { frame_t *t = &d->frames[i]; if (t->ref == 2 && !t->cur && (u32)t->lt == a) t->ref = 0; }
            c->ref = 2; c->lt = (int)a;
            break;
        }
    }
    /* a stream that keeps too many: make room, as the sliding window would */
    int n = 0, mx = d->csps.num_ref_frames ? d->csps.num_ref_frames : 1;
    for (int i = 0; i < H264_MAXFRAMES; i++) n += d->frames[i].ref && !d->frames[i].cur;
    if (n >= mx) sliding_window(d);
    if (d->prev_mmco5) {                                                  /* as if it were an IDR picture from here on */
        int m = c->top < c->bot ? c->top : c->bot;
        c->top -= m; c->bot -= m; c->poc = 0;
        c->frame_num = 0;
        c->epoch = ++d->epoch;
    }
}

/* ==== pictures ================================================================================= */
static void conceal(h264dec *d)
{
    /* macroblocks no slice has given: from the latest reference picture, or grey */
    const frame_t *r = latest_ref(d);
    frame_t *f = d->cur;
    for (int n = 0; n < d->mbs; n++) {
        if (d->mbi[n].slice) continue;
        memset(&d->mbi[n], 0, sizeof(mbi_t));                              /* slice 0: not filtered */
        int x = n % d->mbw, y = n / d->mbw;
        for (int c = 0; c < 3; c++) {
            int st = c ? d->cs : d->ls, sz = c ? 8 : 16, o = y * sz * st + x * sz;
            for (int i = 0; i < sz; i++) { if (r) memcpy(f->pl[c] + o + i * st, r->pl[c] + o + i * st, (size_t)sz); else memset(f->pl[c] + o + i * st, 128, (size_t)sz); }
        }
        for (int l = 0; l < 2; l++) {
            for (int i = 0; i < 4; i++) memset(f->mv[l][(y * 4 + i) * d->b4s + x * 4], 0, 16);
            for (int i = 0; i < 2; i++) { memset(f->ri[l] + (y * 2 + i) * d->b8s + x * 2, -1, 2); memset(f->rid[l] + (y * 2 + i) * d->b8s + x * 2, -1, 8); }
        }
    }
}
static void end_picture(h264dec *d)
{
    frame_t *c = d->cur;
    if (!c) return;
    if (d->decoded < d->mbs) { conceal(d); d->error = H264_E_DATA; }
    if (d->threaded) {
        __atomic_store_n(&d->rows_ready, (u32)d->mbh, __ATOMIC_RELEASE);
        codec_wake(&d->rows_ready);
        u32 r;
        while ((r = __atomic_load_n(&d->rows_done, __ATOMIC_ACQUIRE)) < (u32)d->mbh) codec_wait(&d->rows_done, r);
    } else for (int y = 0; y < d->mbh; y++) h264_deblock_row(d, y);
    mark_refs(d);
    c->cur = 0; c->wait = 1;
    d->cur = NULL;
    /* what 8.2.1 and 7.4.3 want to know of the previous picture */
    d->prev_frame_num = d->prev_mmco5 ? 0 : d->cur_frame_num;
    if (d->cur_ref) {
        d->prev_ref_frame_num = d->prev_frame_num;
        if (d->prev_mmco5) { d->prev_poc_msb = 0; d->prev_poc_lsb = c->top; }
    }
    if (d->prev_mmco5) d->prev_frame_num_offset = 0;
}

/* a frame that the stream says was there (frame_num gap, 8.2.5.2) or that got lost: a copy of the latest reference */
static int missing_frame(h264dec *d, int fn)
{
    const frame_t *r = latest_ref(d);
    frame_t *f = new_frame(d);
    if (!f) return H264_E_MEMORY;
    if (r) memcpy(f->pl[0], r->pl[0], frame_bytes(d)); else memset(f->pl[0], 128, frame_bytes(d));
    memset(f->ri[0], -1, (size_t)d->mbs * 8); memset(f->rid[0], -1, (size_t)d->mbs * 32); memset(f->mv[0], 0, (size_t)d->mbs * 128);
    f->cur = 1;
    frame_num_wrap(d, fn);
    sliding_window(d);
    f->cur = 0;
    f->frame_num = fn; f->wrap = fn; f->ref = 1; f->nonexist = 1;
    f->epoch = d->epoch; f->poc = f->top = f->bot = r ? r->poc : 0;
    return 0;
}

static void picture_order(h264dec *d, frame_t *f)
{
    const sps_t *s = &d->csps;
    s64 top, bot;
    if (s->poc_type == 0) {
        const int mx = 1 << s->log2_poc_lsb;
        if (d->cur_idr) d->prev_poc_msb = d->prev_poc_lsb = 0;
        int lsb = d->cur_poc_lsb, msb = d->prev_poc_msb;
        if (lsb < d->prev_poc_lsb && d->prev_poc_lsb - lsb >= mx / 2) msb = (int)((u32)msb + (u32)mx);
        else if (lsb > d->prev_poc_lsb && lsb - d->prev_poc_lsb > mx / 2) msb = (int)((u32)msb - (u32)mx);
        top = (s64)msb + lsb; bot = top + d->cur_delta_bottom;
        if (d->cur_ref) { d->prev_poc_msb = msb; d->prev_poc_lsb = lsb; }
    } else {
        const int mx = 1 << s->log2_frame_num, fn = d->cur_frame_num;
        int off = d->cur_idr ? 0 : d->prev_frame_num > fn ? (int)((u32)d->prev_frame_num_offset + (u32)mx) : d->prev_frame_num_offset;
        d->prev_frame_num_offset = off;
        if (s->poc_type == 2) top = bot = d->cur_idr ? 0 : 2 * ((s64)off + fn) - !d->cur_ref;
        else {
            s64 abs = s->poc_cycle ? (s64)off + fn : 0, exp = 0, cyc = 0;
            if (!d->cur_ref && abs > 0) abs--;
            for (int i = 0; i < s->poc_cycle && i < 255; i++) cyc += s->off_ref[i];
            if (abs > 0) {
                s64 n = (abs - 1) / s->poc_cycle, r = (abs - 1) % s->poc_cycle;
                exp = n * cyc;
                for (s64 i = 0; i <= r && i < 255; i++) exp += s->off_ref[i];
            }
            if (!d->cur_ref) exp += s->off_non_ref;
            top = exp + d->cur_dpoc[0];
            bot = top + s->off_top_bottom + d->cur_dpoc[1];
        }
    }
    f->top = (int)top; f->bot = (int)bot;
    f->poc = f->top < f->bot ? f->top : f->bot;
}

/* ==== reference lists ========================================================================== */
static void sort_refs(frame_t **v, int n, int key, int dir)              /* key 0 PicNum, 1 POC, 2 LongTermFrameIdx */
{
#define KEY(f) (key == 0 ? (f)->wrap : key == 1 ? (f)->poc : (f)->lt)
    for (int i = 1; i < n; i++) {
        frame_t *t = v[i];
        int j = i;
        for (; j > 0 && (dir > 0 ? KEY(v[j - 1]) > KEY(t) : KEY(v[j - 1]) < KEY(t)); j--) v[j] = v[j - 1];
        v[j] = t;
    }
#undef KEY
}
static int ref_lists(h264dec *d, bits_t *b)
{
    slice_t *s = &d->s;
    frame_t *sh[H264_MAXFRAMES], *lg[H264_MAXFRAMES], *ls[2][H264_MAXFRAMES];
    int ns = 0, nl = 0, n[2] = { 0, 0 };
    memset(s->ref, 0, sizeof s->ref);
    if (s->type == 2) return 0;
    frame_num_wrap(d, d->cur_frame_num);
    for (int i = 0; i < H264_MAXFRAMES; i++) {
        frame_t *t = &d->frames[i];
        if (t->cur || !t->ref) continue;
        if (t->ref == 1) sh[ns++] = t; else lg[nl++] = t;
    }
    sort_refs(lg, nl, 2, 1);
    if (s->type == 0) {
        sort_refs(sh, ns, 0, -1);
        for (int i = 0; i < ns; i++) ls[0][n[0]++] = sh[i];
    } else {
        const int poc = d->cur->poc;
        for (int l = 0; l < 2; l++) {
            sort_refs(sh, ns, 1, l ? 1 : -1);                             /* first those before (L0) / after (L1) this picture, nearest first */
            for (int i = 0; i < ns; i++) if (l ? sh[i]->poc > poc : sh[i]->poc <= poc) ls[l][n[l]++] = sh[i];
            sort_refs(sh, ns, 1, l ? -1 : 1);
            for (int i = 0; i < ns; i++) if (l ? sh[i]->poc <= poc : sh[i]->poc > poc) ls[l][n[l]++] = sh[i];
        }
    }
    for (int l = 0; l < 2; l++) for (int i = 0; i < nl && (l == 0 || s->type == 1); i++) ls[l][n[l]++] = lg[i];
    if (s->type == 1 && n[1] > 1 && n[0] == n[1] && !memcmp(ls[0], ls[1], sizeof(frame_t *) * (size_t)n[1])) { frame_t *t = ls[1][0]; ls[1][0] = ls[1][1]; ls[1][1] = t; }
    const int mx = 1 << d->csps.log2_frame_num;
    for (int l = 0; l < (s->type == 1 ? 2 : 1); l++) {
        const int nr = s->nref[l];
        for (int i = 0; i < nr; i++) s->ref[l][i] = i < n[l] ? ls[l][i] : NULL;
        if (bs_bit(b)) {                                                  /* ref_pic_list_modification */
            int pred = d->cur_frame_num, at = 0;
            for (int k = 0; ; k++) {
                u32 op = bs_ue(b);
                if (op == 3) break;
                if (op > 3 || k >= 66) return H264_E_DATA;
                u32 v = bs_ue(b);
                frame_t *f = NULL;
                if (op < 2) {
                    if (v >= (u32)mx) return H264_E_DATA;
                    int ad = (int)v + 1;
                    if (op == 0) { pred -= ad; if (pred < 0) pred += mx; } else { pred += ad; if (pred >= mx) pred -= mx; }
                    int pn = pred > d->cur_frame_num ? pred - mx : pred;
                    for (int i = 0; i < ns; i++) if (sh[i]->wrap == pn) f = sh[i];
                } else for (int i = 0; i < nl; i++) if ((u32)lg[i]->lt == v) f = lg[i];
                if (!f) { d->error = H264_E_DATA; continue; }             /* a reference that got lost */
                if (at >= nr) return H264_E_DATA;
                frame_t *carry = f;                                       /* insert at 'at', close the gap where it was */
                for (int i = at; i < nr && carry; i++) { frame_t *t = s->ref[l][i]; s->ref[l][i] = carry; carry = t == f ? NULL : t; }
                at++;
            }
        }
        frame_t *any = NULL;
        for (int i = 0; i < nr; i++) if (s->ref[l][i]) { any = s->ref[l][i]; break; }
        if (!any) any = latest_ref(d);
        if (!any) { if (missing_frame(d, (d->cur_frame_num + mx - 1) % mx)) return H264_E_MEMORY; any = latest_ref(d); if (!any) return H264_E_DATA; }
        for (int i = 0; i < nr; i++) if (!s->ref[l][i]) s->ref[l][i] = any;
    }
    return 0;
}

static int weight_table(h264dec *d, bits_t *b)
{
    slice_t *s = &d->s;
    const int mono = d->csps.chroma_idc == 0;
    u32 l0 = bs_ue(b), l1 = mono ? 0 : bs_ue(b);
    if (l0 > 7 || l1 > 7) return H264_E_DATA;
    s->ldw[0] = (int)l0; s->ldw[1] = (int)l1;
    for (int l = 0; l < (s->type == 1 ? 2 : 1); l++)
        for (int i = 0; i < s->nref[l]; i++) {
            wp_t *w = &s->wp[l][i];
            w->w[0] = (s16)(1 << l0); w->w[1] = w->w[2] = (s16)(1 << l1);
            w->o[0] = w->o[1] = w->o[2] = 0;
            for (int c = 0; c < (mono ? 1 : 3); c++) {
                if (c == 2) break;                                       /* read with Cb */
                if (!bs_bit(b)) continue;
                for (int k = c; k <= (c ? 2 : 0); k++) {
                    s32 a = bs_se(b), o = bs_se(b);
                    if (a < -128 || a > 127 || o < -128 || o > 127) return H264_E_DATA;
                    w->w[k] = (s16)a; w->o[k] = (s16)o;
                }
            }
        }
    return 0;
}
static void distances(h264dec *d)                                         /* temporal direct scaling and implicit weights */
{
    slice_t *s = &d->s;
    const int cur = d->cur->poc;
    for (int i = 0; i < s->nref[0]; i++) s->colmap_id[i] = s->ref[0][i]->id;
    for (int j = 0; j < s->nref[1]; j++)
        for (int i = 0; i < s->nref[0]; i++) {
            const frame_t *a = s->ref[0][i], *c = s->ref[1][j];
            s64 dd = (s64)c->poc - a->poc, tt = (s64)cur - a->poc;
            int td = (int)CLIP3(-128, 127, dd), tb = (int)CLIP3(-128, 127, tt), dsf = -9999;
            if (td && a->ref != 2) {
                int tx = (16384 + iabs(td / 2)) / td;
                dsf = CLIP3(-1024, 1023, (tb * tx + 32) >> 6);
            }
            if (!j) s->dsf[i] = dsf;
            s->implicit[i][j] = (s16)(dsf == -9999 || c->ref == 2 || (dsf >> 2) < -64 || (dsf >> 2) > 128 ? 32 : dsf >> 2);
        }
}

/* ==== slices =================================================================================== */
static int slice(h264dec *d, bits_t *b, int type, int nri, s64 pts)
{
    u32 first = bs_ue(b), st = bs_ue(b), pid = bs_ue(b);
    if (st > 9 || pid > 255 || !d->pps[pid]) return H264_E_DATA;
    st %= 5;
    if (st > 2) return H264_E_UNSUPPORTED;                                 /* SP, SI */
    const pps_t *p = d->pps[pid];
    const sps_t *s = d->sps[p->sps_id];
    if (!s) return H264_E_DATA;
    const int idr = type == 5;
    if (idr && st != 2) return H264_E_DATA;
    if (idr && !nri) return H264_E_DATA;
    int fn = (int)bs_get(b, s->log2_frame_num);
    if (!s->frame_mbs_only && bs_bit(b)) return H264_E_UNSUPPORTED;          /* a field picture */
    u32 idr_id = idr ? bs_ue(b) : 0;
    int lsb = 0, db = 0, dp[2] = { 0, 0 };
    if (s->poc_type == 0) { lsb = (int)bs_get(b, s->log2_poc_lsb); if (p->bottom_poc) db = bs_se(b); }
    else if (s->poc_type == 1 && !s->delta_pic_zero) { dp[0] = bs_se(b); if (p->bottom_poc) dp[1] = bs_se(b); }
    if (p->redundant && bs_ue(b)) return 0;                                  /* a redundant coded picture: not needed */
    if (idr_id > 65535) return H264_E_DATA;
    /* does a new picture begin here (7.4.1.2.4)? */
    if (d->cur && (fn != d->cur_frame_num || (int)pid != d->cur_pps || idr != d->cur_idr || !nri != !d->cur_ref || (idr && (int)idr_id != d->cur_idr_pic_id) ||
                   lsb != d->cur_poc_lsb || db != d->cur_delta_bottom || dp[0] != d->cur_dpoc[0] || dp[1] != d->cur_dpoc[1])) {
        /* (a different PPS alone does not start a new picture: it may change between the slices of one) */
        if (fn != d->cur_frame_num || idr != d->cur_idr || !nri != !d->cur_ref || (idr && (int)idr_id != d->cur_idr_pic_id) || lsb != d->cur_poc_lsb ||
            db != d->cur_delta_bottom || dp[0] != d->cur_dpoc[0] || dp[1] != d->cur_dpoc[1] || p->sps_id != d->ap->sps_id) end_picture(d);
    }
    if (d->cur && first < (u32)d->mbs && d->mbi[first].slice && s == d->as) end_picture(d);   /* its macroblock is there already: a picture that looks the same */
    int r;
    if (!d->cur) {
        if (idr || !d->mbi || s != d->as) {
            if (d->mbi && memcmp(s, &d->csps, sizeof *s) && pending(d) && (s->mbw != d->mbw || s->mbh != d->mbh)) return 1;   /* let the pictures of the old size out first */
            if (!idr && d->mbi && memcmp(s, &d->csps, sizeof *s)) unref_all(d);
            if ((r = activate(d, s))) return r;
            d->flushing = 0;
            d->as = s;
        }
        d->error = 0;
        const int mx = 1 << s->log2_frame_num;
        if (idr) { d->epoch++; unref_all(d); d->prev_ref_frame_num = 0; }
        else if (fn != d->prev_ref_frame_num && fn != (d->prev_ref_frame_num + 1) % mx) {
            if (!s->gaps_allowed) d->error = H264_E_DATA;
            int gap = (fn - d->prev_ref_frame_num - 1 + 2 * mx) % mx, keep = s->num_ref_frames ? s->num_ref_frames : 1;
            if (latest_ref(d))
                for (int k = gap > keep ? gap - keep : 0; k < gap; k++) if ((r = missing_frame(d, (d->prev_ref_frame_num + 1 + k) % mx))) return r;
            if (gap && s->poc_type) {                                        /* the offset moves on with the frames that are missing */
                int last = (fn + mx - 1) % mx;
                if (last < d->prev_frame_num) d->prev_frame_num_offset = (int)((u32)d->prev_frame_num_offset + (u32)mx);
                d->prev_frame_num = last;
            }
        }
        frame_t *f = new_frame(d);
        if (!f) return H264_E_MEMORY;
        d->cur_frame_num = fn; d->cur_ref = nri != 0; d->cur_idr = idr; d->cur_idr_pic_id = (int)idr_id;
        d->cur_poc_lsb = lsb; d->cur_delta_bottom = db; d->cur_dpoc[0] = dp[0]; d->cur_dpoc[1] = dp[1];
        f->cur = 1; f->frame_num = f->wrap = fn; f->pts = pts; f->epoch = d->epoch;
        d->cur = f;
        picture_order(d, f);
        for (int n = 0; n < d->mbs; n++) d->mbi[n].slice = 0;
        d->nslices = d->decoded = d->contig = 0;
        d->nmmco = 0; d->ref_adaptive = 0; d->idr_lt = 0;
        if (d->threaded) {
            d->rows_ready = d->rows_done = 0;
            __atomic_add_fetch(&d->kick, 1, __ATOMIC_RELEASE);
            codec_wake(&d->kick);
        }
    } else if (s != d->as) return H264_E_DATA;
    d->ap = p; d->cur_pps = (int)pid;
    use_pps(d, p, s);
    slice_t *sl = &d->s;
    memset(sl, 0, sizeof *sl);
    sl->type = (int)st; sl->first_mb = (int)first;
    if (first >= (u32)d->mbs) return H264_E_DATA;
    if (sl->type == 1) sl->spatial_direct = (int)bs_bit(b);
    if (sl->type != 2) {
        sl->nref[0] = p->nref[0]; sl->nref[1] = sl->type == 1 ? p->nref[1] : 0;
        if (bs_bit(b)) for (int l = 0; l < (sl->type == 1 ? 2 : 1); l++) { u32 n = bs_ue(b); if (n > 31) return H264_E_DATA; sl->nref[l] = (int)n + 1; }
        if (sl->nref[0] > 16 || sl->nref[1] > 16) return H264_E_DATA;         /* frames: at most 16 */
    }
    if ((r = ref_lists(d, b))) return r;
    if (sl->type == 1) distances(d);
    sl->weighted = sl->type == 0 ? p->wpred : sl->type == 1 ? p->wbipred : 0;
    if (sl->weighted == 1 && (r = weight_table(d, b))) return r;
    if (nri) {                                                               /* dec_ref_pic_marking */
        d->nmmco = 0;
        if (idr) { d->no_prior = (int)bs_bit(b); d->idr_lt = (int)bs_bit(b); }
        else if ((d->ref_adaptive = (int)bs_bit(b))) {
            for (;;) {
                u32 op = bs_ue(b), a = 0, c = 0;
                if (!op) break;
                if (op > 6 || d->nmmco >= 66) { d->ref_adaptive = d->nmmco = 0; return H264_E_DATA; }
                if (op == 1 || op == 2 || op == 3 || op == 4 || op == 6) a = bs_ue(b);
                if (op == 3) c = bs_ue(b);
                d->mmco[d->nmmco].op = (u8)op; d->mmco[d->nmmco].a = a; d->mmco[d->nmmco++].b = c;
            }
        }
    }
    if (p->cabac && sl->type != 2) { u32 i = bs_ue(b); if (i > 2) return H264_E_DATA; sl->cabac_idc = (int)i; }
    s32 q = bs_se(b);
    if (q < -87 || q > 87 || p->qp + q < 0 || p->qp + q > 51) return H264_E_DATA;
    sl->qp = p->qp + q;
    if (p->deblock_ctl) {
        u32 i = bs_ue(b);
        if (i > 2) return H264_E_DATA;
        sl->db_idc = (int)i;
        if (i != 1) {
            s32 a = bs_se(b), c = bs_se(b);
            if (a < -6 || a > 6 || c < -6 || c > 6) return H264_E_DATA;
            sl->db_a = a * 2; sl->db_b = c * 2;
        }
    }
    if (b->pos >= b->end) return H264_E_DATA;
    if (d->nslices >= 65534) return H264_E_DATA;
    sl->num = ++d->nslices;
    d->bs = *b;
    if ((r = h264_slice_data(d))) d->error = r;
    return r;
}

/* ==== NAL units ================================================================================ */
/* returns 1 if pictures have to be fetched with h264_output before this NAL can be decoded */
static int nal_unit(h264dec *d, const u8 *nal, u32 n, s64 pts)
{
    while (n && !nal[n - 1]) n--;                                            /* trailing_zero_8bits, cabac_zero_words */
    if (n < 2 || (nal[0] & 0x80)) return n < 2 ? 0 : H264_E_DATA;
    const int type = nal[0] & 31, nri = nal[0] >> 5 & 3;
    if (type != 1 && type != 5 && type != 7 && type != 8 && type != 9 && !(type >= 2 && type <= 4)) return 0;
    if (type >= 2 && type <= 4) return H264_E_UNSUPPORTED;                     /* data partitioning (Extended profile) */
    if (type == 9) { end_picture(d); return 0; }                               /* access unit delimiter */
    if (d->rbsp_cap < n + 16) {
        if (d->rbsp) codec_free(d->rbsp);
        d->rbsp_cap = 0;
        if (!(d->rbsp = codec_alloc(n + n / 2 + 1024))) return H264_E_MEMORY;
        d->rbsp_cap = n + n / 2 + 1024;
    }
    u32 k = 0, z = 0;
    for (u32 i = 1; i < n; i++) {                                              /* drop the emulation prevention bytes */
        if (z >= 2 && nal[i] == 3) { z = 0; continue; }
        z = nal[i] ? 0 : z + 1;
        d->rbsp[k++] = nal[i];
    }
    while (k && !d->rbsp[k - 1]) k--;
    memset(d->rbsp + k, 0, 16);
    if (!k) return 0;
    bits_t b = { d->rbsp, 0, k * 8 };
    if (type == 7 || type == 8) end_picture(d);
    if (type == 7) {
        int r = parse_sps(d, &b);
        for (int i = 0; i < 32 && d->mbi; i++)                                 /* a new picture size: let the old pictures out */
            if (d->sps[i] && d->sps[i] == d->as && (d->as->mbw != d->mbw || d->as->mbh != d->mbh)) d->flushing = 1;
        return r;
    }
    if (type == 8) return parse_pps(d, &b);
    return slice(d, &b, type, nri, pts);
}

/* ==== the interface (codec.h) ================================================================== */
h264dec_t *h264_new(int threads)
{
    h264dec *d = codec_alloc(sizeof *d);
    if (!d) return NULL;
    h264_mb_init();
    u8 *t = codec_alloc(384 * sizeof(s16) + 6 * 256 + 32);
    if (!t) { codec_free(d); return NULL; }
    d->coef_mem = t;
    d->coef = (s16 *)(void *)(t + (-(uintptr_t)t & 15));
    d->tmp = (u8 *)(d->coef + 384);
    d->kick = 0;
    if (!threads) threads = codec_cpus();
    if (threads > 1) d->threaded = codec_thread_start(&d->th, filter_thread, d);
    return d;
}
void h264_free(h264dec_t *d)
{
    if (!d) return;
    end_picture(d);
    if (d->threaded) {
        __atomic_store_n(&d->quit, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&d->kick, 1, __ATOMIC_RELEASE);
        codec_wake(&d->kick);
        codec_thread_join(&d->th);
    }
    free_frames(d);
    for (int i = 0; i < 32; i++) if (d->sps[i]) codec_free(d->sps[i]);
    for (int i = 0; i < 256; i++) if (d->pps[i]) codec_free(d->pps[i]);
    if (d->rbsp) codec_free(d->rbsp);
    codec_free(d->coef_mem);
    codec_free(d);
}
void h264_reset(h264dec_t *d)
{
    end_picture(d);
    for (int i = 0; i < H264_MAXFRAMES; i++) d->frames[i].ref = d->frames[i].wait = 0;
    d->epoch++;
    d->prev_frame_num = d->prev_ref_frame_num = d->prev_frame_num_offset = d->prev_poc_msb = d->prev_poc_lsb = d->prev_mmco5 = 0;
    d->error = 0; d->flushing = 0;
}

int h264_nal(h264dec_t *d, const u8 *nal, u32 n, s64 pts)
{
    if (n > 0x08000000u) return H264_E_DATA;
    int r = nal_unit(d, nal, n, pts);
    if (r == 1) {                                                              /* a new size: what is left of the old pictures is lost if nobody fetches it */
        for (int i = 0; i < H264_MAXFRAMES; i++) d->frames[i].wait = 0;
        r = nal_unit(d, nal, n, pts);
        if (r == 1) r = H264_E_DATA;
    }
    /* never more waiting than the buffer of the standard holds */
    while (pending(d) > 16) { frame_t *f = next_out(d, 1); if (!f) break; f->wait = 0; }
    return r;
}
int h264_decode(h264dec_t *d, const u8 *p, u32 n, int nl, s64 pts)
{
    int err = 0;
    if (nl < 1 || nl > 4) err = h264_annexb(d, p, n, pts);
    else
        while (n >= (u32)nl) {
            u32 l = 0;
            for (int i = 0; i < nl; i++) l = l << 8 | p[i];
            p += nl; n -= (u32)nl;
            if (l > n) { l = n; err = H264_E_DATA; }
            int r = h264_nal(d, p, l, pts);
            if (r < 0 && err != H264_E_UNSUPPORTED) err = r;
            p += l; n -= l;
        }
    if (d->cur) { end_picture(d); if (d->error && !err) err = d->error; }
    return err;
}
int h264_annexb(h264dec_t *d, const u8 *p, u32 n, s64 pts)
{
    int err = 0;
    u32 i = 0, start = 0;
    int in = 0;
    for (;; i++) {
        int sc = i + 3 <= n && !p[i] && !p[i + 1] && p[i + 2] == 1;
        if (!sc && i < n) continue;
        if (in) { int r = h264_nal(d, p + start, i - start, pts); if (r < 0 && err != H264_E_UNSUPPORTED) err = r; }
        if (i >= n) return err;
        in = 1; start = i + 3; i += 2;
    }
}
int h264_avcc(h264dec_t *d, const u8 *p, u32 n)
{
    if (n < 7 || p[0] != 1) return H264_E_DATA;
    const int nl = (p[4] & 3) + 1;
    u32 at = 6;
    int err = 0;
    for (int k = 0; k < 2; k++) {
        u32 cnt = k ? 0 : p[5] & 31u;
        if (k) { if (at >= n) return H264_E_DATA; cnt = p[at++]; }
        while (cnt--) {
            if (at + 2 > n) return H264_E_DATA;
            u32 l = (u32)p[at] << 8 | p[at + 1];
            at += 2;
            if (at + l > n) return H264_E_DATA;
            int r = h264_nal(d, p + at, l, 0);
            if (r < 0) err = err == H264_E_UNSUPPORTED ? err : r;
            at += l;
        }
    }
    return err ? err : nl;
}
int h264_info(h264dec_t *d, h264_info_t *in)
{
    for (int i = 0; i < 32; i++) {
        const sps_t *s = d->sps[i];
        if (!s) continue;
        in->width = s->mbw * 16 - s->crop_l - s->crop_r; in->height = s->mbh * 16 - s->crop_t - s->crop_b;
        in->profile = s->profile; in->level = s->level;
        in->full_range = s->full_range; in->matrix = s->matrix;
        in->sar_w = s->sar_w; in->sar_h = s->sar_h; in->num_units = s->num_units; in->time_scale = s->time_scale;
        return 0;
    }
    return H264_E_DATA;
}
int h264_output(h264dec_t *d, h264_pic_t *o, int flush)
{
    if (flush && d->cur) end_picture(d);
    frame_t *f = next_out(d, flush || d->flushing);
    if (!f) return 0;
    f->wait = 0;
    const sps_t *s = &d->csps;
    o->ystride = d->ls; o->cstride = d->cs;
    o->y = f->pl[0] + s->crop_t * d->ls + s->crop_l;
    o->u = f->pl[1] + (s->crop_t >> 1) * d->cs + (s->crop_l >> 1); o->v = f->pl[2] + (s->crop_t >> 1) * d->cs + (s->crop_l >> 1);
    o->width = d->mbw * 16 - s->crop_l - s->crop_r; o->height = d->mbh * 16 - s->crop_t - s->crop_b;
    o->full_range = s->full_range; o->matrix = s->matrix; o->pts = f->pts;
    return 1;
}
#endif
