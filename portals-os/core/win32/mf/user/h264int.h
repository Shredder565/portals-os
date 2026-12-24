/*
 * h264int.h - shared by the parts of the H.264 decoder (h264dec.c: headers,
 * picture buffer, output; h264mb.c: macroblock syntax and prediction;
 * h264dsp.c: transforms, intra prediction, motion compensation, deblocking).
 * Progressive 8-bit 4:2:0 (and 4:0:0) only. Nothing here trusts the stream:
 * every index read from it is range-checked before it is used.
 */
#ifndef PORTALS_H264INT_H
#define PORTALS_H264INT_H
#include "codec.h"

#define H264_MAXFRAMES 34               /* 16 references + 16 waiting for output + the current one + a spare */
#define H264_NOREF (-1)
#define CLIP3(a, b, x) ((x) < (a) ? (a) : (x) > (b) ? (b) : (x))
#define ALIGN16 __attribute__((aligned(16)))
static inline u8 clip8(int v) { return (u8)(v & ~255 ? (~v >> 31) & 255 : v); }
static inline int iabs(int v) { return v < 0 ? -v : v; }

/* ---- bit reader over an unescaped NAL (8 zero bytes follow the data) ---- */
typedef struct { const u8 *p; u32 pos, end; } bits_t;       /* positions in bits */
static inline u32 bs_peek32(const bits_t *b)
{
    if (b->pos >= b->end) return 0;
    const u8 *q = b->p + (b->pos >> 3);
    u64 v = (u64)q[0] << 32 | (u64)q[1] << 24 | (u64)q[2] << 16 | (u64)q[3] << 8 | q[4];
    return (u32)(v >> (8 - (b->pos & 7)));
}
static inline void bs_skip(bits_t *b, u32 n) { b->pos += n; }      /* pos > end: overrun, checked by the callers */
static inline u32 bs_get(bits_t *b, u32 n)                          /* n: 0-32 */
{
    if (!n) return 0;
    u32 v = bs_peek32(b) >> (32 - n);
    b->pos += n;
    return v;
}
static inline u32 bs_bit(bits_t *b)
{
    if (b->pos >= b->end) { b->pos++; return 0; }
    u32 v = b->p[b->pos >> 3] >> (7 - (b->pos & 7)) & 1;
    b->pos++;
    return v;
}
static inline u32 bs_ue(bits_t *b)
{
    u32 v = bs_peek32(b);
    if (!v) { b->pos += 32; return 0xFFFFFFFFu; }                   /* over 31 zeros: not a value any syntax element allows */
    u32 n = (u32)__builtin_clz(v);
    b->pos += n;
    return bs_get(b, n + 1) - 1;
}
static inline s32 bs_se(bits_t *b)
{
    u32 v = bs_ue(b);
    return v == 0xFFFFFFFFu ? (s32)0x7FFFFFFF : v & 1 ? (s32)((v + 1) >> 1) : -(s32)(v >> 1);
}

/* ---- CABAC engine ---- */
typedef struct { u64 val; u32 range; int bits; const u8 *p, *end; int over; } cabac_t;

/* ---- parameter sets ---- */
typedef struct {
    u8 valid, profile, constraints, level, chroma_idc, log2_frame_num, poc_type, log2_poc_lsb;
    u8 delta_pic_zero, num_ref_frames, gaps_allowed, frame_mbs_only, mbaff, direct8, scaling;
    u8 vui_restrict, reorder, dec_buffering, full_range, matrix;
    int off_non_ref, off_top_bottom, poc_cycle;
    int mbw, mbh;                                   /* in frame macroblocks */
    int crop_l, crop_r, crop_t, crop_b;             /* luma samples */
    int sar_w, sar_h;
    u32 num_units, time_scale;
    s32 off_ref[255];
    u8 sl4[6][16], sl8[2][64];                      /* raster order */
} sps_t;
typedef struct {
    u8 valid, sps_id, cabac, bottom_poc, wpred, wbipred, deblock_ctl, constrained_intra, redundant, t8x8, scaling;
    u8 nref[2];
    int qp, cqp[2];
    u8 sl4[6][16], sl8[2][64];
} pps_t;

/* ---- a frame of the decoded picture buffer ---- */
typedef struct frame {
    u8 *mem, *pl[3];                                /* planes: mbw*16 and mbw*8 bytes a row */
    s16 (*mv[2])[2];                                /* a vector per 4x4 block */
    s8 *ri[2];                                      /* a reference index per 8x8 block, -1 none */
    s32 *rid[2];                                    /* ... and the frame it means (frame.id) */
    s32 id;
    int poc, top, bot;
    int frame_num, wrap, lt;                        /* frame_num, FrameNumWrap = PicNum, LongTermFrameIdx */
    u8 ref;                                         /* 0 unused for reference, 1 short-term, 2 long-term */
    u8 wait, cur, nonexist;
    u32 epoch;                                      /* output order: (epoch, poc) */
    s64 pts;
} frame_t;

/* ---- what later macroblocks (and the deblocking filter) need of a macroblock ---- */
enum { MB_I4 = 1, MB_I8, MB_I16, MB_PCM, MB_INTER };
typedef struct {
    u16 slice;                                      /* 0: not decoded; slices count from 1 in every picture */
    u8 type, t8, skip, direct;                      /* direct: a bit per 8x8 block (CABAC contexts) */
    u8 cbp, cbfdc;                                  /* cbp: luma | chroma << 4; cbfdc: bit 0 luma DC, 1 Cb, 2 Cr */
    u8 cmode, btype0;                               /* intra chroma mode; btype0: B_Skip / B_Direct_16x16 */
    s8 qp, qpc[2], db_off_a, db_off_b;
    u8 db_idc, flat;                                /* flat: one motion vector for the whole macroblock */
    u16 nz;                                         /* luma 4x4 blocks with coefficients, raster order */
    u8 nnz[24];                                     /* total coefficients: 16 luma (raster), 4 Cb, 4 Cr */
    s8 ipm[16];                                     /* intra 4x4/8x8 prediction modes, raster order */
    u8 mvd[2][16][2];                               /* absolute vector differences, saturated */
} mbi_t;

typedef struct { s16 w[3], o[3]; } wp_t;

typedef struct {
    int type;                                       /* 0 P, 1 B, 2 I */
    int first_mb, qp, num;
    int nal_ref, idr;
    int spatial_direct, nref[2];
    int db_idc, db_a, db_b;
    int cabac_idc;
    frame_t *ref[2][32];
    int weighted;                                   /* 0 no, 1 explicit, 2 implicit */
    int ldw[2];                                     /* log2 weight denominators: luma, chroma */
    wp_t wp[2][32];
    s16 implicit[32][32];                           /* weight of the list 1 prediction */
    int dsf[32];                                    /* DistScaleFactor for temporal direct; -9999: long-term */
    s32 colmap_id[32];
} slice_t;

struct h264dec {
    sps_t *sps[32];
    pps_t *pps[256];
    const sps_t *as; const pps_t *ap;               /* active ones (copies below) */
    sps_t csps; pps_t cpps;
    int error;                                      /* the last h264_* error */
    /* the current picture */
    frame_t frames[H264_MAXFRAMES];
    frame_t *cur;
    int mbw, mbh, mbs, b4s, b8s, ls, cs;            /* sizes; strides of 4x4, 8x8 blocks, luma, chroma */
    mbi_t *mbi;
    int nslices, decoded, contig;
    u32 epoch;
    s32 next_id;
    /* the previous picture (frame_num gaps, picture order count) */
    int prev_frame_num, prev_frame_num_offset, prev_ref_frame_num;
    int prev_poc_msb, prev_poc_lsb, prev_mmco5, max_lt;
    int cur_ref, cur_idr, cur_frame_num, cur_poc_lsb, cur_delta_bottom, cur_idr_pic_id, cur_pps, cur_dpoc[2];
    struct { u8 op; u32 a, b; } mmco[66]; int nmmco, idr_lt, no_prior;
    int ref_adaptive;
    int flushing, dpb, reorder;
    /* the slice and macroblock being decoded */
    slice_t s;
    bits_t bs;
    cabac_t cb;
    u8 ctx[460];
    u32 dq4[6][52][16], dq8[2][52][64];             /* LevelScale << (qP / 6) */
    u8 cqp[2][52];
    int dq_valid;
    int mbx, mby, mbn;
    mbi_t *m, *a, *b, *c, *d;                       /* this macroblock; left, top, top right, top left (NULL: not available) */
    int qp, last_dqp;
    int shape, sub[4];                              /* inter partitions: 0 16x16, 1 16x8, 2 8x16, 3 8x8 */
    s16 mvc[2][40][2]; s8 refc[2][40]; u8 mvdc[2][40][2]; u8 dirc[40];
    u8 *coef_mem; s16 *coef;                                  /* 16-aligned: 256 luma + 2 * 64 chroma */
    u8 *rbsp; u32 rbsp_cap;
    u8 *tmp;                                        /* motion compensation scratch */
    /* the deblocking thread */
    int threaded;
    volatile u32 rows_ready, rows_done, quit, kick;
    codec_thread_t th;
};
typedef struct h264dec h264dec;

/* cache index of 4x4 block (x, y) of the macroblock, x -1..4, y -1..3 */
#define CI(x, y) (9 + (x) + 8 * (y))

/* h264mb.c */
int  h264_slice_data(h264dec *d);                  /* 0, or an error */
void h264_mb_init(void);                           /* the VLC tables */
/* h264dsp.c */
void h264_idct4(u8 *dst, int st, s16 *c);           /* add, then clear the coefficients */
void h264_idct8(u8 *dst, int st, s16 *c);
void h264_idct4_dc(u8 *dst, int st, s16 *c);
void h264_pred4(u8 *p, int st, int mode, int tr);   /* tr: the four samples above right are available */
void h264_pred8(u8 *p, int st, int mode, int left, int top, int tl, int tr);
int  h264_pred16(u8 *p, int st, int mode, int left, int top);
int  h264_predc(u8 *p, int st, int mode, int left, int top);
void h264_inter(h264dec *d);
void h264_deblock_row(h264dec *d, int y);
#endif
