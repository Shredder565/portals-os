/*
 * mp3dec.c - an MPEG-1 / MPEG-2 / MPEG-2.5 Audio Layer III decoder (the
 * patents have expired), written for Portals' Media Foundation subset
 * (srcreader.c) from ISO/IEC 11172-3 and 13818-3:
 *
 *   frame header -> side info -> bit reservoir (main data of earlier frames)
 *   -> scale factors (MPEG-1 with scfsi, MPEG-2 LSF) -> Huffman (big values
 *   with linbits, count1 quads) -> requantisation |x|^(4/3) * 2^(gain/4)
 *   -> stereo (mid/side, intensity) -> short-block reordering -> alias
 *   reduction -> IMDCT (36/12 points, windows of block types 0..3) with
 *   overlap-add -> frequency inversion -> polyphase synthesis filterbank
 *   (32-point DCT-II matrixing, 512-tap window D) -> s16 PCM.
 *
 * Floating point (single precision in the inner loops), no libm: cosine and
 * power tables are computed once. Free-format streams and Layers I/II are not
 * supported. tests/media/run-host.sh compares the output with ffmpeg's.
 */
#include "codec.h"
#include "mp3tab.h"

/* ---- tables ----------------------------------------------------------------------------------- */
static const u16 br_tab[2][16] = {
    { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 },     /* MPEG-1 Layer III */
    { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 },         /* MPEG-2/2.5 Layer III */
};
static const u32 sr_tab[9] = { 44100, 48000, 32000, 22050, 24000, 16000, 11025, 12000, 8000 };
/* scale factor band boundaries: long (23 values), short (14 values) */
static const u16 sfb_long[9][23] = {
    { 0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 52, 62, 74, 90, 110, 134, 162, 196, 238, 288, 342, 418, 576 },
    { 0, 4, 8, 12, 16, 20, 24, 30, 36, 42, 50, 60, 72, 88, 106, 128, 156, 190, 230, 276, 330, 384, 576 },
    { 0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 54, 66, 82, 102, 126, 156, 194, 240, 296, 364, 448, 550, 576 },
    { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
    { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 114, 136, 162, 194, 232, 278, 332, 394, 464, 540, 576 },
    { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
    { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
    { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
    { 0, 12, 24, 36, 48, 60, 72, 88, 108, 132, 160, 192, 232, 280, 336, 400, 476, 566, 568, 570, 572, 574, 576 },
};
static const u16 sfb_short[9][14] = {
    { 0, 4, 8, 12, 16, 22, 30, 40, 52, 66, 84, 106, 136, 192 },
    { 0, 4, 8, 12, 16, 22, 28, 38, 50, 64, 80, 100, 126, 192 },
    { 0, 4, 8, 12, 16, 22, 30, 42, 58, 78, 104, 138, 180, 192 },
    { 0, 4, 8, 12, 18, 24, 32, 42, 56, 74, 100, 132, 174, 192 },
    { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 136, 180, 192 },
    { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 },
    { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 },
    { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 },
    { 0, 8, 16, 24, 36, 52, 72, 96, 124, 160, 162, 164, 166, 192 },
};
static const u8 slen_tab[16][2] = {
    { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 3, 0 }, { 1, 1 }, { 1, 2 }, { 1, 3 },
    { 2, 1 }, { 2, 2 }, { 2, 3 }, { 3, 1 }, { 3, 2 }, { 3, 3 }, { 4, 2 }, { 4, 3 },
};
static const u8 pretab[22] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0 };
static const u8 lsf_nsfb[6][3][4] = {
    { { 6, 5, 5, 5 }, { 9, 9, 9, 9 }, { 6, 9, 9, 9 } },
    { { 6, 5, 7, 3 }, { 9, 9, 12, 6 }, { 6, 9, 12, 6 } },
    { { 11, 10, 0, 0 }, { 18, 18, 0, 0 }, { 15, 18, 0, 0 } },
    { { 7, 7, 7, 0 }, { 12, 12, 12, 0 }, { 6, 15, 12, 0 } },
    { { 6, 6, 6, 3 }, { 12, 9, 9, 6 }, { 6, 12, 9, 6 } },
    { { 8, 8, 5, 0 }, { 15, 12, 9, 0 }, { 6, 18, 9, 0 } },
};
/* the synthesis window of ISO 11172-3 table B.3 for i = 0..256, times 65536, with the sign of every
 * other 64-coefficient block flipped (the form mpglib/LAME keep it in): D[i] = +-win_base[i]/65536,
 * D[512-i] = -D[i] except at multiples of 64 (see init_tables) */
static const s32 win_base[257] = {
    0, -1, -1, -1, -1, -1, -1, -2, -2, -2, -2, -3, -3, -4, -4, -5, -5, -6, -7, -7, -8, -9, -10, -11, -13, -14, -16, -17, -19,
    -21, -24, -26, -29, -31, -35, -38, -41, -45, -49, -53, -58, -63, -68, -73, -79, -85, -91, -97, -104, -111, -117, -125,
    -132, -139, -147, -154, -161, -169, -176, -183, -190, -196, -202, -208, -213, -218, -222, -225, -227, -228, -228, -227,
    -224, -221, -215, -208, -200, -189, -177, -163, -146, -127, -106, -83, -57, -29, 2, 36, 72, 111, 153, 197, 244, 294,
    347, 401, 459, 519, 581, 645, 711, 779, 848, 919, 991, 1064, 1137, 1210, 1283, 1356, 1428, 1498, 1567, 1634, 1698, 1759,
    1817, 1870, 1919, 1962, 2001, 2032, 2057, 2075, 2085, 2087, 2080, 2063, 2037, 2000, 1952, 1893, 1822, 1739, 1644, 1535,
    1414, 1280, 1131, 970, 794, 605, 402, 185, -45, -288, -545, -814, -1095, -1388, -1692, -2006, -2330, -2663, -3004, -3351,
    -3705, -4063, -4425, -4788, -5153, -5517, -5879, -6237, -6589, -6935, -7271, -7597, -7910, -8209, -8491, -8755, -8998,
    -9219, -9416, -9585, -9727, -9838, -9916, -9959, -9966, -9935, -9863, -9750, -9592, -9389, -9139, -8840, -8492, -8092,
    -7640, -7134, -6574, -5959, -5288, -4561, -3776, -2935, -2037, -1082, -70, 998, 2122, 3300, 4533, 5818, 7154, 8540,
    9975, 11455, 12980, 14548, 16155, 17799, 19478, 21189, 22929, 24694, 26482, 28289, 30112, 31947, 33791, 35640, 37489,
    39336, 41176, 43006, 44821, 46617, 48390, 50137, 51853, 53534, 55178, 56778, 58333, 59838, 61289, 62684, 64019, 65290,
    66494, 67629, 68692, 69679, 70590, 71420, 72169, 72835, 73415, 73908, 74313, 74630, 74856, 74992, 75038,
};

/* computed once */
static int tables_done;
static float pow43[8207];                  /* |x|^(4/3) */
static float pow2q[640];                   /* 2^((i - 512) / 4) */
static float win_d[512];                   /* synthesis window */
static float dct32[32][32];                /* cos(j (2k+1) pi / 64) */
static float imdct36[18][36];              /* cos(pi/72 (2n+1+18)(2k+1)) [k][n] */
static float imdct12[6][12];
static float win_long[4][36];              /* block types 0, 1, 3 (2 unused) */
static float win_short[12];
static float cs_tab[8], ca_tab[8];
static float is_ratio[7][2];               /* MPEG-1 intensity: left, right factor */
static const float c_aa[8] = { -0.6f, -0.535f, -0.33f, -0.185f, -0.095f, -0.041f, -0.0142f, -0.0037f };

/* Huffman decoding trees: nodes[i][0/1] = child (>0 node index) or leaf -(value+1) */
typedef struct { s16 (*n)[2]; int count; } htree_t;
static htree_t trees[34];
static s16 tree_mem[4600][2];
static int tree_used;

static void tree_build(htree_t *t, const u16 *codes, const u8 *lens, int count)
{
    t->n = &tree_mem[tree_used];
    t->count = 1;
    t->n[0][0] = t->n[0][1] = 0;
    for (int v = 0; v < count; v++) {
        int node = 0, len = lens[v];
        for (int b = len - 1; b >= 0; b--) {
            int bit = (codes[v] >> b) & 1;
            if (b == 0) { t->n[node][bit] = (s16)-(v + 1); break; }
            if (t->n[node][bit] <= 0) {
                int nn = t->count++;
                t->n[nn][0] = t->n[nn][1] = 0;
                t->n[node][bit] = (s16)nn;
            }
            node = t->n[node][bit];
        }
    }
    tree_used += t->count;
}

static void init_tables(void)
{
    if (tables_done) return;
    for (int i = 0; i < 8207; i++) pow43[i] = (float)(i * c_cbrt(i));
    for (int i = 0; i < 640; i++) pow2q[i] = (float)c_exp2((i - 512) / 4.0);
    for (int i = 0; i <= 256; i++) win_d[i] = (float)(((i / 64) & 1 ? -1 : 1) * win_base[i] / 65536.0);
    for (int i = 257; i < 512; i++) win_d[i] = (i % 64 ? -1 : 1) * win_d[512 - i];
    for (int j = 0; j < 32; j++) for (int k = 0; k < 32; k++) dct32[j][k] = (float)c_cos(j * (2 * k + 1) * C_PI / 64);
    for (int k = 0; k < 18; k++) for (int n = 0; n < 36; n++) imdct36[k][n] = (float)c_cos(C_PI / 72 * (2 * n + 1 + 18) * (2 * k + 1));
    for (int k = 0; k < 6; k++) for (int n = 0; n < 12; n++) imdct12[k][n] = (float)c_cos(C_PI / 24 * (2 * n + 1 + 6) * (2 * k + 1));
    for (int n = 0; n < 36; n++) win_long[0][n] = (float)c_sin(C_PI / 36 * (n + 0.5));
    for (int n = 0; n < 36; n++) {
        win_long[1][n] = n < 18 ? win_long[0][n] : n < 24 ? 1.0f : n < 30 ? (float)c_sin(C_PI / 12 * (n - 18 + 0.5)) : 0.0f;
        win_long[3][n] = n < 6 ? 0.0f : n < 12 ? (float)c_sin(C_PI / 12 * (n - 6 + 0.5)) : n < 18 ? 1.0f : win_long[0][n];
    }
    for (int n = 0; n < 12; n++) win_short[n] = (float)c_sin(C_PI / 12 * (n + 0.5));
    for (int i = 0; i < 8; i++) {
        double s = c_sqrt(1.0 + (double)c_aa[i] * c_aa[i]);
        cs_tab[i] = (float)(1.0 / s);
        ca_tab[i] = (float)(c_aa[i] / s);
    }
    for (int i = 0; i < 7; i++) {
        double a = i * C_PI / 12, s = c_sin(a), c = c_cos(a);       /* ratio = tan: L = r/(1+r), R = 1/(1+r) */
        if (i == 6) { is_ratio[i][0] = 1.0f; is_ratio[i][1] = 0.0f; continue; }
        double r = s / c;
        is_ratio[i][0] = (float)(r / (1 + r));
        is_ratio[i][1] = (float)(1 / (1 + r));
    }
    static const struct { int t; const u16 *c; const u8 *l; int n; } ht[] = {
        { 1, mp3_hc1, mp3_hl1, 4 }, { 2, mp3_hc2, mp3_hl2, 9 }, { 3, mp3_hc3, mp3_hl3, 9 }, { 5, mp3_hc5, mp3_hl5, 16 },
        { 6, mp3_hc6, mp3_hl6, 16 }, { 7, mp3_hc7, mp3_hl7, 36 }, { 8, mp3_hc8, mp3_hl8, 36 }, { 9, mp3_hc9, mp3_hl9, 36 },
        { 10, mp3_hc10, mp3_hl10, 64 }, { 11, mp3_hc11, mp3_hl11, 64 }, { 12, mp3_hc12, mp3_hl12, 64 },
        { 13, mp3_hc13, mp3_hl13, 256 }, { 15, mp3_hc15, mp3_hl15, 256 }, { 16, mp3_hc16, mp3_hl16, 256 },
        { 24, mp3_hc24, mp3_hl24, 256 }, { 32, mp3_hc32, mp3_hl32, 16 }, { 33, mp3_hc33, mp3_hl33, 16 },
    };
    tree_used = 0;
    for (unsigned i = 0; i < sizeof ht / sizeof ht[0]; i++) tree_build(&trees[ht[i].t], ht[i].c, ht[i].l, ht[i].n);
    tables_done = 1;
}

/* dimension and linbits of each big-value table */
static const u8 tab_dim[32] = { 0, 2, 3, 3, 0, 4, 4, 6, 6, 6, 8, 8, 8, 16, 0, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16 };
static const u8 tab_lin[32] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 6, 8, 10, 13, 4, 5, 6, 7, 8, 9, 11, 13 };

/* ---- bits ---------------------------------------------------------------------------------------- */
typedef struct { const u8 *p; int pos, end; } bits_t;          /* positions in bits */
static inline u32 getbits(bits_t *b, int n)
{
    if (n <= 0) return 0;
    const u8 *q = b->p + (b->pos >> 3);
    u32 v = (u32)q[0] << 24 | (u32)q[1] << 16 | (u32)q[2] << 8 | q[3];
    v = (v << (b->pos & 7)) >> (32 - n);
    b->pos += n;
    return v;
}
static inline int get1(bits_t *b) { int v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1; b->pos++; return v; }

/* ---- the decoder ---------------------------------------------------------------------------------- */
typedef struct {
    int part23, big_values, global_gain, sfc, win_switch, block_type, mixed, table[3], subgain[3];
    int region0, region1, preflag, sfscale, count1table;
} gr_t;

struct mp3dec {
    u8 res[4096 + 8];                       /* bit reservoir */
    int reslen;
    float overlap[2][32][18];
    float v[2][1024];                       /* synthesis FIFO */
    int voff[2];
    int sf_l[2][22], sf_s[2][13][3];        /* scale factors (granule 0 kept for scfsi) */
    float xr[2][576];
    int nz[2];                              /* lines up to the last nonzero one */
    int is_max_l[22], is_max_s[13][3];      /* LSF intensity: illegal positions of the right channel */
    float tmp[576];
};

mp3dec_t *mp3_new(void)
{
#ifdef MF_HOST
    init_tables();
#else
    static ulock_t init_lock;                                  /* two threads may open decoders at once */
    ulock(&init_lock);
    init_tables();
    uunlock(&init_lock);
#endif
    mp3dec_t *d = codec_alloc(sizeof *d);
    return d;
}
void mp3_free(mp3dec_t *d) { if (d) codec_free(d); }
void mp3_reset(mp3dec_t *d) { if (d) { memset(d, 0, sizeof *d); } }

int mp3_header(const u8 *p, mp3_hdr_t *h)
{
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return 0;
    int ver = (p[1] >> 3) & 3, layer = (p[1] >> 1) & 3;
    if (ver == 1 || layer != 1) return 0;                  /* reserved version; Layer III only */
    int bri = p[2] >> 4, sri = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (bri == 0 || bri == 15 || sri == 3) return 0;       /* free format / bad */
    h->lsf = ver != 3;
    h->mpeg25 = ver == 0;
    h->sri = sri + (ver == 3 ? 0 : ver == 2 ? 3 : 6);
    h->rate = sr_tab[h->sri];
    h->bitrate = br_tab[h->lsf][bri] * 1000u;
    h->mode = p[3] >> 6;
    h->mode_ext = (p[3] >> 4) & 3;
    h->crc = !(p[1] & 1);
    h->channels = h->mode == 3 ? 1 : 2;
    h->samples = h->lsf ? 576 : 1152;
    h->bytes = (int)((h->lsf ? 72 : 144) * h->bitrate / h->rate) + pad;
    return h->bytes;
}

int mp3_sync(const u8 *p, int n, mp3_hdr_t *h)
{
    for (int i = 0; i + 4 <= n; i++) {
        if (p[i] != 0xFF) continue;
        mp3_hdr_t a, b;
        int len = mp3_header(p + i, &a);
        if (!len) continue;
        if (i + len + 4 <= n) {
            if (!mp3_header(p + i + len, &b) || b.rate != a.rate || b.channels != a.channels || b.lsf != a.lsf) continue;
        }
        if (h) *h = a;
        return i;
    }
    return -1;
}

static void read_side_gr(bits_t *b, gr_t *g, int lsf, const mp3_hdr_t *h)
{
    g->part23 = (int)getbits(b, 12);
    g->big_values = (int)getbits(b, 9);
    if (g->big_values > 288) g->big_values = 288;
    g->global_gain = (int)getbits(b, 8);
    g->sfc = (int)getbits(b, lsf ? 9 : 4);
    g->win_switch = get1(b);
    if (g->win_switch) {
        g->block_type = (int)getbits(b, 2);
        g->mixed = get1(b);
        g->table[0] = (int)getbits(b, 5);
        g->table[1] = (int)getbits(b, 5);
        g->table[2] = 0;
        for (int w = 0; w < 3; w++) g->subgain[w] = (int)getbits(b, 3);
        if (g->block_type == 0) g->block_type = 1;           /* invalid; treat as a start block */
        g->region0 = g->block_type == 2 && !g->mixed ? 8 : 7;
        g->region1 = 36;
        if (g->block_type == 2 && !g->mixed && h->sri == 8) g->region0 = 8;
    } else {
        g->block_type = 0; g->mixed = 0;
        for (int i = 0; i < 3; i++) g->table[i] = (int)getbits(b, 5);
        g->region0 = (int)getbits(b, 4);
        g->region1 = (int)getbits(b, 3);
        g->subgain[0] = g->subgain[1] = g->subgain[2] = 0;
    }
    g->preflag = lsf ? 0 : get1(b);
    g->sfscale = get1(b);
    g->count1table = get1(b);
}

/* MPEG-1 scale factors */
static void read_sf1(mp3dec_t *d, bits_t *b, gr_t *g, int ch, int gr, int scfsi)
{
    int s1 = slen_tab[g->sfc][0], s2 = slen_tab[g->sfc][1];
    if (g->win_switch && g->block_type == 2) {
        int sfb = 0;
        if (g->mixed) { for (; sfb < 8; sfb++) d->sf_l[ch][sfb] = (int)getbits(b, s1); sfb = 3; }
        for (; sfb < 12; sfb++) for (int w = 0; w < 3; w++) d->sf_s[ch][sfb][w] = (int)getbits(b, sfb < 6 ? s1 : s2);
        for (int w = 0; w < 3; w++) d->sf_s[ch][12][w] = 0;
    } else {
        static const u8 band[5] = { 0, 6, 11, 16, 21 };
        for (int i = 0; i < 4; i++) {
            if (gr == 1 && (scfsi & (8 >> i))) continue;    /* copied from granule 0 (kept in sf_l) */
            for (int sfb = band[i]; sfb < band[i + 1]; sfb++) d->sf_l[ch][sfb] = (int)getbits(b, i < 2 ? s1 : s2);
        }
        d->sf_l[ch][21] = 0;
    }
}

/* MPEG-2 LSF scale factors */
static void read_sf2(mp3dec_t *d, bits_t *b, gr_t *g, int ch, const mp3_hdr_t *h)
{
    int slen[4], tab, sfc = g->sfc;
    int is_right = ch == 1 && (h->mode_ext & 1) && h->mode == 1;
    g->preflag = 0;
    if (!is_right) {
        if (sfc < 400) { slen[0] = (sfc >> 4) / 5; slen[1] = (sfc >> 4) % 5; slen[2] = (sfc & 15) >> 2; slen[3] = sfc & 3; tab = 0; }
        else if (sfc < 500) { sfc -= 400; slen[0] = (sfc >> 2) / 5; slen[1] = (sfc >> 2) % 5; slen[2] = sfc & 3; slen[3] = 0; tab = 1; }
        else { sfc -= 500; slen[0] = sfc / 3; slen[1] = sfc % 3; slen[2] = 0; slen[3] = 0; tab = 2; g->preflag = 1; }
    } else {
        int isc = sfc >> 1;
        if (isc < 180) { slen[0] = isc / 36; slen[1] = (isc % 36) / 6; slen[2] = (isc % 36) % 6; slen[3] = 0; tab = 3; }
        else if (isc < 244) { isc -= 180; slen[0] = (isc & 63) >> 4; slen[1] = (isc & 15) >> 2; slen[2] = isc & 3; slen[3] = 0; tab = 4; }
        else { isc -= 244; slen[0] = isc / 3; slen[1] = isc % 3; slen[2] = 0; slen[3] = 0; tab = 5; }
    }
    int blk = g->win_switch && g->block_type == 2 ? (g->mixed ? 2 : 1) : 0;
    int sf[40], mx[40], k = 0;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < lsf_nsfb[tab][blk][i] && k < 40; j++, k++) { sf[k] = (int)getbits(b, slen[i]); mx[k] = (1 << slen[i]) - 1; }
    for (; k < 40; k++) { sf[k] = 0; mx[k] = 0; }
    k = 0;
    if (blk == 0) {
        for (int sfb = 0; sfb < 21; sfb++, k++) { d->sf_l[ch][sfb] = sf[k]; if (is_right) d->is_max_l[sfb] = mx[k]; }
        d->sf_l[ch][21] = 0;
        if (is_right) d->is_max_l[21] = d->is_max_l[20];
    } else {
        int sfb = 0;
        if (blk == 2) { for (; sfb < 6; sfb++, k++) { d->sf_l[ch][sfb] = sf[k]; if (is_right) d->is_max_l[sfb] = mx[k]; } sfb = 3; }
        for (; sfb < 12; sfb++) for (int w = 0; w < 3; w++, k++) { d->sf_s[ch][sfb][w] = sf[k]; if (is_right) d->is_max_s[sfb][w] = mx[k]; }
        for (int w = 0; w < 3; w++) { d->sf_s[ch][12][w] = 0; if (is_right) d->is_max_s[12][w] = d->is_max_s[11][w]; }
    }
}

static int huff(bits_t *b, const htree_t *t)
{
    int node = 0;
    for (int i = 0; i < 24; i++) {
        int c = t->n[node][get1(b)];
        if (c < 0) return -c - 1;
        if (c == 0) return 0;                                   /* bad code */
        node = c;
    }
    return 0;
}

/* Huffman-decode and requantise one granule/channel into xr; returns lines up to the last nonzero one */
static int decode_values(mp3dec_t *d, bits_t *b, gr_t *g, int ch, int end, const mp3_hdr_t *h)
{
    float *xr = d->xr[ch];
    int is[576 + 4];
    const u16 *sl = sfb_long[h->sri], *ss = sfb_short[h->sri];
    int r1, r2;
    if (g->win_switch) {
        r1 = g->block_type == 2 && !g->mixed ? 3 * ss[3] : sl[8];
        if (h->sri == 8 && g->block_type == 2 && !g->mixed) r1 = 3 * ss[3];
        r2 = 576;
    } else {
        int a = g->region0 + 1, c = g->region0 + g->region1 + 2;
        r1 = sl[a > 22 ? 22 : a];
        r2 = sl[c > 22 ? 22 : c];
    }
    int bv = g->big_values * 2, i = 0;
    for (; i < bv; i += 2) {
        int t = g->table[i < r1 ? 0 : i < r2 ? 1 : 2];
        if (!tab_dim[t]) { is[i] = is[i + 1] = 0; continue; }
        const htree_t *tr = &trees[t >= 24 ? 24 : t >= 16 ? 16 : t];
        int v = huff(b, tr), dim = tab_dim[t], lin = tab_lin[t];
        int x = v / dim, y = v % dim;
        if (lin && x == 15) x += (int)getbits(b, lin);
        if (x && get1(b)) x = -x;
        if (lin && y == 15) y += (int)getbits(b, lin);
        if (y && get1(b)) y = -y;
        is[i] = x; is[i + 1] = y;
    }
    const htree_t *c1 = &trees[g->count1table ? 33 : 32];
    while (i + 4 <= 576 && b->pos < end) {
        int v = huff(b, c1);
        int q[4] = { (v >> 3) & 1, (v >> 2) & 1, (v >> 1) & 1, v & 1 };
        for (int k = 0; k < 4; k++) if (q[k] && get1(b)) q[k] = -1;
        if (b->pos > end) break;                                /* the last quad ran past part2_3: drop it */
        is[i] = q[0]; is[i + 1] = q[1]; is[i + 2] = q[2]; is[i + 3] = q[3];
        i += 4;
    }
    int nz = i;
    for (; i < 576; i++) is[i] = 0;
    b->pos = end;
    while (nz > 0 && !is[nz - 1]) nz--;

    /* requantise */
    int mult = g->sfscale ? 4 : 2;                              /* 2 * (1 + scalefac_scale) */
    int gg = g->global_gain - 210 + 512;
    if (!(g->win_switch && g->block_type == 2)) {
        for (int sfb = 0, k = 0; sfb < 22 && k < nz; sfb++) {
            int e = gg - mult * (d->sf_l[ch][sfb] + (g->preflag ? pretab[sfb] : 0));
            float s = e < 0 ? 0 : e >= 640 ? pow2q[639] : pow2q[e];
            for (; k < sl[sfb + 1] && k < 576; k++) {
                int a = is[k] < 0 ? -is[k] : is[k];
                float v = (a < 8207 ? pow43[a] : 0) * s;
                xr[k] = is[k] < 0 ? -v : v;
            }
        }
    } else {
        int k = 0, sfb = 0;
        if (g->mixed) {
            int lend = h->lsf ? sl[6] : sl[8];                 /* 36: the long part */
            for (; sfb < 22 && k < lend; sfb++) {
                int e = gg - mult * (d->sf_l[ch][sfb] + (g->preflag ? pretab[sfb] : 0));
                float s = e < 0 ? 0 : e >= 640 ? pow2q[639] : pow2q[e];
                for (; k < sl[sfb + 1] && k < lend; k++) {
                    int a = is[k] < 0 ? -is[k] : is[k];
                    float v = (a < 8207 ? pow43[a] : 0) * s;
                    xr[k] = is[k] < 0 ? -v : v;
                }
            }
            sfb = 3;
        }
        for (; sfb < 13 && k < 576; sfb++) {
            int width = ss[sfb + 1] - ss[sfb];
            for (int w = 0; w < 3; w++) {
                int e = gg - 8 * g->subgain[w] - mult * d->sf_s[ch][sfb][w];
                float s = e < 0 ? 0 : e >= 640 ? pow2q[639] : pow2q[e];
                for (int j = 0; j < width && k < 576; j++, k++) {
                    int a = is[k] < 0 ? -is[k] : is[k];
                    float v = (a < 8207 ? pow43[a] : 0) * s;
                    xr[k] = is[k] < 0 ? -v : v;
                }
            }
        }
    }
    for (int k = nz; k < 576; k++) xr[k] = 0;
    return nz;
}

/* ---- stereo ------------------------------------------------------------------------------------- */
static void stereo(mp3dec_t *d, gr_t *g1, const mp3_hdr_t *h, int sfc_r)
{
    float *l = d->xr[0], *r = d->xr[1];
    int ms = h->mode == 1 && (h->mode_ext & 2), in = h->mode == 1 && (h->mode_ext & 1);
    int is_start = 576;                                    /* first line coded with intensity */
    if (in) {
        const u16 *sl = sfb_long[h->sri], *ss = sfb_short[h->sri];
        float io = (sfc_r & 1) ? 0.70710678f : 0.84089642f;   /* LSF: 2^-0.5 or 2^-0.25 */
        if (!(g1->win_switch && g1->block_type == 2)) {
            int sfb = 0;
            while (sfb < 21 && sl[sfb + 1] <= d->nz[1]) sfb++;
            if (d->nz[1] > sl[sfb]) sfb++;
            if (sfb < 22) is_start = sl[sfb];
            for (; sfb < 22; sfb++) {
                int pos = d->sf_l[1][sfb < 21 ? sfb : 20];
                if (sfb == 21) pos = d->sf_l[1][20];
                for (int k = sl[sfb]; k < sl[sfb + 1]; k++) {
                    float m = l[k];
                    if (!h->lsf) {
                        if (pos >= 7) { if (ms) { float s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; } continue; }
                        l[k] = m * is_ratio[pos][0]; r[k] = m * is_ratio[pos][1];
                    } else {
                        if (pos == d->is_max_l[sfb]) { if (ms) { float s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; } continue; }
                        float f = 1.0f;
                        for (int q = 0; q < (pos + 1) / 2; q++) f *= io;
                        if (pos & 1) { l[k] = m * f; r[k] = m; } else { l[k] = m; r[k] = m * f; }
                    }
                }
            }
        } else {
            /* short blocks: per window, from the band after the right channel's last nonzero one */
            int lstart = g1->mixed ? (h->lsf ? sl[6] : sl[8]) : 0;
            is_start = 0;
            int min_start = 576;
            for (int w = 0; w < 3; w++) {
                int last = -1;                                 /* last short band of window w with nonzero right data */
                for (int sfb = g1->mixed ? 3 : 0; sfb < 13; sfb++) {
                    int base = 3 * ss[sfb] + w * (ss[sfb + 1] - ss[sfb]);
                    for (int j = 0; j < ss[sfb + 1] - ss[sfb]; j++) if (r[base + j] != 0) { last = sfb; break; }
                }
                int first = last + 1 < (g1->mixed ? 3 : 0) ? (g1->mixed ? 3 : 0) : last + 1;
                for (int sfb = first; sfb < 13; sfb++) {
                    int width = ss[sfb + 1] - ss[sfb], base = 3 * ss[sfb] + w * width;
                    int pos = d->sf_s[1][sfb < 12 ? sfb : 11][w];
                    int illegal = h->lsf ? pos == d->is_max_s[sfb][w] : pos >= 7;
                    if (base < min_start) min_start = base;
                    for (int j = 0; j < width; j++) {
                        int k = base + j;
                        float m = l[k];
                        if (illegal) { if (ms) { float s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; } continue; }
                        if (!h->lsf) { l[k] = m * is_ratio[pos][0]; r[k] = m * is_ratio[pos][1]; }
                        else {
                            float f = 1.0f;
                            for (int q = 0; q < (pos + 1) / 2; q++) f *= io;
                            if (pos & 1) { l[k] = m * f; r[k] = m; } else { l[k] = m; r[k] = m * f; }
                        }
                    }
                }
            }
            (void)lstart;
            /* mid/side below the intensity region: everything not handled above */
            if (ms) {
                for (int sfb = g1->mixed ? 3 : 0; sfb < 13; sfb++) {
                    int width = ss[sfb + 1] - ss[sfb];
                    for (int w = 0; w < 3; w++) {
                        int base = 3 * ss[sfb] + w * width;
                        if (base >= min_start) continue;
                        for (int j = 0; j < width; j++) { int k = base + j; float m = l[k], s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; }
                    }
                }
                if (g1->mixed) for (int k = 0; k < lstart; k++) { float m = l[k], s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; }
            }
            d->nz[0] = d->nz[1] = 576;
            return;
        }
    }
    if (ms) {
        int n = d->nz[0] > d->nz[1] ? d->nz[0] : d->nz[1];
        if (n > is_start) n = is_start;
        for (int k = 0; k < n; k++) { float m = l[k], s = r[k]; l[k] = (m + s) * 0.70710678f; r[k] = (m - s) * 0.70710678f; }
    }
    int n = d->nz[0] > d->nz[1] ? d->nz[0] : d->nz[1];
    if (in) n = 576;
    d->nz[0] = d->nz[1] = n;
}

/* ---- reorder, alias reduction, IMDCT -------------------------------------------------------------- */
static void reorder(mp3dec_t *d, int ch, gr_t *g, const mp3_hdr_t *h)
{
    float *xr = d->xr[ch], *t = d->tmp;
    const u16 *ss = sfb_short[h->sri];
    int sfb = g->mixed ? 3 : 0, start = g->mixed ? 36 : 0;
    /* short part, coded as (band, window, line): to (subband, window, line in the window's subband) */
    for (int k = start; k < 576; k++) t[k] = 0;
    for (; sfb < 13; sfb++) {
        int width = ss[sfb + 1] - ss[sfb];
        for (int w = 0; w < 3; w++)
            for (int j = 0; j < width; j++) {
                int f = ss[sfb] + j;                          /* frequency within the window */
                int src = 3 * ss[sfb] + w * width + j;
                t[(f / 6) * 18 + w * 6 + f % 6] = xr[src];
            }
    }
    for (int k = start; k < 576; k++) xr[k] = t[k];
}

static void antialias(float *xr, int sblimit)
{
    for (int sb = 1; sb < sblimit; sb++)
        for (int i = 0; i < 8; i++) {
            float a = xr[18 * sb - 1 - i], b = xr[18 * sb + i];
            xr[18 * sb - 1 - i] = a * cs_tab[i] - b * ca_tab[i];
            xr[18 * sb + i] = b * cs_tab[i] + a * ca_tab[i];
        }
}

static void imdct_long(const float *in, float *out36, const float *win)
{
    for (int n = 0; n < 36; n++) out36[n] = 0;
    for (int k = 0; k < 18; k++) {
        float x = in[k];
        if (x == 0) continue;
        const float *c = imdct36[k];
        for (int n = 0; n < 36; n++) out36[n] += x * c[n];
    }
    for (int n = 0; n < 36; n++) out36[n] *= win[n];
}

static void imdct_short(const float *in, float *out36)
{
    for (int n = 0; n < 36; n++) out36[n] = 0;
    for (int w = 0; w < 3; w++) {
        float y[12];
        for (int n = 0; n < 12; n++) y[n] = 0;
        for (int k = 0; k < 6; k++) {
            float x = in[w * 6 + k];
            if (x == 0) continue;
            for (int n = 0; n < 12; n++) y[n] += x * imdct12[k][n];
        }
        for (int n = 0; n < 12; n++) out36[6 + w * 6 + n] += y[n] * win_short[n];
    }
}

/* hybrid filterbank: xr -> 18 time samples of every subband in sb_out[t][sb] */
static void hybrid(mp3dec_t *d, int ch, gr_t *g, float sb_out[18][32])
{
    float *xr = d->xr[ch];
    int nsb = (d->nz[ch] + 17) / 18;
    if (g->win_switch && g->block_type == 2 && g->mixed) { if (nsb < 2) nsb = 2; }
    if (nsb > 32) nsb = 32;
    for (int sb = 0; sb < 32; sb++) {
        float out36[36], *ov = d->overlap[ch][sb];
        if (sb >= nsb) {
            for (int t = 0; t < 18; t++) { sb_out[t][sb] = ov[t]; ov[t] = 0; }
        } else {
            int bt = g->win_switch ? g->block_type : 0;
            if (bt == 2 && g->mixed && sb < 2) bt = 0;
            if (bt == 2) imdct_short(xr + sb * 18, out36);
            else imdct_long(xr + sb * 18, out36, win_long[bt == 2 ? 0 : bt]);
            for (int t = 0; t < 18; t++) { sb_out[t][sb] = out36[t] + ov[t]; ov[t] = out36[18 + t]; }
        }
        if (sb & 1) for (int t = 1; t < 18; t += 2) sb_out[t][sb] = -sb_out[t][sb];
    }
}

/* ---- polyphase synthesis ----------------------------------------------------------------------------- */
static void synth(mp3dec_t *d, int ch, const float s[32], s16 *pcm, int stride)
{
    float x[32];
    for (int j = 0; j < 32; j++) {
        const float *c = dct32[j];
        float a = 0;
        for (int k = 0; k < 32; k++) a += c[k] * s[k];
        x[j] = a;
    }
    d->voff[ch] = (d->voff[ch] - 64) & 1023;
    float *v = d->v[ch] + d->voff[ch];
    for (int i = 0; i < 17; i++) v[i] = x[i + 16 > 31 ? 0 : i + 16];
    v[16] = 0;
    for (int i = 17; i < 49; i++) v[i] = -x[48 - i];
    for (int i = 49; i < 64; i++) v[i] = -x[i - 48];
    for (int j = 0; j < 32; j++) {
        float sum = 0;
        for (int i = 0; i < 16; i++) {
            /* U[i*32 + j]: from V[(i/2)*128 + (i&1 ? 96 : 0) + j] */
            int vi = ((i >> 1) * 128 + ((i & 1) ? 96 : 0) + j + d->voff[ch]) & 1023;
            sum += d->v[ch][vi] * win_d[i * 32 + j];
        }
        int o = (int)(sum * 32768.0f + (sum >= 0 ? 0.5f : -0.5f));
        pcm[j * stride] = (s16)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
    }
}

int mp3_decode(mp3dec_t *d, const u8 *frame, int len, s16 *pcm, mp3_hdr_t *h)
{
    if (len < 4) return 0;
    int flen = mp3_header(frame, h);
    if (!flen || flen > len) return 0;
    int nch = h->channels, lsf = h->lsf, ngr = lsf ? 1 : 2;
    int side = lsf ? (nch == 1 ? 9 : 17) : (nch == 1 ? 17 : 32);
    int hdr = 4 + (h->crc ? 2 : 0);
    if (hdr + side > flen) return 0;
    u8 sidebuf[32 + 4];
    memcpy(sidebuf, frame + hdr, (size_t)side);
    memset(sidebuf + side, 0, 4);
    bits_t b = { sidebuf, 0, side * 8 };
    int main_begin = (int)getbits(&b, lsf ? 8 : 9);
    getbits(&b, lsf ? (nch == 1 ? 1 : 2) : (nch == 1 ? 5 : 3));
    int scfsi[2] = { 0, 0 };
    if (!lsf) for (int ch = 0; ch < nch; ch++) scfsi[ch] = (int)getbits(&b, 4);
    gr_t gr[2][2];
    for (int g = 0; g < ngr; g++) for (int ch = 0; ch < nch; ch++) read_side_gr(&b, &gr[g][ch], lsf, h);

    /* the bit reservoir: main data starts main_begin bytes before this frame's own */
    int mlen = flen - hdr - side, have = d->reslen;
    int ok = main_begin <= have;
    if (have + mlen > 4096) {                                  /* keep the last part only */
        int drop = have + mlen - 4096;
        memmove(d->res, d->res + drop, (size_t)(have - drop));
        have -= drop;
    }
    memcpy(d->res + have, frame + hdr + side, (size_t)mlen);
    d->reslen = have + mlen;
    memset(d->res + d->reslen, 0, 8);
    int start = have - main_begin;
    if (!ok || start < 0) {                                    /* no reservoir yet (stream start, seek): silence */
        memset(pcm, 0, sizeof(s16) * (size_t)h->samples * (size_t)nch);
        return h->samples;
    }
    bits_t m = { d->res, start * 8, d->reslen * 8 };
    float sbs[18][32];
    for (int g = 0; g < ngr; g++) {
        for (int ch = 0; ch < nch; ch++) {
            gr_t *gi = &gr[g][ch];
            int end = m.pos + gi->part23;
            if (lsf) read_sf2(d, &m, gi, ch, h);
            else read_sf1(d, &m, gi, ch, g, scfsi[ch]);
            if (end > m.end) end = m.end;
            d->nz[ch] = decode_values(d, &m, gi, ch, end, h);
            m.pos = end;
        }
        if (nch == 2 && h->mode == 1 && (h->mode_ext & 3)) stereo(d, &gr[g][1], h, gr[g][1].sfc);
        for (int ch = 0; ch < nch; ch++) {
            gr_t *gi = &gr[g][ch];
            if (gi->win_switch && gi->block_type == 2) {
                reorder(d, ch, gi, h);
                if (gi->mixed) antialias(d->xr[ch], 2);
                if (d->nz[ch] < 576) d->nz[ch] = 576;           /* reordering spreads lines */
            } else antialias(d->xr[ch], (d->nz[ch] + 17) / 18 + 1 > 32 ? 32 : (d->nz[ch] + 17) / 18 + 1);
            if (d->nz[ch] < 576 && !(gi->win_switch && gi->block_type == 2)) {
                int n = ((d->nz[ch] + 17) / 18 + 1) * 18;       /* aliasing spreads into the next subband */
                d->nz[ch] = n > 576 ? 576 : n;
            }
            hybrid(d, ch, gi, sbs);
            s16 *out = pcm + (size_t)g * 576 * nch + ch;
            for (int t = 0; t < 18; t++) synth(d, ch, sbs[t], out + (size_t)t * 32 * nch, nch);
        }
    }
    return h->samples;
}
