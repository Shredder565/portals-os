/*
 * sim.c - see sim.h. Section names refer to the volumes of the "Skylake
 * Graphics Programmer's Reference Manual". Where the manual leaves room
 * (line rasterisation, the exact level-of-detail and filter arithmetic,
 * math function errors) this picks the plain mathematical reading: a real GPU
 * differs there in the last bits.
 */
#include "sim.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t i32; typedef int64_t i64;
static u32 bits(u32 v, int hi, int lo) { return (v >> lo) & (u32)((1ull << (hi - lo + 1)) - 1); }
static float asf(u32 u) { float f; memcpy(&f, &u, 4); return f; }
static u32 asu(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float clamp01(float f) { return f > 0 ? (f < 1 ? f : 1) : 0; }

#define MAXATT 40
typedef struct { float slot[MAXATT][4]; } vue;       /* vertex URB entry: 128-bit slots */
typedef struct state {
    u32 pk[4][256][48]; u8 have[4][256];             /* the last packet of each 3D state command */
    u32 vb[34][4], ve[34][2]; int nve;
    u32 inst[34];                                     /* VF_INSTANCING per element */
    u32 sba[20]; int have_sba, pipe3d;
    u32 cur_vsc[11], cur_psc[11];                     /* constants, as latched by the binding table pointers */
    int null_pc, sampler_inval, last_was_vfinv;
    u32 dirty[16]; int ndirty;                        /* surfaces drawn to since the last render cache flush + texture invalidate */
    int flushed;
    vue *v; int cv;
} state;

static void fail(gen9_sim *s, const char *fmt, ...)
{
    s->violations++;
    if (s->error[0]) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(s->error, sizeof s->error, fmt, ap);
    __builtin_va_end(ap);
}
#define DYNB(s) ((u64)(((state *)(s)->priv)->sba[6] & ~0xFFFu) | (u64)((state *)(s)->priv)->sba[7] << 32)      /* dynamic state base address */
static u8 *at(gen9_sim *s, u64 a, int write)
{
    static u8 sink[8192];
    u8 *p = s->translate(s->ctx, a, write);
    if (p) return p;
    if (!s->faults++) { s->fault_addr = a; if (!s->error[0]) snprintf(s->error, sizeof s->error, "page fault: %s of %llx", write ? "write" : "read", (unsigned long long)a); }
    memset(sink, 0, sizeof sink);
    return sink;
}
static u32 rd32(gen9_sim *s, u64 a) { u32 v; if (a & 3) fail(s, "unaligned read of %llx", (unsigned long long)a); memcpy(&v, at(s, a, 0), 4); return v; }
static void rdn(gen9_sim *s, u64 a, void *o, int n) { for (int i = 0; i < n; ) { int k = 4096 - (int)((a + (u64)i) & 4095); if (k > n - i) k = n - i; memcpy((u8 *)o + i, at(s, a + (u64)i, 0), (size_t)k); i += k; } }
#define PK(s, o) (((state *)(s)->priv)->pk[(o) >> 8][(o) & 255])
enum { P_CLEARP = 4, P_DEPTH = 5, P_STENCIL = 6, P_HIZ = 7, P_VF = 12, P_MS = 13, P_CC = 14, P_SCISSOR = 15, P_VS = 16, P_GS = 17, P_CLIP = 18, P_SF = 19, P_WM = 20, P_CVS = 21, P_CPS = 23,
       P_SMASK = 24, P_HS = 27, P_TE = 28, P_DS = 29, P_SO = 30, P_SBE = 31, P_PS = 32, P_VPSF = 33, P_VPCC = 35, P_BLEND = 36, P_BTVS = 38, P_BTPS = 42, P_SSVS = 43, P_SSPS = 47,
       P_URBVS = 48, P_URBHS = 49, P_URBDS = 50, P_URBGS = 51, P_SGVS = 74, P_TOPO = 75, P_PSBLEND = 77, P_WMDS = 78, P_PSX = 79, P_RASTER = 80, P_SBESW = 81, P_HZOP = 82, P_CPACK = 85, P_RECT = 0x100, P_PCALLOCVS = 0x112, P_PCALLOCPS = 0x116 };

/* ==== surfaces (vol. 5 "Memory Views") =================================== */
enum { TL_LINEAR, TL_W, TL_X, TL_Y };
static u64 surf_addr(gen9_sim *s, u64 base, int tile, u32 pitch, u32 xb, u32 y)
{
    switch (tile) {
    case TL_LINEAR: return base + (u64)y * pitch + xb;
    case TL_Y: {                                     /* 128 bytes x 32 rows; bits: x6..x4 y4..y0 x3..x0 */
        u32 tx = xb / 128, ty = y / 32, in = (xb % 128 / 16) << 9 | (y % 32) << 4 | xb % 16;
        return base + ((u64)ty * (pitch / 128) + tx) * 4096 + in;
    }
    case TL_W: {                                     /* 64 x 64 bytes: x5 x4 x3 y5 y4 y3 y2 x2 y1 x1 y0 x0 */
        u32 x = xb % 64, r = y % 64, in = 0;
        in = (x >> 5 & 1) << 11 | (x >> 4 & 1) << 10 | (x >> 3 & 1) << 9 | (r >> 5 & 1) << 8 | (r >> 4 & 1) << 7 | (r >> 3 & 1) << 6 |
             (r >> 2 & 1) << 5 | (x >> 2 & 1) << 4 | (r >> 1 & 1) << 3 | (x >> 1 & 1) << 2 | (r & 1) << 1 | (x & 1);
        return base + ((u64)(y / 64) * (pitch / 64) + xb / 64) * 4096 + in;
    }
    }
    fail(s, "tile mode %d not modelled", tile);
    return base;
}
typedef struct { u32 d[16]; int type, fmt, tile, w, h, depth, mips, cube; u32 pitch, qpitch; u64 base; } surf;
static void load_surf(gen9_sim *s, u32 off, surf *f)
{
    state *S = s->priv;
    u64 base = (S->sba[4] & ~0xFFFu) | (u64)S->sba[5] << 32;
    if (off & 63) fail(s, "surface state offset %x is not 64-byte aligned", off);
    rdn(s, base + (off & ~63u), f->d, 64);
    if (s->on_struct) s->on_struct("RENDER_SURFACE_STATE", f->d, 64);
    f->type = (int)bits(f->d[0], 31, 29); f->fmt = (int)bits(f->d[0], 27, 18); f->tile = (int)bits(f->d[0], 13, 12);
    f->w = (int)bits(f->d[2], 13, 0) + 1; f->h = (int)bits(f->d[2], 29, 16) + 1; f->pitch = bits(f->d[3], 17, 0) + 1; f->depth = (int)bits(f->d[3], 31, 21) + 1;
    f->qpitch = bits(f->d[1], 14, 0) * 4; f->mips = (int)bits(f->d[5], 3, 0) + 1; f->base = f->d[8] | (u64)f->d[9] << 32; f->cube = f->type == 3;
    if (f->type == 1 || f->type == 3) {
        if (f->tile == TL_Y && ((f->pitch & 127) || (f->base & 4095))) fail(s, "Y-tiled surface with pitch %u at %llx", f->pitch, (unsigned long long)f->base);
        if (f->tile == TL_LINEAR && (f->pitch & 3)) fail(s, "linear surface with pitch %u", f->pitch);
        if (!bits(f->d[0], 15, 14) || !bits(f->d[0], 17, 16)) fail(s, "surface alignment fields are 0 (reserved)");
        if (f->pitch < (u32)f->w * 4) fail(s, "surface pitch %u for %d pixels", f->pitch, f->w);
        if (f->cube && bits(f->d[0], 5, 0) != 63) fail(s, "cube faces not enabled");
        if (f->d[6] || f->d[10] || f->d[11]) fail(s, "auxiliary surface fields set");
        if (bits(f->d[5], 11, 8)) fail(s, "mip tail");
    }
}
static int alig4(int v) { return ((v < 1 ? 1 : v) + 3) & ~3; }
/* where level l starts (vol. 5, "2D/CUBE mip layout: MIPLAYOUT_BELOW") */
static void mip_at(int w, int h, int l, int *x, int *y)
{
    *x = *y = 0;
    if (!l) return;
    *y = alig4(h);
    if (l == 1) return;
    *x = alig4(w >> 1);
    for (int k = 2; k < l; k++) *y += alig4(h >> k);
}

/* ==== the sampler (vol. 7 "3D Sampler") ================================== */
typedef struct { u32 d[4]; float border[4]; } samp;
static void texel(gen9_sim *s, const surf *f, int face, int lod, int x, int y, float o[4])
{
    int mx, my;
    mip_at(f->w, f->h, lod, &mx, &my);
    u32 v = rd32(s, surf_addr(s, f->base, f->tile, f->pitch, (u32)(x + mx) * 4, (u32)(y + my) + (u32)face * f->qpitch));
    if (f->fmt == 0x0C0) { o[0] = (float)bits(v, 23, 16) / 255.0f; o[1] = (float)bits(v, 15, 8) / 255.0f; o[2] = (float)bits(v, 7, 0) / 255.0f; o[3] = (float)bits(v, 31, 24) / 255.0f; }
    else if (f->fmt == 0x0D9) { o[0] = (float)((double)bits(v, 23, 0) / 16777215.0); o[1] = o[2] = 0; o[3] = 1; }
    else { fail(s, "sampling surface format %03x is not modelled", f->fmt); o[0] = o[1] = o[2] = o[3] = 0; }
}
static int address(int i, int n, int mode, int *border)
{
    switch (mode) {
    case 0: { int m = i % n; return m < 0 ? m + n : m; }
    case 1: { int p = 2 * n, m = i % p; if (m < 0) m += p; return m < n ? m : p - 1 - m; }
    case 4: if (i < 0 || i >= n) { *border = 1; return 0; } return i;
    default: return i < 0 ? 0 : i >= n ? n - 1 : i;
    }
}
static int shadow_fail(int op, float tex, float ref)     /* the compare function with texel on the left; true = result 0 */
{
    switch (op) { case 0: return 1; case 1: return 0; case 2: return tex < ref; case 3: return tex == ref; case 4: return tex <= ref; case 5: return tex > ref; case 6: return tex != ref; default: return tex >= ref; }
}
static void fetch(gen9_sim *s, const surf *f, const samp *m, int face, int lod, float u, float v, int linear, int cmp, float ref, float o[4])
{
    int w = f->w >> lod, h = f->h >> lod, tx = (int)bits(m->d[3], 8, 6), ty = (int)bits(m->d[3], 5, 3);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int unn = (int)bits(m->d[3], 10, 10);
    float x = unn ? u : u * (float)w, y = unn ? v : v * (float)h;
    if (!(x == x)) x = 0;
    if (!(y == y)) y = 0;
    x = fminf(fmaxf(x, -1e7f), 1e7f); y = fminf(fmaxf(y, -1e7f), 1e7f);
    float a = 0, b = 0;
    if (linear) { x = floorf((x - 0.5f) * 256.0f + 0.5f) / 256.0f; y = floorf((y - 0.5f) * 256.0f + 0.5f) / 256.0f; }     /* 8 bits of subtexel precision */
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    if (linear) { a = x - (float)x0; b = y - (float)y0; }
    o[0] = o[1] = o[2] = o[3] = 0;
    for (int j = 0; j <= linear; j++) for (int i = 0; i <= linear; i++) {
        float t[4], wt = linear ? (i ? a : 1 - a) * (j ? b : 1 - b) : 1;
        int br = 0, xx = address(x0 + i, w, tx, &br), yy = address(y0 + j, h, ty, &br);
        if (br) memcpy(t, m->border, 16); else texel(s, f, face, lod, xx, yy, t);
        if (cmp >= 0) { t[0] = shadow_fail(cmp, t[0], ref) ? 0 : 1; }
        for (int c = 0; c < 4; c++) o[c] += wt * t[c];
    }
}
static int cube_face(gen9_sim *s, float x, float y, float z, float *u, float *v)
{
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), m = fmaxf(ax, fmaxf(ay, az));
    if (m != 0 && fabsf(m - 1) > 1e-3f) fail(s, "cube coordinate not normalised (major axis %g)", m);
    int f; float sc, tc;
    if (ax >= ay && ax >= az) { f = x < 0; sc = f ? z : -z; tc = -y; }
    else if (ay >= az) { f = 2 + (y < 0); sc = x; tc = y < 0 ? -z : z; }
    else { f = 4 + (z < 0); sc = z < 0 ? -x : x; tc = -y; }
    if (m == 0) m = 1;
    *u = 0.5f * (sc / m + 1); *v = 0.5f * (tc / m + 1);
    return f;
}
/* one sampler message for n lanes; arg[k][lane]: the parameters as raw bits */
static void sampler(gen9_sim *s, int msg, u32 surf_off, u32 samp_ptr, int n, u32 en, u32 arg[11][16], u32 out[4][16])
{
    state *S = s->priv;
    surf f; samp m;
    memset(&m, 0, sizeof m);
    load_surf(s, surf_off, &f);
    s->sampler_msgs++; s->msg_seen[msg & 63] = 1;
    memset(out, 0, sizeof(u32) * 4 * 16);
    if (f.type == 7) return;                         /* null surface: zeros */
    for (int i = 0; i < S->ndirty; i++) if (S->dirty[i] == (u32)f.base) fail(s, "surface %llx is sampled after being drawn to without a render cache flush and texture cache invalidate", (unsigned long long)f.base);
    if (msg == 7) {                                  /* ld: u, v, lod (integers) */
        for (int l = 0; l < n; l++) {
            if (!(en & (1u << l))) continue;
            i32 u = (i32)arg[0][l], v = (i32)arg[1][l], lod = (i32)arg[2][l];
            if (f.type == 4) {                       /* buffer: number of entries - 1 in width (7 bits), height (14), depth */
                u64 cnt = (u64)(bits(f.d[2], 6, 0) | bits(f.d[2], 29, 16) << 7 | bits(f.d[3], 31, 21) << 21) + 1;
                if (f.fmt != 0) fail(s, "buffer format %x", f.fmt);
                if (u < 0 || (u64)u >= cnt) continue;
                for (int c = 0; c < 4; c++) out[c][l] = rd32(s, f.base + (u64)u * f.pitch + (u64)c * 4);
                continue;
            }
            float o[4];
            if (lod < 0 || lod >= f.mips) continue;
            int w = f.w >> lod, h = f.h >> lod;
            if (u < 0 || v < 0 || u >= (w < 1 ? 1 : w) || v >= (h < 1 ? 1 : h)) continue;
            texel(s, &f, 0, lod, u, v, o);
            for (int c = 0; c < 4; c++) out[c][l] = asu(o[c]);
        }
        if (f.type == 4) return;
        goto swizzle;
    }
    if (msg == 10) {                                 /* resinfo */
        for (int l = 0; l < n; l++) {
            i32 lod = (i32)arg[0][l];
            int ok = lod >= 0 && lod < f.mips;
            out[0][l] = ok ? (u32)(f.w >> lod ? f.w >> lod : 1) : 0; out[1][l] = ok ? (u32)(f.h >> lod ? f.h >> lod : 1) : 0; out[2][l] = f.cube ? (u32)f.depth : 0; out[3][l] = (u32)f.mips;
        }
        return;
    }
    if (samp_ptr & 15) fail(s, "sampler state pointer %x", samp_ptr);
    rdn(s, DYNB(s) + samp_ptr, m.d, 16);
    if (s->on_struct) s->on_struct("SAMPLER_STATE", m.d, 16);
    if (m.d[2] & 63) fail(s, "border colour pointer %x", m.d[2]);
    if (m.d[2] >> 24) fail(s, "border colour pointer %x has more than 24 bits", m.d[2]);
    rdn(s, DYNB(s) + (m.d[2] & 0xFFFFC0u), m.border, 16);
    int cmp = -1, minl = (int)bits(m.d[0], 16, 14), magl = (int)bits(m.d[0], 19, 17), mipf = (int)bits(m.d[0], 21, 20);
    if (bits(m.d[0], 31, 31)) return;
    float bias = (float)((i32)(bits(m.d[0], 13, 1) << 19) >> 19) / 256.0f, maxlod = (float)bits(m.d[1], 19, 8) / 256.0f, minlod = (float)bits(m.d[1], 31, 20) / 256.0f;
    int k = 0, kref = -1, kb = -1, kl = -1, ku, kv, kr;
    int is_d = msg == 4 || msg == 20;
    if (msg == 3 || msg == 5 || msg == 6 || msg == 20) { kref = k++; cmp = (int)bits(m.d[1], 3, 1); }
    if (msg == 1 || msg == 5) kb = k++;
    if (msg == 2 || msg == 6) kl = k++;
    if (msg > 6 && msg != 20) { fail(s, "sampler message %d not modelled", msg); return; }
    if (is_d) { ku = k; kv = k + 3; kr = k + 6; } else { ku = k; kv = k + 1; kr = k + 2; }
    float W = (float)f.w, H = (float)f.h;
    int unn = (int)bits(m.d[3], 10, 10);
    if (unn) { W = H = 1; if (mipf) fail(s, "unnormalised coordinates with a mip filter"); if (f.cube) fail(s, "unnormalised cube"); }
    for (int q = 0; q < n; q += 4) {
        if (!(en >> q & 15)) continue;
        float su[4], sv[4]; int face[4];
        for (int l = 0; l < 4; l++) {
            su[l] = asf(arg[ku][q + l]); sv[l] = asf(arg[kv][q + l]); face[l] = 0;
            if (f.cube) face[l] = cube_face(s, su[l], sv[l], asf(arg[kr][q + l]), &su[l], &sv[l]);
        }
        for (int l = 0; l < 4; l++) {
            if (!(en & (1u << (q + l)))) continue;
            float lod = 0;
            if (kl >= 0) lod = asf(arg[kl][q + l]);
            else {
                float ax, ay, bx, by;
                if (is_d) { ax = asf(arg[ku + 1][q + l]) * W; bx = asf(arg[ku + 2][q + l]) * W; ay = asf(arg[kv + 1][q + l]) * H; by = asf(arg[kv + 2][q + l]) * H; }
                else if (f.cube && (face[0] != face[1] || face[0] != face[2])) {
                    /* across an edge: project the neighbours on the first pixel's face */
                    float c0[3], fu[3], fv[3]; int axis = face[0] / 2;
                    for (int i = 0; i < 3; i++) {
                        c0[0] = asf(arg[ku][q + i]); c0[1] = asf(arg[kv][q + i]); c0[2] = asf(arg[kr][q + i]);
                        float ma = fmaxf(fabsf(c0[axis]), 1e-20f);
                        fu[i] = 0.5f * c0[axis == 0 ? 2 : 0] / ma; fv[i] = 0.5f * c0[axis == 1 ? 2 : 1] / ma;
                    }
                    ax = (fu[1] - fu[0]) * W; bx = (fu[2] - fu[0]) * W; ay = (fv[1] - fv[0]) * H; by = (fv[2] - fv[0]) * H;
                } else { ax = (su[1] - su[0]) * W; bx = (su[2] - su[0]) * W; ay = (sv[1] - sv[0]) * H; by = (sv[2] - sv[0]) * H; }
                float r = fmaxf(ax * ax + ay * ay, bx * bx + by * by);
                lod = r > 1e-20f ? 0.5f * log2f(r) : -33;
                if (!(lod == lod)) lod = 0;
                if (kb >= 0) lod += asf(arg[kb][q + l]);
            }
            lod = fminf(fmaxf(lod + bias, minlod), maxlod);
            int mag = lod <= 0, lin = mag ? magl : minl;
            if (lin > 1) { fail(s, "anisotropic filter"); lin = 1; }
            float ref = kref >= 0 ? asf(arg[kref][q + l]) : 0, o[4], o2[4];
            float top = (float)(f.mips - 1), L = fminf(fmaxf(lod, 0), top);
            if (mipf == 3 && !mag) {
                int l0 = (int)floorf(L); float fr = floorf((L - (float)l0) * 256.0f) / 256.0f;
                fetch(s, &f, &m, face[l], l0, su[l], sv[l], lin, cmp, ref, o);
                if (fr > 0 && l0 < f.mips - 1) { fetch(s, &f, &m, face[l], l0 + 1, su[l], sv[l], lin, cmp, ref, o2); for (int c = 0; c < 4; c++) o[c] += fr * (o2[c] - o[c]); }
            } else fetch(s, &f, &m, face[l], mipf && !mag ? (int)floorf(L + 0.5f) : 0, su[l], sv[l], lin, cmp, ref, o);
            for (int c = 0; c < 4; c++) out[c][q + l] = asu(o[c]);
        }
    }
    if (cmp >= 0) return;                            /* the comparison result comes back in red */
swizzle:
    for (int l = 0; l < n; l++) {
        u32 t[4] = { out[0][l], out[1][l], out[2][l], out[3][l] };
        for (int c = 0; c < 4; c++) {
            int sel = (int)bits(f.d[7], 27 - 3 * c, 25 - 3 * c);
            out[c][l] = sel == 0 ? 0 : sel == 1 ? asu(1.0f) : sel >= 4 ? t[sel - 4] : (fail(s, "shader channel select %d", sel), 0u);
        }
    }
}

/* ==== the execution unit (vol. 7 "EU Overview", "Instruction Set Reference") ==== */
typedef struct thread {
    u8 g[128 * 32]; u32 f[2];
    u32 dmask;                                       /* channels that exist */
    u32 bt, ss; int nbt;                             /* binding table, sampler state */
    u64 scratch; int per_thread, tid;
    int is_ps;
    /* outputs */
    vue *out[8]; u32 urb_h[8];
    struct { u32 en; u32 c[4][16]; float z[16]; int has_z, bti, rt; } rt[8]; int nrt, done;
} thread;
enum { T_UD, T_D, T_UW, T_W, T_UB, T_B, T_DF, T_F, T_UQ, T_Q, T_HF };
static int tsize(int t) { static const int z[11] = { 4, 4, 2, 2, 1, 1, 8, 4, 8, 8, 2 }; return t < 11 ? z[t] : 4; }
typedef union { i64 i; double f; } val;

static val load(gen9_sim *s, const u8 *p, int t, int neg, int abs_)
{
    val v; v.i = 0;
    switch (t) {
    case T_UD: { u32 x; memcpy(&x, p, 4); v.i = x; break; }
    case T_D: { i32 x; memcpy(&x, p, 4); v.i = x; break; }
    case T_UW: { u16 x; memcpy(&x, p, 2); v.i = x; break; }
    case T_W: { int16_t x; memcpy(&x, p, 2); v.i = x; break; }
    case T_F: { float x; memcpy(&x, p, 4); if (fabsf(x) < 1.17549435e-38f) x = copysignf(0, x); v.f = x; if (abs_) v.f = fabs(v.f); if (neg) v.f = -v.f; return v; }     /* denormals are flushed */
    default: fail(s, "source type %d not modelled", t); return v;
    }
    if (abs_ && v.i < 0) v.i = -v.i;
    if (neg) v.i = -v.i;
    return v;
}
static void store(gen9_sim *s, u8 *p, int t, val v, int from_f, int sat)
{
    if (t == T_F) {
        float x = from_f ? (float)v.f : (float)v.i;
        if (sat) x = x > 0 ? (x < 1 ? x : 1) : 0;       /* NaN -> 0 */
        if (fabsf(x) < 1.17549435e-38f) x = copysignf(0, x);
        memcpy(p, &x, 4); return;
    }
    i64 i = v.i;
    if (from_f) {
        double lo = t == T_UD || t == T_UW ? 0 : t == T_D ? -2147483648.0 : -32768.0, hi = t == T_UD ? 4294967295.0 : t == T_D ? 2147483647.0 : t == T_UW ? 65535.0 : 32767.0;
        i = v.f != v.f ? 0 : v.f <= lo ? (i64)lo : v.f >= hi ? (i64)hi : (i64)trunc(v.f);
    }
    if (sat) fail(s, "integer saturation not modelled");
    if (tsize(t) == 4) { u32 x = (u32)i; memcpy(p, &x, 4); } else if (tsize(t) == 2) { u16 x = (u16)i; memcpy(p, &x, 2); } else fail(s, "destination type %d not modelled", t);
}

typedef struct { int file, type, reg, sub, vs, w, hs, neg, abs_; u32 imm; } opnd;
static u8 nullreg[128];
/* the bytes channel ch of a source region reads */
static const u8 *region(gen9_sim *s, thread *t, const opnd *o, int ch, int n)
{
    int z = tsize(o->type), row = ch / o->w, col = ch % o->w, off = o->sub + (row * o->vs + col * o->hs) * z;
    if (o->file == 0) {
        if (o->reg == 0) return nullreg;
        if ((o->reg & 0xF0) == 0x30) return (u8 *)&t->f[o->reg & 1] + off;
        fail(s, "source ARF %02x not modelled", o->reg); return nullreg;
    }
    if (ch == 0) {
        int last = o->sub + (((n - 1) / o->w) * o->vs + (o->w - 1) * o->hs) * z + z - 1;
        if (n < o->w) fail(s, "region <%d;%d,%d> wider than the %d channels", o->vs, o->w, o->hs, n);
        if (last / 32 > 1) fail(s, "source region spans more than two registers");
        if (o->w == 1 && o->hs) fail(s, "region width 1 with a horizontal stride");
        if (o->sub % z) fail(s, "misaligned subregister");
    }
    int a = o->reg * 32 + off;
    if (a + z > 128 * 32) { fail(s, "register region past r127"); return nullreg; }
    return t->g + a;
}
static opnd src_op(const u32 *q, int k)
{
    opnd o; memset(&o, 0, sizeof o);
    u32 d = k ? q[3] : q[2];
    o.file = (int)(k ? bits(q[2], 26, 25) : bits(q[1], 10, 9)); o.type = (int)(k ? bits(q[2], 30, 27) : bits(q[1], 14, 11));
    if (o.file == 3) { o.imm = q[3]; return o; }
    static const int st[16] = { 0, 1, 2, 4, 8, 16, 32, 0, 0, 0, 0, 0, 0, 0, 0, -1 };
    o.sub = (int)bits(d, 4, 0); o.reg = (int)bits(d, 12, 5); o.abs_ = (int)bits(d, 13, 13); o.neg = (int)bits(d, 14, 14);
    o.hs = st[bits(d, 17, 16)]; o.w = 1 << bits(d, 20, 18); o.vs = st[bits(d, 24, 21)];
    return o;
}
static val get(gen9_sim *s, thread *t, const opnd *o, int ch, int n)
{
    if (o->file == 3) {
        if (o->type == 6) { val v; v.i = (i32)(o->imm << (28 - 4 * (ch & 7))) >> 28; return v; }     /* :v - eight signed nibbles */
        return load(s, (const u8 *)&o->imm, o->type, 0, 0);
    }
    return load(s, region(s, t, o, ch, n), o->type, o->neg, o->abs_);
}
static int cond(int c, int isf, val a, val b)
{
    if (isf) switch (c) { case 1: return a.f == b.f; case 2: return a.f != b.f; case 3: return a.f > b.f; case 4: return a.f >= b.f; case 5: return a.f < b.f; default: return a.f <= b.f; }
    switch (c) { case 1: return a.i == b.i; case 2: return a.i != b.i; case 3: return a.i > b.i; case 4: return a.i >= b.i; case 5: return a.i < b.i; default: return a.i <= b.i; }
}

static void send(gen9_sim *s, thread *t, const u32 *q, u32 en, int exec, int sfid)
{
    u32 desc = q[3] & 0x1FFFFFFF; int eot = (int)(q[3] >> 31), mlen = (int)bits(desc, 28, 25), rlen = (int)bits(desc, 24, 20), hdr = (int)bits(desc, 19, 19);
    int src = (int)bits(q[2], 12, 5), dst = (int)bits(q[1], 28, 21), dfile = (int)bits(q[1], 4, 3);
    if (bits(q[2], 26, 25) != 3) { fail(s, "send with a register descriptor"); return; }
    if (!mlen || src + mlen > 128) { fail(s, "send payload r%d, %d registers", src, mlen); return; }
    if (eot && src < 112) fail(s, "the end-of-thread message starts in r%d (must be r112..r127)", src);
    if (rlen && (dfile != 1 || dst + rlen > 128)) { fail(s, "send response r%d, %d registers", dst, rlen); return; }
    if (rlen && dst + rlen > 127) fail(s, "a response into r127");
    const u8 *p = t->g + src * 32; u8 *d = t->g + dst * 32;
    state *S = s->priv;
    u64 ssb = (S->sba[4] & ~0xFFFu) | (u64)S->sba[5] << 32;
    if (sfid == 2) {
        int bti = (int)bits(desc, 7, 0), si = (int)bits(desc, 11, 8), msg = (int)bits(desc, 16, 12), simd = (int)bits(desc, 18, 17), n = simd == 2 ? 16 : 8, P = n / 8;
        if (simd != 1 && simd != 2) { fail(s, "sampler SIMD mode %d", simd); return; }
        if (n != exec) fail(s, "SIMD%d sampler message from a SIMD%d instruction", n, exec);
        if (hdr) fail(s, "sampler header not modelled");
        if (rlen != 4 * P) fail(s, "sampler response length %d", rlen);
        if (mlen > 11) fail(s, "sampler message of %d registers", mlen);
        if (mlen % P) fail(s, "sampler message length %d in SIMD%d", mlen, n);
        if (bti >= t->nbt) fail(s, "binding table index %d of %d", bti, t->nbt);
        static const int minp[21] = { 1, 2, 2, 2, 4, 3, 3, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5 };
        if (msg > 20 || mlen / P < minp[msg]) fail(s, "sampler message %d with %d parameters", msg, mlen / P);
        u32 arg[11][16], out[4][16];
        memset(arg, 0, sizeof arg);
        for (int k = 0; k < mlen / P && k < 11; k++) memcpy(arg[k], p + k * P * 32, (size_t)n * 4);
        sampler(s, msg, rd32(s, ssb + t->bt + (u32)bti * 4), t->ss + (u32)si * 16, n, en, arg, out);
        for (int k = 0; k < 4; k++) for (int l = 0; l < n; l++) if (en & (1u << l)) memcpy(d + k * P * 32 + l * 4, &out[k][l], 4);
        return;
    }
    if (sfid == 6) {                                 /* URB: SIMD8 write (vol. 7 "URB SIMD8 Write Message") */
        int op = (int)bits(desc, 3, 0), off = (int)bits(desc, 14, 4), n = mlen - 1;
        if (op != 7 || !hdr) { fail(s, "URB message %x", desc); return; }
        if (bits(desc, 15, 15) || bits(desc, 17, 17)) { fail(s, "URB write with masks or per-slot offsets not modelled"); return; }
        for (int l = 0; l < 8; l++) {
            if (!(en & (1u << l)) || !t->out[l]) continue;
            u32 h; memcpy(&h, p + l * 4, 4);
            if (h != t->urb_h[l]) fail(s, "URB write to handle %x, the channel's is %x", h, t->urb_h[l]);
            for (int k = 0; k < n; k++) {
                int slot = off + k / 4;
                if (slot >= MAXATT) { fail(s, "URB write to slot %d", slot); break; }
                memcpy(&t->out[l]->slot[slot][k % 4], p + 32 + k * 32 + l * 4, 4);
            }
        }
        if (eot) t->done = 1;
        return;
    }
    if (sfid == 5) {                                 /* render target write (vol. 7 "Render Target Write") */
        int bti = (int)bits(desc, 7, 0), mc = (int)bits(desc, 10, 8), last = (int)bits(desc, 12, 12), type = (int)bits(desc, 17, 14), n = mc == 0 ? 16 : 8, P = n / 8;
        if (type != 12 || (mc != 0 && mc != 4)) { fail(s, "render cache message %x", desc); return; }
        if (n != exec) fail(s, "SIMD%d render target write from a SIMD%d instruction", n, exec);
        if (eot != last) fail(s, "last render target bit %d with end of thread %d", last, eot);
        if (t->nrt == 8) { fail(s, "too many render target writes"); return; }
        if (bti >= t->nbt) fail(s, "render target index %d of %d", bti, t->nbt);
        const u8 *c = p + (hdr ? 64 : 0);
        int data = mlen - (hdr ? 2 : 0);
        u32 mask = en, rt = 0;
        if (hdr) { u16 pm; memcpy(&pm, p + 32 + 28, 2); mask &= pm; memcpy(&rt, p + 8, 4); rt &= 7; } else mask &= t->dmask;
        int wantz = (int)bits(PK(s, P_PSX)[1], 27, 26) != 0;
        if (data != 4 * P + (wantz ? P : 0)) fail(s, "render target payload of %d registers", data);
        t->rt[t->nrt].en = mask; t->rt[t->nrt].bti = bti; t->rt[t->nrt].rt = (int)rt; t->rt[t->nrt].has_z = wantz;
        for (int k = 0; k < 4; k++) memcpy(t->rt[t->nrt].c[k], c + k * P * 32, (size_t)n * 4);
        if (wantz) memcpy(t->rt[t->nrt].z, c + 4 * P * 32, (size_t)n * 4);
        t->nrt++;
        if (eot) t->done = 1;
        return;
    }
    if (sfid == 10) {                                /* scratch block read / write (vol. 7 "Scratch Block") */
        if (!bits(desc, 18, 18) || !hdr) { fail(s, "data cache message %x not modelled", desc); return; }
        int wr = (int)bits(desc, 17, 17), n = 1 << bits(desc, 13, 12), off = (int)bits(desc, 11, 0);
        u32 r5; memcpy(&r5, p + 20, 4);
        u64 a = S ? (u64)(r5 & ~1023u) + (u64)off * 32 : 0;
        if ((off + n) * 32 > t->per_thread) fail(s, "scratch offset %d of %d bytes", off * 32, t->per_thread);
        if ((u64)(r5 & ~1023u) != t->scratch) fail(s, "scratch pointer %x in the header", r5);
        s->scratch_msgs++;
        for (int k = 0; k < n; k++) for (int l = 0; l < 8; l++) {
            u8 *m = at(s, a + (u64)k * 32 + (u64)l * 4, wr);
            if (wr) memcpy(m, p + 32 + k * 32 + l * 4, 4); else memcpy(d + k * 32 + l * 4, m, 4);
        }
        return;
    }
    fail(s, "message to shared function %d", sfid);
}

/* run a kernel: per-channel instruction pointers, as the manual describes branches */
static void run(gen9_sim *s, thread *t, u64 ksp, int simd)
{
    i32 ip[16]; u8 broke[16]; i32 pc = 0;
    u32 code[64][4]; i32 cached = -1;
    i64 steps = 0, limit = s->inst_limit ? s->inst_limit : 20000000;
    for (int c = 0; c < 16; c++) { ip[c] = (c < simd && (t->dmask >> 16 & (1u << c))) ? 0 : -1; broke[c] = 0; }
    t->dmask &= 0xFFFF; t->done = 0; t->nrt = 0;
    while (!t->done) {
        if (pc < 0 || pc > 65536) { fail(s, "instruction pointer %d", pc); return; }
        if (++steps > limit) { s->hung = 1; fail(s, "a thread runs forever"); return; }
        if (pc / 64 != cached) { cached = pc / 64; rdn(s, ksp + (u64)cached * 1024, code, 1024); }
        const u32 *q = code[pc % 64];
        int op = (int)bits(q[0], 6, 0), a16 = (int)bits(q[0], 8, 8), qtr = (int)bits(q[0], 13, 12), exec = 1 << bits(q[0], 23, 21), cm = (int)bits(q[0], 27, 24), sat = (int)bits(q[0], 31, 31);
        int fs = (int)bits(q[1], 0, 0), fr = (int)bits(q[1], 1, 1), nomask = (int)bits(q[1], 2, 2), pred = (int)bits(q[0], 19, 16), pinv = (int)bits(q[0], 20, 20);
        s->eu_insts++; s->used_ops[op >> 5] |= 1u << (op & 31);
        if (bits(q[0], 7, 7) || bits(q[0], 29, 29) || bits(q[0], 30, 30)) { fail(s, "compacted or debug instruction at %d", pc); return; }
        if (pred > 1) { fail(s, "predicate control %d not modelled", pred); return; }
        int first = qtr * 8;
        if (first + exec > 16) { fail(s, "channels %d..%d", first, first + exec); return; }
        if (exec > simd && !nomask) fail(s, "SIMD%d instruction in a SIMD%d kernel", exec, simd);
        u32 flag = t->f[fr] >> (16 * fs), chan = 0, live = 0;
        for (int c = 0; c < exec; c++) if (first + c < 16 && ip[first + c] == pc && !broke[first + c]) chan |= 1u << c;
        for (int c = 0; c < 16; c++) if (ip[c] == pc && !broke[c]) live |= 1u << c;
        if (nomask) chan = (u32)((1ull << exec) - 1);
        u32 en = chan;
        if (pred && op != 2) en &= pinv ? ~(flag >> first) : flag >> first;
        i32 jip = (i32)q[3], uip = (i32)q[2], next = pc + 1;
        if (op == 34 || op == 36 || op == 37 || op == 39 || op == 40) {
            if (nomask) fail(s, "flow control without mask");
            if ((op != 37 && op != 39 && (uip % 16 || uip <= 0)) || jip % 16 || !jip) fail(s, "jump distances %d %d at %d", jip, uip, pc);
            if (exec != simd) fail(s, "flow control of SIMD%d in a SIMD%d kernel", exec, simd);
            jip /= 16; uip /= 16;
            int none = 1;
            for (int c = 0; c < simd; c++) {
                int on = ip[c] == pc && !broke[c];
                if (op == 39 && broke[c] && ip[c] == pc) { broke[c] = 0; ip[c] = pc + 1; continue; }      /* left the loop */
                if (!on) continue;
                int e = (en >> c) & 1;
                if (op == 34) ip[c] = e ? pc + 1 : pc + jip;
                else if (op == 36) ip[c] = pc + jip;
                else if (op == 37) ip[c] = pc + 1;
                else if (op == 39) ip[c] = e ? pc + jip : pc + 1;
                else if (e) { ip[c] = pc + uip; broke[c] = 1; } else ip[c] = pc + 1;
            }
            if (op == 40) { u32 w[4]; rdn(s, ksp + (u64)(pc + uip) * 16, w, 16); if (bits(w[0], 6, 0) != 39) fail(s, "BREAK's UIP is not at a WHILE"); }
            if (op == 34) { u32 w[4]; rdn(s, ksp + (u64)(pc + uip) * 16, w, 16); if (bits(w[0], 6, 0) != 37) fail(s, "IF's UIP is not at an ENDIF"); }
            for (int c = 0; c < simd; c++) if (ip[c] == pc + 1 && !broke[c]) none = 0;
            if (op == 39) { int back = 0; for (int c = 0; c < simd; c++) if (ip[c] == pc + jip && jip < 0) back = 1; if (back) next = pc + jip; }
            else if (none) next = pc + jip;
            /* nobody may wait at an instruction that was jumped over */
            if (next > pc) for (int c = 0; c < simd; c++) if (ip[c] > pc && ip[c] < next) fail(s, "a jump at %d to %d skips channel %d waiting at %d", pc, next, c, ip[c]);
            pc = next;
            continue;
        }
        /* everything else goes to the next instruction */
        if (op == 49 || op == 50) {
            if (!(q[3] >> 31) || en || 1) send(s, t, q, en, exec, cm);
            if (t->done) return;
        } else if (op == 91) {                       /* mad: three sources, align16 */
            if (!a16) { fail(s, "align1 three-source instruction"); return; }
            u64 w = q[2] | (u64)q[3] << 32;
            int st = (int)bits(q[1], 13, 11), dt = (int)bits(q[1], 16, 14), dr = (int)bits(q[1], 31, 24);
            if (st || dt) fail(s, "mad of types %d %d", st, dt);
            if (bits(q[1], 20, 17) != 15) fail(s, "mad writemask");
            float r[16];
            for (int c = 0; c < exec; c++) {
                float v[3];
                for (int k = 0; k < 3; k++) {
                    u32 f = (u32)(w >> (21 * k)); int rep = (int)bits(f, 0, 0), sw = (int)bits(f, 8, 1), sub = (int)bits(f, 11, 9), rg = (int)bits(f, 19, 12);
                    if (!rep && (sub || sw != 0xE4)) fail(s, "mad source region");
                    int a = rg * 32 + (rep ? sub * 4 : c * 4);
                    if (a + 4 > 4096) { fail(s, "mad source past r127"); return; }
                    float x; memcpy(&x, t->g + a, 4);
                    if (bits(q[1], 5 + 2 * k, 5 + 2 * k)) x = fabsf(x);
                    if (bits(q[1], 6 + 2 * k, 6 + 2 * k)) x = -x;
                    v[k] = x;
                }
                r[c] = v[0] + v[1] * v[2];
                if (sat) r[c] = clamp01(r[c]);
            }
            if (dr * 32 + exec * 4 > 4096) { fail(s, "mad destination"); return; }
            for (int c = 0; c < exec; c++) if (en & (1u << c)) memcpy(t->g + dr * 32 + c * 4, &r[c], 4);
        } else {
            if (a16) { fail(s, "align16 instruction %d", op); return; }
            opnd a = src_op(q, 0), b = src_op(q, 1);
            int two = op != 1 && op != 4 && op != 67 && op != 69 && op != 70 && op != 71;
            int dfile = (int)bits(q[1], 4, 3), dt = (int)bits(q[1], 8, 5), dsub = (int)bits(q[1], 20, 16), dreg = (int)bits(q[1], 28, 21), dhs = (int)bits(q[1], 30, 29);
            int dstep = dhs ? 1 << (dhs - 1) : 0, isf = a.type == T_F, dz = tsize(dt);
            if (bits(q[1], 31, 31)) { fail(s, "indirect destination"); return; }
            if (a.file == 3 && two) { fail(s, "immediate in src0 of opcode %d", op); return; }
            if (!dstep) fail(s, "destination stride 0");
            if (two && op != 56 && (b.type == T_F) != isf && !(b.file == 3 && b.type == 6)) fail(s, "mixed float and integer sources (opcode %d)", op);
            if (dsub % dz) fail(s, "misaligned destination");
            if (dfile == 1 && (dsub + ((exec - 1) * dstep + 1) * dz - 1) / 32 > 1) fail(s, "destination spans more than two registers");
            if (isf && dfile == 1 && exec > 1 && dz * dstep < tsize(a.type)) fail(s, "destination stride narrower than the execution type");
            u8 res[16][8]; u32 nf = 0;
            for (int c = 0; c < exec; c++) {
                val x = { 0 }, y = { 0 }, r = { 0 };
                int rf = isf;
                if (op == 90) {                      /* pln: src0 a plane (p, q, -, s), src1 the barycentrics: u in the first, v in the second register of each 8 */
                    if (a.w != 1 || a.vs || a.sub % 16) fail(s, "pln source 0");
                    if (b.sub || b.file != 1 || a.file != 1) fail(s, "pln source 1");
                    float pl[4], u, v; memcpy(pl, t->g + a.reg * 32 + a.sub, 16);
                    int br = b.reg + (c / 8) * 2;
                    if (br > 126) { fail(s, "pln past r127"); return; }
                    memcpy(&u, t->g + br * 32 + (c % 8) * 4, 4); memcpy(&v, t->g + br * 32 + 32 + (c % 8) * 4, 4);
                    r.f = (float)(pl[0] * u + pl[1] * v + pl[3]);
                    store(s, res[c], dt, r, 1, sat);
                    continue;
                }
                x = get(s, t, &a, c, exec);
                if (two && !(op == 56 && b.file == 0)) y = get(s, t, &b, c, exec);
                switch (op) {
                case 1: r = x; break;
                case 2: if (cm) { int k = cond(cm, isf, x, y); if (isf && x.f != x.f) k = 0; if (isf && y.f != y.f) k = 1; r = k ? x : y; }           /* min/max: a NaN loses */
                        else r = ((flag >> (first + c)) & 1) != (u32)pinv ? x : y;
                        if (!cm && !pred) fail(s, "sel without a predicate");
                        break;
                case 4: r.i = ~x.i; break;
                case 5: r.i = x.i & y.i; break;
                case 6: r.i = x.i | y.i; break;
                case 7: r.i = x.i ^ y.i; break;
                case 8: r.i = (i64)((u64)(u32)x.i >> (y.i & 31)); break;
                case 9: r.i = (i64)((u64)(u32)x.i << (y.i & 31)); break;
                case 12: r.i = x.i >> (y.i & 31); break;
                case 16: { int k = cond(cm, isf, x, y); nf |= (u32)k << c; u32 m = k ? ~0u : 0; memcpy(res[c], &m, 4); continue; }
                case 64: if (isf) r.f = (float)x.f + (float)y.f; else r.i = x.i + y.i; if (isf) r.f = (float)r.f; break;
                case 65: if (isf) r.f = (float)((float)x.f * (float)y.f); else r.i = x.i * y.i; break;
                case 67: r.f = x.f - floor(x.f); break;
                case 69: r.f = floor(x.f); break;
                case 70: r.f = nearbyint(x.f); break;
                case 71: r.f = trunc(x.f); break;
                case 56:
                    if (exec > 8 && (cm == 11 || cm == 12 || cm == 13)) fail(s, "integer division wider than 8");
                    if (a.file == 3 || b.file == 3) fail(s, "math with an immediate");
                    switch (cm) {
                    case 1: r.f = (float)(1.0f / (float)x.f); break;
                    case 2: r.f = log2f((float)x.f); break;
                    case 3: r.f = exp2f((float)x.f); break;
                    case 4: r.f = sqrtf((float)x.f); break;
                    case 5: r.f = 1.0f / sqrtf((float)x.f); break;
                    case 6: r.f = sinf((float)x.f); break;
                    case 7: r.f = cosf((float)x.f); break;
                    case 9: r.f = (float)x.f / (float)y.f; break;
                    case 10: r.f = powf((float)x.f, (float)y.f); break;
                    case 12: r.i = y.i ? x.i / y.i : (x.i < 0 ? -2147483647LL - 1 : 2147483647LL); break;
                    case 13: r.i = y.i ? x.i % y.i : 0; break;
                    default: fail(s, "math function %d", cm);
                    }
                    break;
                default: fail(s, "EU opcode %d at %d not known", op, pc); return;
                }
                if (op >= 4 && op <= 12 && isf) fail(s, "logic instruction on floats");
                store(s, res[c], dt, r, rf, sat);
            }
            if (cm && op == 16) { u32 m = en << first; u32 old = t->f[fr] >> (16 * fs) & 0xFFFF; old = (old & ~m) | ((nf << first) & m); t->f[fr] = (t->f[fr] & ~(0xFFFFu << (16 * fs))) | old << (16 * fs); }
            else if (cm && op != 2 && op != 56) fail(s, "conditional modifier on opcode %d", op);
            for (int c = 0; c < exec; c++) {
                if (!(en & (1u << c)) && !(op == 2 && (chan & (1u << c)))) continue;
                int o = dsub + c * dstep * dz;
                if (dfile == 1) { if (dreg * 32 + o + dz > 4096) { fail(s, "destination past r127"); return; } memcpy(t->g + dreg * 32 + o, res[c], (size_t)dz); }
                else if (dfile == 0 && (dreg & 0xF0) == 0x30) memcpy((u8 *)&t->f[dreg & 1] + o, res[c], (size_t)dz);
                else if (dfile == 0 && dreg == 0) { }
                else { fail(s, "destination file %d register %d", dfile, dreg); return; }
            }
        }
        for (int c = 0; c < 16; c++) if (live & (1u << c)) ip[c] = pc + 1;
        pc++;
    }
}

/* ==== the pipeline ======================================================= */
static void rd_bt(gen9_sim *s, thread *t, u32 btptr, u32 entries, u32 samplers) { state *S = s->priv; (void)S; t->bt = btptr & 0xFFE0; t->nbt = (int)entries; t->ss = samplers; if (samplers & 31) fail(s, "sampler state pointer %x", samplers); if (btptr & ~0xFFE0u) fail(s, "binding table pointer %x", btptr); }
static int load_const(gen9_sim *s, const u32 *pk, u8 *g, int at_)        /* push constants, in buffer order; returns registers */
{
    int n = 0;
    u32 len[4] = { bits(pk[1], 15, 0), bits(pk[1], 31, 16), bits(pk[2], 15, 0), bits(pk[2], 31, 16) };
    if (len[0] && !len[3]) fail(s, "push constant buffer 0 without buffer 3");
    for (int k = 0; k < 4; k++) {
        u64 a = pk[3 + 2 * k] | (u64)pk[4 + 2 * k] << 32;
        if (len[k] > 64) { fail(s, "%u registers of push constants", len[k]); return n; }
        if (len[k]) rdn(s, a & ~31ull, g + (at_ + n) * 32, (int)len[k] * 32);
        n += (int)len[k];
    }
    if (n > 64) fail(s, "%d registers of push constants", n);
    return n;
}
static void setup_scratch(gen9_sim *s, thread *t, u32 dw, u32 hi, int tid)
{
    t->per_thread = 0; t->scratch = 0;
    u64 base = (dw & ~1023u) | (u64)hi << 32;
    if (base) { t->per_thread = 1024 << bits(dw, 3, 0); t->scratch = base + (u64)t->per_thread * (u64)tid; }
    u32 r5 = (u32)t->scratch | (u32)(tid & 1023); (void)s;
    memcpy(t->g + 20, &r5, 4);
}

static void vertex_shade(gen9_sim *s, const u32 *index, int n, vue *out)
{
    state *S = s->priv;
    const u32 *vs = PK(s, P_VS);
    if (!(vs[7] & 1)) { fail(s, "3DPRIMITIVE without a vertex shader"); return; }
    if (!(vs[7] & 4)) fail(s, "the vertex shader is not SIMD8");
    int start = (int)bits(vs[6], 24, 20), rl = (int)bits(vs[6], 16, 11);
    if (rl * 2 > S->nve) fail(s, "the vertex shader reads %d elements of %d", rl * 2, S->nve);
    if (bits(vs[6], 9, 4)) fail(s, "vertex read offset");
    u32 ent = PK(s, P_URBVS)[1], size = bits(ent, 24, 16) + 1, num = bits(ent, 15, 0), st = bits(ent, 31, 25);
    if (num < 64 || (size < 9 && num % 8)) fail(s, "%u vertex URB entries of %u units", num, size);
    if (st * 8192ull + (u64)num * size * 64 > (u64)s->urb_kb * 1024) fail(s, "vertex URB entries pass the end of the %d KB URB", s->urb_kb);
    if (st * 8 < bits(PK(s, P_PCALLOCPS)[1], 20, 16) + bits(PK(s, P_PCALLOCPS)[1], 5, 0)) fail(s, "vertex URB overlaps the push constants");
    if (n > (int)num) { /* the hardware recycles entries; nothing to model */ }
    static thread T;
    for (int b = 0; b < n; b += 8) {
        thread *t = &T;
        int c = n - b < 8 ? n - b : 8;
        memset(t, 0, sizeof *t);
        memset(t->g, 0xAA, sizeof t->g);                /* nothing may rely on what registers held */
        memset(t->g, 0, 64);
        setup_scratch(s, t, vs[4], vs[5], b / 8 % 7);
        for (int l = 0; l < c; l++) { t->urb_h[l] = 0x400u + (u32)l * 16; memcpy(t->g + 32 + l * 4, &t->urb_h[l], 4); t->out[l] = &out[b + l]; for (int k = 0; k < MAXATT; k++) for (int e = 0; e < 4; e++) out[b + l].slot[k][e] = NAN; }
        int r = start + load_const(s, S->cur_vsc, t->g, start);
        for (int e = 0; e < rl * 2; e++, r += 4) {
            u32 d0 = S->ve[e][0], d1 = S->ve[e][1]; int fmt = (int)bits(d0, 24, 16), vb = (int)bits(d0, 31, 26);
            if (!bits(d0, 25, 25)) fail(s, "vertex element %d is not valid", e);
            const u32 *V = S->vb[vb < 33 ? vb : 0];
            u32 pitch = bits(V[0], 11, 0), sz = V[3];
            for (int l = 0; l < c; l++) {
                u32 raw[4] = { 0, 0, 0, asu(1.0f) };
                int need = 0;
                for (int k = 0; k < 4; k++) if (bits(d1, 30 - 4 * k, 28 - 4 * k) == 1) need = 1;
                if (need) {
                    int bytes = fmt == 0 ? 16 : fmt == 0xD8 ? 4 : 0;
                    if (!bytes) fail(s, "vertex format %x not modelled", fmt);
                    u64 o = (u64)index[b + l] * pitch + bits(d0, 11, 0);
                    if (vb >= 33 || !bits(V[0], 14, 14)) fail(s, "vertex buffer %d is not set", vb);
                    if (bits(V[0], 31, 26) != (u32)vb) fail(s, "vertex buffer index");
                    if (o + (u64)bytes > sz) { fail(s, "vertex %u outside its buffer of %u bytes", index[b + l], sz); continue; }
                    rdn(s, (V[1] | (u64)V[2] << 32) + o, raw, bytes);
                }
                for (int k = 0; k < 4; k++) {
                    int ctl = (int)bits(d1, 30 - 4 * k, 28 - 4 * k);
                    u32 v = ctl == 1 ? raw[k] : ctl == 2 ? 0 : ctl == 3 ? asu(1.0f) : (fail(s, "vertex component control %d", ctl), 0u);
                    if (r + k > 127) { fail(s, "vertex payload past r127"); return; }
                    memcpy(t->g + (r + k) * 32 + l * 4, &v, 4);
                }
            }
        }
        rd_bt(s, t, PK(s, P_BTVS)[1], bits(vs[3], 25, 18), PK(s, P_SSVS)[1]);
        t->dmask = (u32)((1 << c) - 1) << 16 | (u32)((1 << c) - 1);
        run(s, t, (vs[1] & ~63u) | (u64)vs[2] << 32, 8);
        s->vs_threads++;
        if (!t->done) return;
    }
}

typedef struct { float x, y, z, iw; const vue *v; } wv;
typedef struct { double a, b, c; } plane;             /* value = a * x + b * y + c at (x, y) */

static u32 rt_pack(const float *c) { u32 r = 0; static const int sh[4] = { 16, 8, 0, 24 }; for (int k = 0; k < 4; k++) r |= (u32)(clamp01(c[k]) * 255.0f + 0.5f) << sh[k]; return r; }
static void blend_f(int f, const float *s, const float *d, const float *cc, float *o)
{
    for (int k = 0; k < 4; k++) switch (f) {
    case 1: o[k] = 1; break; case 2: o[k] = s[k]; break; case 3: o[k] = s[3]; break; case 4: o[k] = d[3]; break; case 5: o[k] = d[k]; break;
    case 6: o[k] = k == 3 ? 1 : fminf(s[3], 1 - d[3]); break; case 7: o[k] = cc[k]; break; case 8: o[k] = cc[3]; break;
    case 17: o[k] = 0; break; case 18: o[k] = 1 - s[k]; break; case 19: o[k] = 1 - s[3]; break; case 20: o[k] = 1 - d[3]; break; case 21: o[k] = 1 - d[k]; break;
    case 23: o[k] = 1 - cc[k]; break; case 24: o[k] = 1 - cc[3]; break; default: o[k] = 0;
    }
}
static float blend_e(int e, float s, float d) { switch (e) { case 0: return s + d; case 1: return s - d; case 2: return d - s; case 3: return fminf(s, d); default: return fmaxf(s, d); } }
static u32 logic(int o, u32 s, u32 d)
{
    u32 r = 0;                                       /* the code is a truth table: bit 0 for s=0 d=0, 1: s=0 d=1, 2: s=1 d=0, 3: s=1 d=1 */
    if (o & 1) r |= ~s & ~d;
    if (o & 2) r |= ~s & d;
    if (o & 4) r |= s & ~d;
    if (o & 8) r |= s & d;
    return r;
}
static int cmpf(int f, u32 a, u32 b) { switch (f) { case 0: return 1; case 1: return 0; case 2: return a < b; case 3: return a == b; case 4: return a <= b; case 5: return a > b; case 6: return a != b; default: return a >= b; } }
static u32 stop(int o, u32 v, u32 ref) { switch (o) { case 0: return v; case 1: return 0; case 2: return ref; case 3: return v < 255 ? v + 1 : 255; case 4: return v ? v - 1 : 0; case 5: return (v + 1) & 255; case 6: return (v - 1) & 255; default: return ~v & 255; } }

typedef struct {
    int front, topo; plane b1, b2, l1, l2, w, z;      /* perspective: numerators of the barycentrics; w: 1/w */
    const vue *v0, *v1, *v2, *flat; float point_l, point_t, point_inv; int is_point; float zoff;
} prim;

static int depth_stencil(gen9_sim *s, int x, int y, float z, int front, int commit_stage)
{
    const u32 *ds = PK(s, P_WMDS), *db = PK(s, P_DEPTH), *sb = PK(s, P_STENCIL);
    (void)commit_stage;
    int dt = (int)bits(ds[1], 1, 1), dw = (int)bits(ds[1], 0, 0), st = (int)bits(ds[1], 3, 3), sw = (int)bits(ds[1], 2, 2);
    if (!dt && !st) return 1;
    if (bits(db[1], 31, 29) != 1) { fail(s, "depth or stencil test without a depth buffer"); return 1; }
    if (bits(db[1], 20, 18) != 3) fail(s, "depth format %u", bits(db[1], 20, 18));
    if ((int)bits(db[4], 17, 4) < x || (int)bits(db[4], 31, 18) < y) return 0;
    u64 za = surf_addr(s, db[2] | (u64)db[3] << 32, TL_Y, bits(db[1], 17, 0) + 1, (u32)x * 4, (u32)y);
    u8 *zp = at(s, za, 1), *sp = NULL;
    u32 zv; memcpy(&zv, zp, 4); zv &= 0xFFFFFF;
    u32 zi = (u32)((double)clamp01(z) * 16777215.0 + 0.5);
    u32 sv = 0;
    int back = !front && bits(ds[1], 4, 4);
    u32 ref = back ? bits(ds[3], 7, 0) : bits(ds[3], 15, 8), tm = back ? bits(ds[2], 15, 8) : bits(ds[2], 31, 24), wm = back ? bits(ds[2], 7, 0) : bits(ds[2], 23, 16);
    int func = back ? (int)bits(ds[1], 22, 20) : (int)bits(ds[1], 10, 8), of = back ? (int)bits(ds[1], 19, 17) : (int)bits(ds[1], 31, 29), oz = back ? (int)bits(ds[1], 16, 14) : (int)bits(ds[1], 28, 26), op = back ? (int)bits(ds[1], 13, 11) : (int)bits(ds[1], 25, 23);
    if (st) {
        if (!bits(sb[1], 31, 31)) { fail(s, "stencil test without a stencil buffer"); st = 0; }
        else {
            u32 pitch = bits(sb[1], 16, 0) + 1;       /* twice the width in bytes */
            if (pitch & 127) fail(s, "stencil pitch %u", pitch);
            sp = at(s, surf_addr(s, sb[2] | (u64)sb[3] << 32, TL_W, pitch / 2, (u32)x, (u32)y), 1); sv = *sp;
        }
    }
    int pass = 1; u32 nv = sv;
    if (st && !cmpf(func, ref & tm, sv & tm)) { nv = stop(of, sv, ref); pass = 0; }
    else if (dt && !cmpf((int)bits(ds[1], 7, 5), zi, zv)) { nv = stop(oz, sv, ref); pass = 0; }
    else { nv = stop(op, sv, ref); if (dt && dw) { if (!bits(db[1], 28, 28)) fail(s, "depth write not enabled in the depth buffer"); memcpy(zp, &zi, 3); } }
    if (st && sw) *sp = (u8)((nv & wm) | (sv & ~wm));
    return pass;
}

static void write_rt(gen9_sim *s, u32 surf_off, int rtidx, int x, int y, const float *c)
{
    state *S = s->priv;
    static u32 last_off = ~0u; static surf f; static u64 last_base;
    u64 key = S->sba[4];
    if (surf_off != last_off || key != last_base || 1) { load_surf(s, surf_off, &f); last_off = surf_off; last_base = key; }
    if (f.type == 7) return;
    if (f.type != 1 || f.fmt != 0xC0) { fail(s, "render target type %d format %x", f.type, f.fmt); return; }
    if (x >= f.w || y >= f.h) return;
    int known = 0;
    for (int i = 0; i < S->ndirty; i++) if (S->dirty[i] == (u32)f.base) known = 1;
    if (!known && S->ndirty < 16) S->dirty[S->ndirty++] = (u32)f.base;
    u8 *p = at(s, surf_addr(s, f.base, f.tile, f.pitch, (u32)x * 4, (u32)y), 1);
    u32 old, v; memcpy(&old, p, 4);
    u64 bs = DYNB(s) + (PK(s, P_BLEND)[1] & ~63u);
    if (!(PK(s, P_BLEND)[1] & 1)) fail(s, "blend state pointer not valid");
    u32 hd = rd32(s, bs), e0 = rd32(s, bs + 4 + (u64)rtidx * 8), e1 = rd32(s, bs + 8 + (u64)rtidx * 8), pb = PK(s, P_PSBLEND)[1];
    if (bits(e0, 31, 31) != bits(pb, 29, 29)) fail(s, "3DSTATE_PS_BLEND and BLEND_STATE disagree about blending");
    if (!bits(pb, 30, 30) && bits(e0, 3, 0) != 15) fail(s, "3DSTATE_PS_BLEND says there is no writable render target");
    if (bits(e0, 31, 31)) {
        if (bits(e1, 31, 31)) fail(s, "logic op together with blending");
        float sc[4], d[4], cc[4], sf[4], df[4], sa[4], da[4], r[4];
        static const int sh[4] = { 16, 8, 0, 24 };
        for (int k = 0; k < 4; k++) { sc[k] = bits(e1, 1, 1) ? clamp01(c[k]) : c[k]; d[k] = (float)((old >> sh[k]) & 255) / 255.0f; }
        rdn(s, DYNB(s) + (PK(s, P_CC)[1] & ~63u) + 8, cc, 16);
        int sr = (int)bits(e0, 30, 26), dr = (int)bits(e0, 25, 21), er = (int)bits(e0, 20, 18), sra = (int)bits(e0, 17, 13), dra = (int)bits(e0, 12, 8), ea = (int)bits(e0, 7, 5);
        if (!bits(hd, 30, 30)) { sra = sr; dra = dr; ea = er; }
        blend_f(sr, sc, d, cc, sf); blend_f(dr, sc, d, cc, df); blend_f(sra, sc, d, cc, sa); blend_f(dra, sc, d, cc, da);
        for (int k = 0; k < 3; k++) r[k] = blend_e(er, sc[k] * sf[k], d[k] * df[k]);
        r[3] = blend_e(ea, sc[3] * sa[3], d[3] * da[3]);
        v = rt_pack(r);
    } else { v = rt_pack(c); if (bits(e1, 31, 31)) v = logic((int)bits(e1, 30, 27), v, old); }
    u32 keep = (e0 & 1 ? 0xFFu : 0) | (e0 & 2 ? 0xFF00u : 0) | (e0 & 4 ? 0xFF0000u : 0) | (e0 & 8 ? 0xFF000000u : 0);
    v = (v & ~keep) | (old & keep);
    memcpy(p, &v, 4);
    s->pixels++;
}

typedef struct { int x, y; u32 mask; } quad;
static void shade(gen9_sim *s, const prim *p, const quad *q, int nq)
{
    state *S = s->priv;
    const u32 *ps = PK(s, P_PS), *px = PK(s, P_PSX), *sbe = PK(s, P_SBE), *wm = PK(s, P_WM);
    int both8 = (int)bits(ps[6], 0, 0), both16 = (int)bits(ps[6], 1, 1), kills = (int)bits(px[1], 28, 28), zout = (int)bits(px[1], 27, 26);
    if (bits(ps[6], 2, 2)) { fail(s, "SIMD32"); return; }
    int early = !kills && !zout;
    int simd = (nq > 2 && both16) || !both8 ? 16 : 8, P = simd / 8;
    if (simd == 16 && !both16) { fail(s, "no fragment kernel"); return; }
    if (simd == 8 && nq > 2) { shade(s, p, q, 2); shade(s, p, q + 2, nq - 2); return; }
    static thread T; thread *t = &T;
    memset(t, 0, sizeof *t); memset(t->g, 0xAA, sizeof t->g); memset(t->g, 0, 64);
    float zz[16]; u32 cov = 0, vm = 0;
    int pxx[16], pyy[16];
    for (int i = 0; i < nq; i++) for (int l = 0; l < 4; l++) {
        int c = i * 4 + l, x = q[i].x + (l & 1), y = q[i].y + (l >> 1);
        pxx[c] = x; pyy[c] = y;
        zz[c] = clamp01((float)(p->z.a * (x + 0.5) + p->z.b * (y + 0.5) + p->z.c) + p->zoff);
        if (!(q[i].mask & (1u << l))) continue;
        if (early && !depth_stencil(s, x, y, zz[c], p->front, 0)) continue;
        cov |= 1u << c;
    }
    if (!cov) return;
    for (int i = 0; i < nq; i++) if (cov >> (4 * i) & 15) vm |= 15u << (4 * i);
    /* payload (vol. 7 "PS Thread Payload for Normal Dispatch") */
    u32 w0 = (p->front ? 0u : 1u << 15); memcpy(t->g, &w0, 4);
    setup_scratch(s, t, ps[4], ps[5], 11 + (int)(s->pixels % 5));
    for (int i = 0; i < nq; i++) { u16 xy[2] = { (u16)q[i].x, (u16)q[i].y }; memcpy(t->g + 32 + 8 + i * 4, xy, 4); }
    { u16 m = (u16)cov; memcpy(t->g + 32 + 28, &m, 2); }
    int r = 2, bim = (int)bits(wm[1], 16, 11);
    if (!bim) fail(s, "no barycentric mode");
    if ((bim & 0x36)) fail(s, "barycentric mode %x not modelled", bim);
    if ((bim & 8) && !bits(PK(s, P_CLIP)[2], 8, 8)) fail(s, "linear barycentrics without the clipper's enable");
    for (int k = 0; k < 2; k++) {
        if (!(bim & (k ? 8 : 1))) continue;
        for (int c = 0; c < nq * 4; c++) {
            double x = pxx[c] + 0.5, y = pyy[c] + 0.5, b1, b2;
            if (k) { b1 = p->l1.a * x + p->l1.b * y + p->l1.c; b2 = p->l2.a * x + p->l2.b * y + p->l2.c; }
            else { double iw = p->w.a * x + p->w.b * y + p->w.c; b1 = (p->b1.a * x + p->b1.b * y + p->b1.c) / iw; b2 = (p->b2.a * x + p->b2.b * y + p->b2.c) / iw; }
            float f1 = (float)b1, f2 = (float)b2;
            memcpy(t->g + (r + (c / 8) * 2) * 32 + (c % 8) * 4, &f1, 4); memcpy(t->g + (r + (c / 8) * 2 + 1) * 32 + (c % 8) * 4, &f2, 4);
        }
        r += 2 * P;
    }
    if (bits(px[1], 24, 24)) { memcpy(t->g + r * 32, zz, sizeof(float) * (size_t)nq * 4); r += P; }
    if (bits(px[1], 23, 23)) { for (int c = 0; c < nq * 4; c++) { float w = (float)(1.0 / (p->w.a * (pxx[c] + 0.5) + p->w.b * (pyy[c] + 0.5) + p->w.c)); memcpy(t->g + r * 32 + c * 4, &w, 4); } r += P; }
    int start = simd == 16 && both8 ? (int)bits(ps[7], 6, 0) : (int)bits(ps[7], 22, 16);
    if (start != r) fail(s, "the constants start at r%d, the payload before them ends at r%d (SIMD%d)", start, r, simd);
    r = start;
    int nc = load_const(s, S->cur_psc, t->g, r);
    if ((nc > 0) != (int)bits(ps[6], 11, 11)) fail(s, "push constant enable");
    r += nc;
    int na = (int)bits(sbe[1], 27, 22), ro = (int)bits(sbe[1], 10, 5), rl = (int)bits(sbe[1], 15, 11);
    if (bits(sbe[1], 21, 21)) fail(s, "attribute swizzles not modelled");
    if (!bits(sbe[1], 28, 28) || !bits(sbe[1], 29, 29)) fail(s, "URB read offset / length not forced");
    if (na > rl * 2) fail(s, "%d attributes from %d slot pairs", na, rl);
    if ((na > 0) != (int)bits(px[1], 8, 8)) fail(s, "attribute enable");
    if (!rl) fail(s, "vertex URB read length 0");
    for (int a = 0; a < na; a++, r += 2) {
        if (r > 126) { fail(s, "setup data past r127"); return; }
        if (bits(sbe[4 + a / 16], (a % 16) * 2 + 1, (a % 16) * 2) != 3) fail(s, "attribute %d is not XYZW", a);
        const float *v0 = p->v0->slot[ro * 2 + a], *v1 = p->v1->slot[ro * 2 + a], *v2 = p->v2->slot[ro * 2 + a], *vf = p->flat->slot[ro * 2 + a];
        int flat = (int)bits(sbe[3], a, a), spr = p->is_point && bits(sbe[2], a, a);
        for (int e = 0; e < 4; e++) {
            float pl[4] = { v1[e] - v0[e], v2[e] - v0[e], 0, v0[e] };
            if (flat) { pl[0] = pl[1] = 0; pl[3] = vf[e]; }
            if (spr) {                               /* (s, t, 0, 1) across the point, t from the top or the bottom */
                float a0 = e == 0 ? p->v0->slot[0][0] : 0; (void)a0;
                pl[0] = pl[1] = 0; pl[3] = e == 3 ? 1.0f : 0.0f;
                if (e < 2) {                         /* the barycentrics of a point's quad: b1 along x, b2 along y */
                    int low = (int)bits(sbe[1], 20, 20);
                    if (e == 0) pl[0] = 1; else if (low) { pl[1] = -1; pl[3] = 1; } else pl[1] = 1;
                }
            }
            memcpy(t->g + (r + e / 2) * 32 + (e & 1) * 16, pl, 16);
        }
    }
    rd_bt(s, t, PK(s, P_BTPS)[1], bits(ps[3], 25, 18), PK(s, P_SSPS)[1]);
    t->is_ps = 1;
    t->dmask = (bits(ps[3], 30, 30) ? vm : cov) << 16 | cov;     /* run: the vector mask or the dispatch mask; coverage */
    u64 ksp = simd == 16 && both8 ? (ps[10] & ~63u) | (u64)ps[11] << 32 : (ps[1] & ~63u) | (u64)ps[2] << 32;
    run(s, t, ksp, simd);
    if (simd == 16) s->ps16_threads++; else s->ps8_threads++;
    if (!t->done) return;
    u64 ssb = (S->sba[4] & ~0xFFFu) | (u64)S->sba[5] << 32;
    u32 alive = 0;
    for (int k = 0; k < t->nrt; k++) alive |= t->rt[k].en;
    if (!kills && (alive & cov) != cov && t->nrt) fail(s, "pixels disappeared without \"kills pixel\"");
    if (!early) for (int c = 0; c < nq * 4; c++) if ((alive & cov) & (1u << c)) {
        float z = zz[c]; for (int k = 0; k < t->nrt; k++) if (t->rt[k].has_z) z = t->rt[k].z[c];
        if (!depth_stencil(s, pxx[c], pyy[c], z, p->front, 1)) alive &= ~(1u << c);
    }
    for (int k = 0; k < t->nrt; k++) {
        u32 so = rd32(s, ssb + t->bt + (u32)t->rt[k].bti * 4);
        if (t->nrt > 1 && t->rt[k].bti != t->rt[k].rt) fail(s, "render target %d with blend state index %d", t->rt[k].bti, t->rt[k].rt);
        for (int c = 0; c < nq * 4; c++) if (t->rt[k].en & alive & cov & (1u << c)) {
            float col[4]; for (int e = 0; e < 4; e++) col[e] = asf(t->rt[k].c[e][c]);
            if (s->on_rt) { u32 raw[4]; for (int e = 0; e < 4; e++) raw[e] = t->rt[k].c[e][c]; s->on_rt(pxx[c], pyy[c], t->rt[k].rt, raw); }
            write_rt(s, so, t->rt[k].rt, pxx[c], pyy[c], col);
        }
    }
}

typedef struct { int x0, y0, x1, y1; } rect;
static rect clip_rect(gen9_sim *s)
{
    const u32 *dr = PK(s, P_RECT);
    rect r = { (int)bits(dr[1], 15, 0), (int)bits(dr[1], 31, 16), (int)bits(dr[2], 15, 0), (int)bits(dr[2], 31, 16) };
    if (dr[3]) fail(s, "drawing rectangle origin");
    #define ISECT(a, b, c, d) do { if ((a) > r.x0) r.x0 = (a); if ((b) > r.y0) r.y0 = (b); if ((c) < r.x1) r.x1 = (c); if ((d) < r.y1) r.y1 = (d); } while (0)
    float vp[16]; rdn(s, DYNB(s) + PK(s, P_VPSF)[1], vp, 64);
    ISECT((int)ceilf(vp[12]), (int)ceilf(vp[14]), (int)floorf(vp[13]), (int)floorf(vp[15]));
    if (bits(PK(s, P_RASTER)[1], 1, 1)) { u32 a = rd32(s, DYNB(s) + PK(s, P_SCISSOR)[1]), b = rd32(s, DYNB(s) + PK(s, P_SCISSOR)[1] + 4); ISECT((int)bits(a, 15, 0), (int)bits(a, 31, 16), (int)bits(b, 15, 0), (int)bits(b, 31, 16)); }
    return r;
}
static i64 fx(float f) { return (i64)floor((double)f * 256.0 + 0.5); }
/* coverage of a convex polygon given in winding order with y down; top and left edges own their pixels */
static void raster_poly(gen9_sim *s, prim *p, const double (*pt)[2], int n, rect r)
{
    i64 X[8], Y[8]; i64 minx = INT64_MAX, maxx = INT64_MIN, miny = INT64_MAX, maxy = INT64_MIN, area = 0;
    for (int i = 0; i < n; i++) { X[i] = fx((float)pt[i][0]); Y[i] = fx((float)pt[i][1]); if (X[i] < minx) minx = X[i]; if (X[i] > maxx) maxx = X[i]; if (Y[i] < miny) miny = Y[i]; if (Y[i] > maxy) maxy = Y[i]; }
    for (int i = 0; i < n; i++) { int j = (i + 1) % n; area += X[i] * Y[j] - X[j] * Y[i]; }
    if (!area) return;
    int sg = area > 0 ? 1 : -1;
    int x0 = (int)((minx - 128) >> 8), x1 = (int)((maxx + 128) >> 8), y0 = (int)((miny - 128) >> 8), y1 = (int)((maxy + 128) >> 8);
    if (x0 < r.x0) x0 = r.x0;
    if (y0 < r.y0) y0 = r.y0;
    if (x1 > r.x1) x1 = r.x1;
    if (y1 > r.y1) y1 = r.y1;
    quad q[4]; int nq = 0;
    for (int y = y0 & ~1; y <= y1; y += 2) for (int x = x0 & ~1; x <= x1; x += 2) {
        u32 m = 0;
        for (int l = 0; l < 4; l++) {
            int xx = x + (l & 1), yy = y + (l >> 1), in = 1;
            if (xx < x0 || xx > x1 || yy < y0 || yy > y1) continue;
            i64 cx = (i64)xx * 256 + 128, cy = (i64)yy * 256 + 128;
            for (int i = 0; i < n && in; i++) {
                int j = (i + 1) % n;
                i64 dx = (X[j] - X[i]) * sg, dy = (Y[j] - Y[i]) * sg, e = dx * (cy - Y[i]) - dy * (cx - X[i]);
                /* with y down and positive area (clockwise on screen) the interior is where e > 0: a left edge goes up (dy < 0), a top edge right (dy = 0, dx > 0) */
                if (e < 0 || (e == 0 && !(dy < 0 || (dy == 0 && dx > 0)))) in = 0;
            }
            if (in) m |= 1u << l;
        }
        if (!m) continue;
        q[nq].x = x; q[nq].y = y; q[nq].mask = m;
        if (++nq == 4) { shade(s, p, q, 4); nq = 0; }
    }
    if (nq) shade(s, p, q, nq);
    s->prims++;
}
static void plane3(plane *o, const double (*p)[2], double a, double b, double c)
{
    double x0 = p[0][0], y0 = p[0][1], x1 = p[1][0] - x0, y1 = p[1][1] - y0, x2 = p[2][0] - x0, y2 = p[2][1] - y0, d = x1 * y2 - x2 * y1;
    o->a = ((b - a) * y2 - (c - a) * y1) / d; o->b = ((c - a) * x1 - (b - a) * x2) / d; o->c = a - o->a * x0 - o->b * y0;
}
static void snap(const wv *v, double o[2]) { o[0] = (double)fx(v->x) / 256.0; o[1] = (double)fx(v->y) / 256.0; }

static void line(gen9_sim *s, const wv *a, const wv *b, const vue *flat, rect r, int offs);
static void point(gen9_sim *s, const wv *a, rect r, int offs);
static void depth_offset(gen9_sim *s, prim *p, int on)
{
    const u32 *ra = PK(s, P_RASTER);
    p->zoff = 0;
    if (on) p->zoff = asf(ra[2]) * (1.0f / 16777216.0f) + asf(ra[3]) * (float)fmax(fabs(p->z.a), fabs(p->z.b));
    if (on && asf(ra[4]) != 0) fail(s, "depth offset clamp");
}
static void triangle(gen9_sim *s, const wv *a, const wv *b, const wv *c, const vue *flat, rect r)
{
    const u32 *ra = PK(s, P_RASTER);
    double pt[3][2];
    snap(a, pt[0]); snap(b, pt[1]); snap(c, pt[2]);
    double area = (pt[1][0] - pt[0][0]) * (pt[2][1] - pt[0][1]) - (pt[2][0] - pt[0][0]) * (pt[1][1] - pt[0][1]);
    if (area == 0) return;
    int cw = area > 0;                               /* y points down */
    int front = cw == (bits(ra[1], 21, 21) == 0), cull = (int)bits(ra[1], 17, 16);
    if (cull == 0 || (cull == 2 && front) || (cull == 3 && !front)) return;
    int mode = front ? (int)bits(ra[1], 6, 5) : (int)bits(ra[1], 4, 3);
    if (mode == 1) { line(s, a, b, flat, r, (int)bits(ra[1], 8, 8)); line(s, b, c, flat, r, (int)bits(ra[1], 8, 8)); line(s, c, a, flat, r, (int)bits(ra[1], 8, 8)); return; }
    if (mode == 2) { point(s, a, r, (int)bits(ra[1], 7, 7)); point(s, b, r, (int)bits(ra[1], 7, 7)); point(s, c, r, (int)bits(ra[1], 7, 7)); return; }
    prim p; memset(&p, 0, sizeof p);
    p.front = front; p.v0 = a->v; p.v1 = b->v; p.v2 = c->v; p.flat = flat;
    plane3(&p.b1, pt, 0, b->iw, 0); plane3(&p.b2, pt, 0, 0, c->iw); plane3(&p.w, pt, a->iw, b->iw, c->iw); plane3(&p.z, pt, a->z, b->z, c->z);
    plane3(&p.l1, pt, 0, 1, 0); plane3(&p.l2, pt, 0, 0, 1);
    depth_offset(s, &p, (int)bits(ra[1], 9, 9));
    raster_poly(s, &p, pt, 3, r);
}
/* a line as the parallelogram of its width along the minor axis (non-antialiased lines, vol. 7 "Line Rasterization") */
static void line(gen9_sim *s, const wv *a, const wv *b, const vue *flat, rect r, int offs)
{
    float w = (float)bits(PK(s, P_SF)[1], 29, 12) / 128.0f * 0.5f, dx = b->x - a->x, dy = b->y - a->y;
    if (dx == 0 && dy == 0) return;
    if (w < 0.5f) w = 0.5f;
    prim p; memset(&p, 0, sizeof p);
    p.front = 1; p.v0 = a->v; p.v1 = b->v; p.v2 = a->v; p.flat = flat;
    int xm = fabsf(dx) >= fabsf(dy);
    double ox = xm ? 0 : w, oy = xm ? w : 0, pt[4][2] = { { a->x - ox, a->y - oy }, { b->x - ox, b->y - oy }, { b->x + ox, b->y + oy }, { a->x + ox, a->y + oy } };
    /* values only change along the major axis */
    double m0 = xm ? a->x : a->y, m1 = xm ? b->x : b->y, d = m1 - m0;
    #define ALONG(P, A, B) do { double k = ((double)(B) - (double)(A)) / d; (P).a = xm ? k : 0; (P).b = xm ? 0 : k; (P).c = (A) - k * m0; } while (0)
    ALONG(p.b1, 0, b->iw); ALONG(p.l1, 0, 1); ALONG(p.w, a->iw, b->iw); ALONG(p.z, a->z, b->z);
    depth_offset(s, &p, offs);
    raster_poly(s, &p, pt, 4, r);
}
static void point(gen9_sim *s, const wv *a, rect r, int offs)
{
    const u32 *sf = PK(s, P_SF);
    float w = bits(sf[3], 11, 11) ? (float)bits(sf[3], 10, 0) / 8.0f : a->v->slot[0][3];
    float lo = (float)bits(PK(s, P_CLIP)[3], 27, 17) / 8.0f, hi = (float)bits(PK(s, P_CLIP)[3], 16, 6) / 8.0f;
    if (!(w >= lo)) w = lo;
    if (w > hi) w = hi;
    if (w < 1) w = 1;
    prim p; memset(&p, 0, sizeof p);
    p.front = 1; p.is_point = 1; p.v0 = p.v1 = p.v2 = p.flat = a->v;
    double cx = a->x, cy = a->y, h = w * 0.5;
    if (w == 1) { cx = floor(cx) + 0.5; cy = floor(cy) + 0.5; }
    double pt[4][2] = { { cx - h, cy - h }, { cx + h, cy - h }, { cx + h, cy + h }, { cx - h, cy + h } };
    p.b1.a = a->iw / w; p.b1.c = -(cx - h) * a->iw / w; p.b2.b = a->iw / w; p.b2.c = -(cy - h) * a->iw / w; p.w.c = a->iw; p.z.c = a->z;
    p.l1.a = 1 / w; p.l1.c = -(cx - h) / w; p.l2.b = 1 / w; p.l2.c = -(cy - h) / w;
    depth_offset(s, &p, offs);
    raster_poly(s, &p, pt, 4, r);
}

/* clipper: vol. 7 "Clip Stage". Distances to the planes that apply */
typedef struct { float vp[16]; int d3d, xy, gb, znear, zfar, user, points; rect r; } clipst;
static int planes(const clipst *k, const vue *v, float *d)
{
    float x = v->slot[1][0], y = v->slot[1][1], z = v->slot[1][2], w = v->slot[1][3]; int n = 0;
    d[n++] = x - k->vp[8] * w; d[n++] = k->vp[9] * w - x; d[n++] = y - k->vp[10] * w; d[n++] = k->vp[11] * w - y;       /* guard band */
    d[n++] = k->znear ? (k->d3d ? z : z + w) : 1; d[n++] = k->zfar ? w - z : 1;
    d[n++] = w - 1e-9f;
    for (int i = 0; i < 8; i++) d[n++] = (k->user >> i & 1) ? v->slot[2 + i / 4][i % 4] : 1;
    return n;
}
static void to_window(const clipst *k, const vue *v, wv *o)
{
    float iw = 1.0f / v->slot[1][3];
    o->x = v->slot[1][0] * iw * k->vp[0] + k->vp[3]; o->y = v->slot[1][1] * iw * k->vp[1] + k->vp[4]; o->z = v->slot[1][2] * iw * k->vp[2] + k->vp[5];
    o->iw = iw; o->v = v;
}
static void mix(vue *o, const vue *a, const vue *b, float t) { for (int i = 0; i < MAXATT; i++) for (int e = 0; e < 4; e++) o->slot[i][e] = a->slot[i][e] + t * (b->slot[i][e] - a->slot[i][e]); }
static void clip_tri(gen9_sim *s, const clipst *k, const vue *a, const vue *b, const vue *c, const vue *flat)
{
    const vue *poly[24] = { a, b, c }, *next[24]; static vue pool[64]; int np = 0, n = 3;
    float d[24][16]; int m = 0;
    for (int i = 0; i < 3; i++) m = planes(k, poly[i], d[i]);
    if (k->xy) for (int e = 0; e < 4; e++) {          /* outside one side of the view volume: gone */
        int out = 1;
        for (int i = 0; i < 3; i++) { float p = poly[i]->slot[1][e / 2], w = poly[i]->slot[1][3]; if (!((e & 1) ? p > w : p < -w)) out = 0; }
        if (out) return;
    }
    for (int p = 0; p < m; p++) {
        int o = 0, all = 1;
        for (int i = 0; i < n; i++) { float t[16]; planes(k, poly[i], t); d[i][p] = t[p]; if (!(t[p] >= 0)) all = 0; }
        if (all) continue;
        for (int i = 0; i < n && o < 22; i++) {
            int j = (i + 1) % n; float da = d[i][p], db = d[j][p];
            if (da >= 0) next[o++] = poly[i];
            if ((da >= 0) != (db >= 0) && np < 64) { vue *v = &pool[np++]; if (da >= 0) mix(v, poly[i], poly[j], da / (da - db)); else mix(v, poly[j], poly[i], db / (db - da)); next[o++] = v; }
        }
        n = o; memcpy(poly, next, sizeof(poly[0]) * (size_t)n);
        if (n < 3) return;
    }
    wv w[24];
    for (int i = 0; i < n; i++) to_window(k, poly[i], &w[i]);
    for (int i = 1; i + 1 < n; i++) triangle(s, &w[0], &w[i], &w[i + 1], flat, k->r);
}
static void clip_line(gen9_sim *s, const clipst *k, const vue *a, const vue *b, const vue *flat)
{
    float da[16], db[16], t0 = 0, t1 = 1; int m = planes(k, a, da); planes(k, b, db);
    for (int p = 0; p < m; p++) { if (da[p] < 0 && db[p] < 0) return; if (da[p] < 0) t0 = fmaxf(t0, da[p] / (da[p] - db[p])); else if (db[p] < 0) t1 = fminf(t1, da[p] / (da[p] - db[p])); }
    if (t0 > t1) return;
    vue v0, v1; mix(&v0, a, b, t0); mix(&v1, a, b, t1);
    wv x, y; to_window(k, &v0, &x); to_window(k, &v1, &y);
    line(s, &x, &y, flat, k->r, (int)bits(PK(s, P_RASTER)[1], 8, 8));
}

static void primitive(gen9_sim *s, const u32 *c)
{
    state *S = s->priv;
    static const u16 want[] = { P_CLEARP, P_DEPTH, P_STENCIL, P_HIZ, P_VF, P_MS, P_CC, P_SCISSOR, P_VS, P_GS, P_CLIP, P_SF, P_WM, P_CVS, P_CPS, P_SMASK, P_HS, P_TE, P_DS, P_SO, P_SBE, P_PS, P_VPSF, P_VPCC, P_BLEND, P_BTVS, P_BTPS,
        P_SSVS, P_SSPS, P_URBVS, P_URBHS, P_URBDS, P_URBGS, P_SGVS, P_TOPO, P_PSBLEND, P_WMDS, P_PSX, P_RASTER, P_SBESW, P_HZOP, P_RECT, P_PCALLOCVS, P_PCALLOCPS };
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) if (!S->have[want[i] >> 8][want[i] & 255]) { fail(s, "3DPRIMITIVE without state command %x", want[i]); return; }
    if (!S->pipe3d || !S->have_sba) { fail(s, "3DPRIMITIVE without PIPELINE_SELECT or STATE_BASE_ADDRESS"); return; }
    if ((PK(s, P_HS)[7] >> 31) || (PK(s, P_GS)[7] & 1) || (PK(s, P_DS)[7] & 1) || PK(s, P_TE)[1] || (PK(s, P_SO)[1] >> 31)) fail(s, "a stage that should be off is on");
    if (PK(s, P_SGVS)[1] || PK(s, P_VF)[0] >> 8 & 7) fail(s, "vertex fetch options not modelled");
    if (bits(PK(s, P_WM)[1], 30, 27) || PK(s, P_HZOP)[1]) fail(s, "a depth buffer operation is pending");
    if (!bits(PK(s, P_PSX)[1], 31, 31)) { fail(s, "pixel shader not valid"); return; }
    if (PK(s, P_MS)[1] || (PK(s, P_SMASK)[1] & 1) == 0) fail(s, "multisample state");
    int count = (int)c[2], random = (int)bits(c[1], 8, 8), topo = (int)bits(PK(s, P_TOPO)[1], 5, 0);
    if (c[4] != 1 || c[5]) fail(s, "instancing not modelled");
    if (count < 1) return;
    u32 *ix = malloc(sizeof(u32) * (size_t)count); u32 maxi = 0;
    const u32 *ib = PK(s, 10);
    for (int i = 0; i < count; i++) {
        if (random) {
            if (bits(ib[1], 9, 8) != 2) fail(s, "index format");
            if (((u64)c[3] + (u64)i + 1) * 4 > ib[4]) { fail(s, "index %d outside the index buffer", i); ix[i] = 0; continue; }
            ix[i] = rd32(s, (ib[2] | (u64)ib[3] << 32) + ((u64)c[3] + (u64)i) * 4) + c[6];
        } else ix[i] = c[3] + (u32)i;
        if (ix[i] > maxi) maxi = ix[i];
    }
    if (maxi > 1u << 22) { fail(s, "vertex index %u", maxi); free(ix); return; }
    /* shade every vertex that is used once */
    int *slot = malloc(sizeof(int) * (maxi + 1)); memset(slot, 0xFF, sizeof(int) * (maxi + 1));
    u32 *uniq = malloc(sizeof(u32) * (size_t)count); int nu = 0;
    for (int i = 0; i < count; i++) if (slot[ix[i]] < 0) { slot[ix[i]] = nu; uniq[nu++] = ix[i]; }
    if (nu > S->cv) { S->cv = nu; S->v = realloc(S->v, sizeof(vue) * (size_t)nu); }
    if (s->on_struct) {
        static const struct { int pk, len; const char *name; } st[] = { { P_CC, 24, "COLOR_CALC_STATE" }, { P_BLEND, 68, "BLEND_STATE" }, { P_VPSF, 64, "SF_CLIP_VIEWPORT" }, { P_VPCC, 8, "CC_VIEWPORT" }, { P_SCISSOR, 8, "SCISSOR_RECT" } };
        for (int i = 0; i < 5; i++) { u8 t[80]; rdn(s, DYNB(s) + (PK(s, st[i].pk)[1] & ~31u), t, st[i].len); s->on_struct(st[i].name, t, st[i].len); }
    }
    vertex_shade(s, uniq, nu, S->v);
    if (s->hung || s->faults) goto out;
    { clipst k; memset(&k, 0, sizeof k);
      const u32 *cl = PK(s, P_CLIP), *ra = PK(s, P_RASTER), *sf = PK(s, P_SF);
      if (!bits(cl[2], 31, 31) || !bits(cl[2], 26, 26) || bits(cl[2], 9, 9) || bits(cl[2], 15, 13)) fail(s, "clip state %x", cl[2]);
      if (!bits(sf[1], 1, 1)) fail(s, "viewport transform off");
      if (PK(s, P_VPSF)[1] & 63) fail(s, "viewport pointer");
      rdn(s, DYNB(s) + PK(s, P_VPSF)[1], k.vp, 64);
      k.d3d = (int)bits(cl[2], 30, 30); k.xy = (int)bits(cl[2], 28, 28); k.znear = (int)bits(ra[1], 0, 0); k.zfar = (int)bits(ra[1], 26, 26);
      k.user = (int)(bits(cl[1], 17, 17) ? bits(cl[2], 23, 16) : bits(PK(s, P_VS)[8], 15, 8));
      int prov_t = (int)bits(sf[3], 30, 29), prov_l = (int)bits(sf[3], 28, 27);
      if (bits(cl[2], 5, 4) != (u32)prov_t || bits(cl[2], 3, 2) != (u32)prov_l || bits(cl[2], 1, 0) != bits(sf[3], 26, 25)) fail(s, "provoking vertices differ between CLIP and SF");
      k.r = clip_rect(s);
      #define VX(i) (&S->v[slot[ix[i]]])
      if (topo == 4) for (int i = 0; i + 2 < count && !s->hung && !s->faults; i += 3) clip_tri(s, &k, VX(i), VX(i + 1), VX(i + 2), VX(i + prov_t));
      else if (topo == 2) for (int i = 0; i + 1 < count && !s->hung && !s->faults; i += 2) clip_line(s, &k, VX(i), VX(i + 1), VX(i + prov_l));
      else if (topo == 1) for (int i = 0; i < count && !s->hung && !s->faults; i++) {
          float d[16]; int n = planes(&k, VX(i), d), in = 1; for (int p = 4; p < n; p++) if (!(d[p] >= 0)) in = 0;
          if (in) { wv w; to_window(&k, VX(i), &w); point(s, &w, k.r, (int)bits(ra[1], 7, 7)); }
      } else fail(s, "topology %d not modelled", topo); }
out:
    free(ix); free(slot); free(uniq);
}

/* ==== the command streamer (vol. 3 "Memory Interface and Commands", vol. 2a) ==== */
int gen9_sim_run(gen9_sim *s, unsigned long long a)
{
    if (!s->priv) s->priv = calloc(1, sizeof(state));
    state *S = s->priv;
    /* a batch must not rely on what was there before: forget everything */
    { vue *v = S->v; int cv = S->cv; memset(S, 0, sizeof *S); S->v = v; S->cv = cv; }
    if (!s->urb_kb) s->urb_kb = 192;
    if (a & 7) { fail(s, "batch start %llx", a); return -1; }
    for (int guard = 0; guard < 4000000; guard++) {
        u32 h = rd32(s, a), type = bits(h, 31, 29);
        if (s->faults || s->hung) return -1;
        if (type == 0) {
            int op = (int)bits(h, 28, 23);
            if (op == 0) { a += 4; continue; }
            if (op == 10) { if (S->ndirty && !S->flushed) fail(s, "the batch ends without a render cache flush"); return s->faults || s->hung ? -1 : 0; }
            fail(s, "MI command %x in a user batch", h); return -1;
        }
        if (type != 3) { fail(s, "command %08x at %llx", h, a); return -1; }
        int sub = (int)bits(h, 28, 27), op = (int)bits(h, 26, 24), so = (int)bits(h, 23, 16), len;
        u32 d[160];
        if (sub == 1) { len = 1; d[0] = h; }                          /* single-dword state */
        else { len = (int)bits(h, 7, 0) + 2; if (len > 160) { fail(s, "length of %08x", h); return -1; } rdn(s, a, d, len * 4); }
        a += (u64)len * 4;
        if (sub == 1 && op == 1 && so == 4) { if (bits(h, 1, 0) || bits(h, 9, 8) != 3) fail(s, "PIPELINE_SELECT %x", h); S->pipe3d = 1; continue; }
        if (sub == 1 && op == 0 && so == 11) continue;                  /* VF_STATISTICS */
        if (sub == 0 && op == 1 && so == 1) {
            if (len != 19) fail(s, "STATE_BASE_ADDRESS length %d", len);
            for (int k = 1; k < 16; k++) if (k != 2 && k != 3 && k != 5 && k != 7 && k != 9 && k != 11 && !(d[k] & 1)) fail(s, "STATE_BASE_ADDRESS dword %d has no modify enable", k);
            if ((d[1] | d[8] | d[10]) & ~0xFFFu) fail(s, "a state base other than 0 is not modelled");
            memcpy(S->sba, d, 76); S->have_sba = 1; continue;
        }
        if (sub != 3) { fail(s, "command %08x at %llx", h, a); return -1; }
        if (op == 2 && so == 0) {                                       /* PIPE_CONTROL */
            u32 f = d[1];
            if (len != 6) fail(s, "PIPE_CONTROL length %d", len);
            if ((f >> 20 & 1) && !(f & (1u | 2u | 1u << 5 | 1u << 12 | 1u << 13 | 3u << 14))) fail(s, "PIPE_CONTROL: a command streamer stall needs a flush, stall or write with it");
            if ((f >> 4 & 1) && !S->null_pc) fail(s, "PIPE_CONTROL: vertex cache invalidate without an empty PIPE_CONTROL before it");
            if ((f >> 4 & 1) && !(f >> 14 & 3)) fail(s, "PIPE_CONTROL: vertex cache invalidate needs a post-sync write");
            if (f >> 14 & 3) fail(s, "PIPE_CONTROL write from a user batch");
            S->null_pc = f == 0;
            if (f & 1u << 12) S->flushed = 1;
            if ((f & 1u << 10) && S->flushed) { S->ndirty = 0; S->flushed = 0; }
            continue;
        }
        S->null_pc = 0;
        if (op == 3 && so == 0) { if (len != 7) fail(s, "3DPRIMITIVE length"); S->flushed = 0; primitive(s, d); if (s->hung || s->faults) return -1; continue; }
        if (op == 0 && so == 8) { for (int k = 1; k + 3 < len; k += 4) { int i = (int)bits(d[k], 31, 26); if (i < 34) memcpy(S->vb[i], d + k, 16); } continue; }
        if (op == 0 && so == 9) { S->nve = (len - 1) / 2; if (S->nve > 34) S->nve = 34; memcpy(S->ve, d + 1, (size_t)S->nve * 8); continue; }
        if (op == 0 && so == 73) { if (d[1] & 1u << 8) fail(s, "instanced vertex elements"); continue; }
        if (op > 1 || len > 48) { fail(s, "command %08x at %llx", h, a); return -1; }
        memcpy(S->pk[op][so], d, (size_t)len * 4); S->have[op][so] = 1;
        if (op == 0 && so == P_BTVS) memcpy(S->cur_vsc, PK(s, P_CVS), 44);
        if (op == 0 && so == P_BTPS) memcpy(S->cur_psc, PK(s, P_CPS), 44);
    }
    fail(s, "a batch without an end");
    return -1;
}
void gen9_sim_free(gen9_sim *s) { state *S = s->priv; if (S) { free(S->v); free(S); } s->priv = NULL; }
