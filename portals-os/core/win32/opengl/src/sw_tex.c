/*
 * sw_tex.c - texture sampling of the software backend: 1D/2D/rectangle/cube
 * textures stored as BGRA8 (or D24S8 for depth textures), nearest / bilinear
 * / the four mipmap filters with the level of detail from the 2x2 quad's
 * derivatives, all wrap modes, shadow comparison, texelFetch, textureSize.
 */
#include "sw.h"

#define L SW_LANES

static inline int wrap_coord(int i, int n, int mode, int *border)
{
    switch (mode) {
    case GL_REPEAT:
        if ((n & (n - 1)) == 0) return i & (n - 1);
        i %= n; return i < 0 ? i + n : i;
    case GL_MIRRORED_REPEAT: {
        int p = 2 * n;
        i %= p; if (i < 0) i += p;
        return i < n ? i : p - 1 - i;
    }
    case GL_CLAMP_TO_BORDER:
        if (i < 0 || i >= n) { *border = 1; return 0; }
        return i;
    default:                                     /* GL_CLAMP_TO_EDGE, GL_CLAMP */
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    }
}

static inline void texel(const drv_image *img, int x, int y, int border, const float *bc, float *o)
{
    if (border) { o[0] = bc[0]; o[1] = bc[1]; o[2] = bc[2]; o[3] = bc[3]; return; }
    u32 p = img->px[(size_t)y * img->w + x];
    if (img->fmt == PGL_FMT_D24S8) { o[0] = o[1] = o[2] = (float)(p >> 8) * (1.0f / 16777215.0f); o[3] = 1.0f; return; }
    o[0] = (float)((p >> 16) & 255) * (1.0f / 255.0f);
    o[1] = (float)((p >> 8) & 255) * (1.0f / 255.0f);
    o[2] = (float)(p & 255) * (1.0f / 255.0f);
    o[3] = (float)(p >> 24) * (1.0f / 255.0f);
}

static void sample_image(const drv_image *img, const pgl_sampler *sm, float s, float t, int linear, int unnorm, float *o)
{
    int w = img->w, h = img->h;
    float u = unnorm ? s : s * (float)w, v = unnorm ? t : t * (float)h;
    if (!(u == u) || !(v == v)) { u = 0; v = 0; }
    u = pgl_clampf(u, -1.0e7f, 1.0e7f); v = pgl_clampf(v, -1.0e7f, 1.0e7f);
    if (!linear) {
        int b = 0;
        int x = wrap_coord((int)pgl_floor(u), w, sm->wrap_s, &b), y = wrap_coord((int)pgl_floor(v), h, sm->wrap_t, &b);
        texel(img, x, y, b, sm->border, o);
        return;
    }
    u -= 0.5f; v -= 0.5f;
    float fu = pgl_floor(u), fv = pgl_floor(v);
    int x0 = (int)fu, y0 = (int)fv;
    float a = u - fu, bq = v - fv;
    int bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
    int xa = wrap_coord(x0, w, sm->wrap_s, &bx0), xb = wrap_coord(x0 + 1, w, sm->wrap_s, &bx1);
    int ya = wrap_coord(y0, h, sm->wrap_t, &by0), yb = wrap_coord(y0 + 1, h, sm->wrap_t, &by1);
    if (img->fmt == PGL_FMT_BGRA8 && !(bx0 | bx1 | by0 | by1)) {
        /* fixed-point weights on packed pixels */
        const u32 *r0 = img->px + (size_t)ya * w, *r1 = img->px + (size_t)yb * w;
        u32 p00 = r0[xa], p10 = r0[xb], p01 = r1[xa], p11 = r1[xb];
        float w00 = (1 - a) * (1 - bq), w10 = a * (1 - bq), w01 = (1 - a) * bq, w11 = a * bq;
        #define CH(sh) ((float)((p00 >> sh) & 255) * w00 + (float)((p10 >> sh) & 255) * w10 + (float)((p01 >> sh) & 255) * w01 + (float)((p11 >> sh) & 255) * w11)
        o[0] = CH(16) * (1.0f / 255.0f); o[1] = CH(8) * (1.0f / 255.0f); o[2] = CH(0) * (1.0f / 255.0f); o[3] = CH(24) * (1.0f / 255.0f);
        #undef CH
        return;
    }
    float t00[4], t10[4], t01[4], t11[4];
    texel(img, xa, ya, bx0 | by0, sm->border, t00); texel(img, xb, ya, bx1 | by0, sm->border, t10);
    texel(img, xa, yb, bx0 | by1, sm->border, t01); texel(img, xb, yb, bx1 | by1, sm->border, t11);
    for (int c = 0; c < 4; c++) { float top = t00[c] + a * (t10[c] - t00[c]), bot = t01[c] + a * (t11[c] - t01[c]); o[c] = top + bq * (bot - top); }
}

/* Bilinear filtering of a BGRA8 image in integers: the coordinate is rounded to 1/256 texel (the sub-texel precision
 * GPUs filter with) and the four texels are weighted exactly in 8.8 x 8.8 fixed point. o[] gets the channels of the
 * packed pixel (index 0: blue ... 3: alpha) times 65536. 0: not for this path (a border texel is needed, or the image
 * is a depth image) - the caller takes sample_image(). Float operations are what an emulated CPU is slowest at
 * (QEMU without KVM), and this path needs a fifth of them; on real hardware it is faster as well. */
#define FIX_ONE (1.0f / (255.0f * 65536.0f))
int sw_tex_fixed_off;                        /* PGL_TEXFIX=0: float filtering only (milestone 1's; for comparisons) */
static inline int sample_fixed(const drv_image *img, const pgl_sampler *sm, float s, float t, int unnorm, u32 o[4])
{
    if (img->fmt != PGL_FMT_BGRA8 || sw_tex_fixed_off) return 0;
    int w = img->w, h = img->h;
    float u = (unnorm ? s : s * (float)w) * 256.0f - 127.5f, v = (unnorm ? t : t * (float)h) * 256.0f - 127.5f;
    if (!(u == u) || !(v == v)) { u = -127.5f; v = -127.5f; }
    u = pgl_clampf(u, -2.0e9f, 2.0e9f); v = pgl_clampf(v, -2.0e9f, 2.0e9f);
    s32 ui = (s32)u, vi = (s32)v;
    ui -= u < (float)ui; vi -= v < (float)vi;                    /* floor */
    int x0 = ui >> 8, y0 = vi >> 8, border = 0;
    u32 fx = (u32)ui & 255u, fy = (u32)vi & 255u;
    int xa = wrap_coord(x0, w, sm->wrap_s, &border), xb = wrap_coord(x0 + 1, w, sm->wrap_s, &border);
    int ya = wrap_coord(y0, h, sm->wrap_t, &border), yb = wrap_coord(y0 + 1, h, sm->wrap_t, &border);
    if (border) return 0;
    const u32 *r0 = img->px + (size_t)ya * w, *r1 = img->px + (size_t)yb * w;
    u32 p00 = r0[xa], p10 = r0[xb], p01 = r1[xa], p11 = r1[xb], gx = 256u - fx, gy = 256u - fy;
    /* two channels per multiplication: blue | red and green | alpha as 16-bit fields across, 24-bit fields (in 64 bits) down */
    #define RB(p) ((p) & 0x00FF00FFu)
    #define AG(p) (((p) >> 8) & 0x00FF00FFu)
    #define WIDE(x) ((u64)((x) & 0xFFFFu) | ((u64)((x) >> 16) << 32))
    u32 trb = RB(p00) * gx + RB(p10) * fx, brb = RB(p01) * gx + RB(p11) * fx;
    u32 tag = AG(p00) * gx + AG(p10) * fx, bag = AG(p01) * gx + AG(p11) * fx;
    u64 rb = WIDE(trb) * gy + WIDE(brb) * fy, ag = WIDE(tag) * gy + WIDE(bag) * fy;
    o[0] = (u32)rb & 0xFFFFFFu; o[2] = (u32)(rb >> 32); o[1] = (u32)ag & 0xFFFFFFu; o[3] = (u32)(ag >> 32);
    #undef RB
    #undef AG
    #undef WIDE
    return 1;
}
/* linear filtering of one level: the integer path where it applies */
static inline void sample_linear(const drv_image *img, const pgl_sampler *sm, float s, float t, int unnorm, float *o)
{
    u32 q[4];
    if (sample_fixed(img, sm, s, t, unnorm, q)) { o[0] = (float)q[2] * FIX_ONE; o[1] = (float)q[1] * FIX_ONE; o[2] = (float)q[0] * FIX_ONE; o[3] = (float)q[3] * FIX_ONE; }
    else sample_image(img, sm, s, t, 1, unnorm, o);
}
#define SAMPLE(img, sm, s, t, linear, unnorm, o) do { if (linear) sample_linear(img, sm, s, t, unnorm, o); else sample_image(img, sm, s, t, 0, unnorm, o); } while (0)

static int cube_face(float x, float y, float z, float *s, float *t)
{
    float ax = pgl_fabs(x), ay = pgl_fabs(y), az = pgl_fabs(z), ma, sc, tc;
    int f;
    if (ax >= ay && ax >= az) { ma = ax; if (x >= 0) { f = 0; sc = -z; tc = -y; } else { f = 1; sc = z; tc = -y; } }
    else if (ay >= az) { ma = ay; if (y >= 0) { f = 2; sc = x; tc = z; } else { f = 3; sc = x; tc = -z; } }
    else { ma = az; if (z >= 0) { f = 4; sc = x; tc = -y; } else { f = 5; sc = -x; tc = -y; } }
    if (ma == 0) ma = 1;
    *s = 0.5f * (sc / ma + 1.0f); *t = 0.5f * (tc / ma + 1.0f);
    return f;
}

static int compare(int func, float ref, float d)
{
    switch (func) {
    case GL_LEQUAL: return ref <= d;
    case GL_GEQUAL: return ref >= d;
    case GL_LESS: return ref < d;
    case GL_GREATER: return ref > d;
    case GL_EQUAL: return ref == d;
    case GL_NOTEQUAL: return ref != d;
    case GL_ALWAYS: return 1;
    default: return 0;
    }
}

void sw_tex_sample(void *ctx, int unit, int op, int target, const float *const co[4], const float *const a1[4],
                   const float *const a2[4], float out[4][L], int fragment)
{
    const sw_state *st = ctx;
    const drv_texture *tex = (unit >= 0 && unit < PGL_MAX_TEX_UNITS) ? st->s.tex[unit] : NULL;
    const pgl_sampler *sm = &st->s.samp[unit >= 0 && unit < PGL_MAX_TEX_UNITS ? unit : 0];
    int tgt = target & 15, shadow = target & PGL_TEX_SHADOW, icoord = target & PGL_TEX_INTCOORD;
    int base = tex ? sm->base_level : 0;
    const drv_image *img0 = tex && base >= 0 && base < PGL_MAX_LEVELS ? tex->img[0][base] : NULL;
    if (!img0 || !img0->px) {                    /* incomplete texture: (0, 0, 0, 1) */
        for (int l = 0; l < L; l++) { out[0][l] = out[1][l] = out[2][l] = 0.0f; out[3][l] = 1.0f; }
        return;
    }
    /* how many levels exist */
    int nlev = 1;
    while (base + nlev < PGL_MAX_LEVELS && base + nlev <= sm->max_level && tex->img[0][base + nlev] && tex->img[0][base + nlev]->px) nlev++;
    if (op == IR_TXS) {
        for (int l = 0; l < L; l++) {
            int lv = base + (icoord ? (int)f2u(co[0][l]) : (int)co[0][l]);
            const drv_image *im = lv >= 0 && lv < PGL_MAX_LEVELS && tex->img[0][lv] ? tex->img[0][lv] : img0;
            if (icoord) { out[0][l] = u2f((u32)im->w); out[1][l] = u2f((u32)im->h); out[2][l] = u2f(1u); out[3][l] = u2f((u32)nlev); }      /* Direct3D resinfo: integers, the level count in w */
            else { out[0][l] = (float)im->w; out[1][l] = (float)im->h; out[2][l] = 1.0f; out[3][l] = 1.0f; }
        }
        return;
    }
    if (op == IR_TXF) {
        for (int l = 0; l < L; l++) {
            int lv = base + (icoord ? (int)f2u(a1[0][l]) : (int)a1[0][l]);
            const drv_image *im = lv >= 0 && lv < PGL_MAX_LEVELS && tex->img[0][lv] && tex->img[0][lv]->px ? tex->img[0][lv] : NULL;
            int x = icoord ? (int)f2u(co[0][l]) : (int)co[0][l], y = tgt == PGL_TEX_1D ? 0 : icoord ? (int)f2u(co[1][l]) : (int)co[1][l];
            float o[4] = { 0, 0, 0, 1 };
            if (im && x >= 0 && y >= 0 && x < im->w && y < im->h) texel(im, x, y, 0, sm->border, o);
            for (int c = 0; c < 4; c++) out[c][l] = o[c];
        }
        return;
    }
    int mipmapped = sm->min_filter != GL_NEAREST && sm->min_filter != GL_LINEAR && nlev > 1 && tgt != PGL_TEX_RECT;
    int min_lin = sm->min_filter == GL_LINEAR || sm->min_filter == GL_LINEAR_MIPMAP_NEAREST || sm->min_filter == GL_LINEAR_MIPMAP_LINEAR;
    int mag_lin = sm->mag_filter == GL_LINEAR;
    int mip_lin = sm->min_filter == GL_NEAREST_MIPMAP_LINEAR || sm->min_filter == GL_LINEAR_MIPMAP_LINEAR;
    int need_lod = mipmapped || (min_lin != mag_lin);
    float lod[L];
    for (int l = 0; l < L; l++) lod[l] = 0;
    if (need_lod) {
        float w = (float)img0->w, h = (float)img0->h;
        if (tgt == PGL_TEX_RECT) w = h = 1.0f;
        if (op == IR_TXL) for (int l = 0; l < L; l++) lod[l] = a1[0][l];
        else if (op == IR_TXD) {
            for (int l = 0; l < L; l++) {
                float dx = a1[0][l] * w, dy = tgt == PGL_TEX_1D ? 0 : a1[1][l] * h, ex = a2[0][l] * w, ey = tgt == PGL_TEX_1D ? 0 : a2[1][l] * h;
                float r = pgl_max(dx * dx + dy * dy, ex * ex + ey * ey);
                lod[l] = 0.5f * pgl_log2(pgl_max(r, 1e-20f));
            }
        } else if (fragment) {
            for (int q = 0; q < L; q += 4) {
                float r;
                if (tgt == PGL_TEX_CUBE) {
                    /* derivatives of the face coordinates, taken on the face of the first lane */
                    float s[4], t[4];
                    float x0 = co[0][q], y0 = co[1][q], z0 = co[2][q];
                    float ax = pgl_fabs(x0), ay = pgl_fabs(y0), az = pgl_fabs(z0);
                    int axis = (ax >= ay && ax >= az) ? 0 : (ay >= az ? 1 : 2);
                    for (int k = 0; k < 4; k++) {
                        float x = co[0][q + k], y = co[1][q + k], z = co[2][q + k];
                        float ma = axis == 0 ? x : axis == 1 ? y : z;
                        ma = pgl_fabs(ma) < 1e-20f ? 1e-20f : pgl_fabs(ma);
                        s[k] = 0.5f * ((axis == 0 ? z : x) / ma); t[k] = 0.5f * ((axis == 1 ? z : y) / ma);
                    }
                    float dx = (s[1] - s[0]) * w, dy = (t[1] - t[0]) * h, ex = (s[2] - s[0]) * w, ey = (t[2] - t[0]) * h;
                    r = pgl_max(dx * dx + dy * dy, ex * ex + ey * ey);
                } else {
                    float dx = (co[0][q + 1] - co[0][q]) * w, ex = (co[0][q + 2] - co[0][q]) * w, dy = 0, ey = 0;
                    if (tgt != PGL_TEX_1D) { dy = (co[1][q + 1] - co[1][q]) * h; ey = (co[1][q + 2] - co[1][q]) * h; }
                    r = pgl_max(dx * dx + dy * dy, ex * ex + ey * ey);
                }
                float lv = 0.5f * pgl_log2(pgl_max(r, 1e-20f));
                if (!(lv == lv)) lv = 0;
                if (op == IR_TXB) lv += a1[0][q];
                lod[q] = lod[q + 1] = lod[q + 2] = lod[q + 3] = lv;
            }
        }
        for (int l = 0; l < L; l++) lod[l] = pgl_clampf(lod[l] + sm->lod_bias, sm->min_lod, sm->max_lod);
    }
    int unnorm = tgt == PGL_TEX_RECT;
    pgl_sampler s1 = *sm;
    if (tgt == PGL_TEX_CUBE) { s1.wrap_s = s1.wrap_t = GL_CLAMP_TO_EDGE; }
    if (tgt == PGL_TEX_1D) s1.wrap_t = GL_CLAMP_TO_EDGE;
    int refc = tgt == PGL_TEX_CUBE ? 3 : 2;
    for (int l = 0; l < L; l++) {
        float s = co[0][l], t = tgt == PGL_TEX_1D ? 0.5f : co[1][l], o[4];
        int face = 0;
        if (tgt == PGL_TEX_CUBE) face = cube_face(co[0][l], co[1][l], co[2][l], &s, &t);
        float ld = lod[l];
        /* magnification or minification (the switch-over is at 0.5 for nearest-mag / linear-mipmap-min, as in the specification) */
        float thresh = (mag_lin && (sm->min_filter == GL_NEAREST_MIPMAP_NEAREST || sm->min_filter == GL_NEAREST_MIPMAP_LINEAR)) ? 0.5f : 0.0f;
        if (ld <= thresh || !need_lod) {
            const drv_image *im = tex->img[face][base];
            if (!im || !im->px) im = img0;
            SAMPLE(im, &s1, s, t, need_lod ? mag_lin : min_lin, unnorm, o);
        } else if (!mipmapped) {
            const drv_image *im = tex->img[face][base];
            if (!im || !im->px) im = img0;
            SAMPLE(im, &s1, s, t, min_lin, unnorm, o);
        } else if (!mip_lin) {
            int lv = (int)pgl_floor(ld + 0.5f);
            lv = lv < 0 ? 0 : lv > nlev - 1 ? nlev - 1 : lv;
            const drv_image *im = tex->img[face][base + lv];
            if (!im || !im->px) im = img0;
            SAMPLE(im, &s1, s, t, min_lin, unnorm, o);
        } else {
            float fl = pgl_floor(ld);
            int lv = (int)fl;
            float f = ld - fl;
            if (lv >= nlev - 1) { lv = nlev - 1; f = 0; }
            if (lv < 0) { lv = 0; f = 0; }
            const drv_image *im = tex->img[face][base + lv];
            if (!im || !im->px) im = img0;
            const drv_image *im2 = f > 0 ? tex->img[face][base + lv + 1] : NULL;
            u32 qa[4], qb[4];
            if (im2 && im2->px && min_lin && sample_fixed(im, &s1, s, t, unnorm, qa) && sample_fixed(im2, &s1, s, t, unnorm, qb)) {
                /* trilinear, the mix of the two levels in integers too (8-bit weight) */
                u32 f8 = (u32)(f * 256.0f + 0.5f), g8 = 256u - f8;
                #define MIX(k) ((float)(u32)(((u64)qa[k] * g8 + (u64)qb[k] * f8) >> 8) * FIX_ONE)
                o[0] = MIX(2); o[1] = MIX(1); o[2] = MIX(0); o[3] = MIX(3);
                #undef MIX
            } else {
                SAMPLE(im, &s1, s, t, min_lin, unnorm, o);
                if (im2 && im2->px) { float o2[4]; SAMPLE(im2, &s1, s, t, min_lin, unnorm, o2); for (int c = 0; c < 4; c++) o[c] += f * (o2[c] - o[c]); }
            }
        }
        if (shadow) {
            float ref = pgl_clampf(co[refc][l], 0.0f, 1.0f);
            if (sm->compare_mode == GL_COMPARE_REF_TO_TEXTURE) {
                /* compare against the nearest texel (bilinear results were already mixed: threshold the depth) */
                float r = (float)compare(sm->compare_func, ref, o[0]);
                o[0] = o[1] = o[2] = r; o[3] = 1.0f;
            }
        }
        for (int c = 0; c < 4; c++) out[c][l] = o[c];
    }
}
