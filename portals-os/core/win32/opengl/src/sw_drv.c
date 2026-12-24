/*
 * sw_drv.c - the software backend of Portals GL (drv.h): resources, the
 * command queue, vertex processing, clipping, triangle setup, tile binning
 * and the tile rasteriser with per-fragment operations.
 *
 * A draw runs the vertex program on batches of 16 vertices (sw_exec.c),
 * assembles triangles (lines and points become two triangles), clips them
 * against the frustum in clip space, and bins each triangle into the 64x64
 * pixel tiles its bounding box touches. flush() rasterises the tiles on all
 * CPUs (plat_parallel; a tile is owned by one thread, so no locks): edge
 * functions in 24.8 fixed point with the top-left fill rule (in GL's y-up
 * window coordinates: left and bottom edges are inclusive, the rule Mesa
 * uses), 4x4 pixel blocks as 16 lanes of four 2x2 quads, a hierarchical
 * depth test per tile and per block, depth interpolated in fixed point,
 * 24-bit depth + 8-bit stencil, early depth/stencil when the fragment
 * program cannot discard or write depth, perspective-correct barycentrics,
 * then the fragment program (the JIT's code, sw_jit.c, or the interpreter),
 * alpha test, blending, logic op and colour mask.
 */
#include "sw.h"

#define L SW_LANES
#define MAX_WORKERS 16
#define ARENA_CHUNK (4u << 20)
#define ARENA_LIMIT (96u << 20)

enum { CMD_TRI, CMD_CLEAR };

typedef struct sw_prim {
    u8  type, front, is_point, pad;
    const sw_state *st;
    const float *v[3], *flat;
    s64 e0[3], ea[3], eb[3];
    double b1[3], b2[3];                     /* b = [0]*px + [1]*py + [2] at pixel centres */
    float z0, dz1, dz2, zoff;
    float iw0, iw1, iw2;
    int minx, miny, maxx, maxy;
    float pc_left, pc_top, pc_inv;
    double zc, zx, zy;                       /* depth at the centre of pixel (x, y) = zc + zx * x + zy * y (offset included) */
    s64 zxf, zyf; int zfix;                  /* the slopes in 24.24 fixed point of 24-bit depth units; zfix: they fit */
} sw_prim;
#define ZFIX_SCALE (16777215.0 * 16777216.0)
#define ZFIX_HALF 8388608.0

typedef struct sw_clearcmd {
    u8 type;
    drv_image *color[PGL_MAX_DRAWBUFS], *depth;
    int what, x0, y0, x1, y1;
    u32 color_px, color_keep;                /* keep: bits of the old pixel that stay (colour mask) */
    u32 zs, zs_keep;
} sw_clearcmd;

typedef struct { void **cmd; int n, cap; } sw_tile;
typedef struct achunk { struct achunk *next; size_t used, size; } achunk;

typedef struct sw_worker {
    sw_reg *regs; int nregs;
    const sw_state *loaded;
    u64 fragments, hiz_blocks, hiz_tiles;
} sw_worker;

typedef struct sw_driver {
    pgl_driver base;
    drv_image *q_color[PGL_MAX_DRAWBUFS], *q_depth;
    int q_w, q_h, tx, ty, queued;
    sw_tile *tiles; int ntiles;
    achunk *chunks; size_t arena_used;
    sw_state *last;
    int state_id;
    sw_reg *vs_regs; int vs_nregs;
    sw_worker w[MAX_WORKERS];
} sw_driver;

static void sw_flush(pgl_driver *d);
int sw_hiz_off;                              /* PGL_HIZ=0: no hierarchical depth (tests compare with and without) */
int sw_zfix_off;                             /* PGL_ZFIX=0: depth interpolated in float as in milestone 1 (for comparisons) */

/* ==== arena ============================================================== */
static void *q_alloc(sw_driver *d, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (!d->chunks || d->chunks->used + n > d->chunks->size) {
        size_t sz = n + 64 > ARENA_CHUNK ? n + 64 : ARENA_CHUNK;
        achunk *c = malloc(48 + sz);
        if (!c) abort();
        c->next = d->chunks; c->used = 0; c->size = sz;
        d->chunks = c;
    }
    void *p = (char *)d->chunks + 32 + d->chunks->used;
    d->chunks->used += n;
    d->arena_used += n;
    return p;
}
static void q_reset(sw_driver *d)
{
    while (d->chunks && d->chunks->next) { achunk *c = d->chunks; d->chunks = c->next; free(c); }
    if (d->chunks) d->chunks->used = 0;
    d->arena_used = 0;
}

/* ==== resources ========================================================== */
/* ==== hierarchical depth ================================================= */
#define HZ_UNKNOWN 0xFFFFFFu
void sw_hiz_reset(drv_image *img)
{
    if (!img || !img->hiz) return;
    for (int i = 0; i < img->hzw * img->hzh; i++) img->hiz[i] = HZ_UNKNOWN;
    int nt = img->htw * ((img->h + SW_TILE - 1) / SW_TILE);
    for (int i = 0; i < nt; i++) { img->hiz_tile[i] = HZ_UNKNOWN; img->hiz_tile_dirty[i] = 0; }
}
static void hiz_alloc(drv_image *i)
{
    if (i->fmt != PGL_FMT_D24S8) return;
    i->hzw = (i->w + 3) / 4; i->hzh = (i->h + 3) / 4; i->htw = (i->w + SW_TILE - 1) / SW_TILE;
    int nt = i->htw * ((i->h + SW_TILE - 1) / SW_TILE);
    i->hiz = malloc(sizeof(u32) * (size_t)i->hzw * (size_t)i->hzh);
    i->hiz_tile = malloc(sizeof(u32) * (size_t)nt);
    i->hiz_tile_dirty = malloc((size_t)nt);
    if (!i->hiz || !i->hiz_tile || !i->hiz_tile_dirty) { free(i->hiz); free(i->hiz_tile); free(i->hiz_tile_dirty); i->hiz = NULL; return; }
    sw_hiz_reset(i);
}
/* the 4x4 block at (bx, by) was written: its largest depth again, from the buffer */
static inline void hiz_block(drv_image *zs, int bx, int by)
{
    u32 m = 0;
    int ye = PGL_MIN(by + 4, zs->h), xe = PGL_MIN(bx + 4, zs->w);
    for (int y = by; y < ye; y++) {
        const u32 *row = zs->px + (size_t)y * zs->w;
        for (int x = bx; x < xe; x++) { u32 v = row[x] >> 8; m = v > m ? v : m; }
    }
    zs->hiz[(by >> 2) * zs->hzw + (bx >> 2)] = m;
    zs->hiz_tile_dirty[(by / SW_TILE) * zs->htw + bx / SW_TILE] = 1;
}
/* the largest depth of a tile, from its blocks when one of them changed */
static inline u32 hiz_tile_max(drv_image *zs, int tx0, int ty0)
{
    int ti = (ty0 / SW_TILE) * zs->htw + tx0 / SW_TILE;
    if (zs->hiz_tile_dirty[ti]) {
        u32 m = 0;
        int y1 = PGL_MIN((ty0 + SW_TILE) >> 2, zs->hzh), x1 = PGL_MIN((tx0 + SW_TILE) >> 2, zs->hzw);
        for (int y = ty0 >> 2; y < y1; y++) { const u32 *r = zs->hiz + y * zs->hzw; for (int x = tx0 >> 2; x < x1; x++) m = r[x] > m ? r[x] : m; }
        zs->hiz_tile[ti] = m; zs->hiz_tile_dirty[ti] = 0;
    }
    return zs->hiz_tile[ti];
}
/* a depth the 24-bit depth of no pixel of the primitive can be below, given the smallest plane value over the pixels */
static inline u32 hiz_floor(double zmin)
{
    zmin -= 4e-6;                                   /* the per-pixel depth is computed in float from float barycentrics */
    if (!(zmin > 0.0)) return 0;
    if (zmin >= 1.0) return 0xFFFFFFu;
    return (u32)(zmin * 16777215.0);                /* rounds down; pgl_z24 rounds to nearest of a value >= zmin + 4e-6 */
}

static drv_image *sw_image_create(pgl_driver *d, int w, int h, int fmt)
{
    (void)d;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return NULL;
    drv_image *i = pgl_zalloc(sizeof *i);
    i->w = w; i->h = h; i->fmt = fmt;
    i->px = pgl_aligned_alloc((size_t)w * h * 4);
    if (!i->px) { free(i); return NULL; }
    hiz_alloc(i);
    return i;
}
/* an image over the caller's pixels (w * h u32, row 0 first, 16-byte aligned): a window surface shared with the compositor */
static drv_image *sw_image_wrap(pgl_driver *d, int w, int h, int fmt, u32 *pixels)
{
    (void)d;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || !pixels || ((uintptr_t)pixels & 3)) return NULL;
    drv_image *i = pgl_zalloc(sizeof *i);
    i->w = w; i->h = h; i->fmt = fmt; i->px = pixels; i->wrapped = 1;
    hiz_alloc(i);
    return i;
}
static void sw_image_destroy(pgl_driver *d, drv_image *img)
{
    if (!img) return;
    sw_flush(d);
    if (!img->wrapped) pgl_aligned_free(img->px);
    free(img->hiz); free(img->hiz_tile); free(img->hiz_tile_dirty);
    free(img);
}
static void sw_image_write(pgl_driver *d, drv_image *img, int x, int y, int w, int h, const u32 *px, int stride)
{
    sw_flush(d);
    sw_hiz_reset(img);
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < 0 || yy >= img->h) continue;
        int x0 = x < 0 ? 0 : x, x1 = x + w > img->w ? img->w : x + w;
        if (x1 > x0) memcpy(img->px + (size_t)yy * img->w + x0, px + (size_t)r * stride + (x0 - x), (size_t)(x1 - x0) * 4);
    }
}
static void sw_image_read(pgl_driver *d, drv_image *img, int x, int y, int w, int h, u32 *px, int stride)
{
    sw_flush(d);
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        u32 *o = px + (size_t)r * stride;
        for (int c = 0; c < w; c++) {
            int xx = x + c;
            o[c] = (yy >= 0 && yy < img->h && xx >= 0 && xx < img->w) ? img->px[(size_t)yy * img->w + xx] : 0;
        }
    }
}
static u32 *sw_image_map(pgl_driver *d, drv_image *img) { sw_flush(d); sw_hiz_reset(img); return img->px; }      /* the caller may write */

static drv_texture *sw_texture_create(pgl_driver *d, int target) { (void)d; drv_texture *t = pgl_zalloc(sizeof *t); t->target = target; return t; }
static void sw_texture_destroy(pgl_driver *d, drv_texture *t) { if (!t) return; sw_flush(d); free(t); }
static void sw_texture_set_image(pgl_driver *d, drv_texture *t, int face, int level, drv_image *img)
{
    if (face < 0 || face >= 6 || level < 0 || level >= PGL_MAX_LEVELS) return;
    if (t->img[face][level] == img) return;
    sw_flush(d);
    t->img[face][level] = img;
}
static drv_program *sw_program_create(pgl_driver *d, const glsl_program *ir)
{
    (void)d;
    drv_program *p = pgl_zalloc(sizeof *p);
    p->gp = ir;
    int mode = sw_jit_mode();
    if (mode != SW_JIT_OFF) {                /* NULL (too deep, no executable memory): the interpreter runs that stage */
        p->jit_vs = sw_jit_compile(&ir->vs, mode == SW_JIT_AVX2);
        p->jit_fs = sw_jit_compile(&ir->fs, mode == SW_JIT_AVX2);
    }
    return p;
}
static void sw_program_destroy(pgl_driver *d, drv_program *p) { if (!p) return; sw_flush(d); sw_jit_free(p->jit_vs); sw_jit_free(p->jit_fs); free(p); }

/* ==== the queue ========================================================== */
static int targets_differ(sw_driver *d, const pgl_draw_state *st)
{
    if (d->q_depth != st->depth || d->q_w != st->fb_width || d->q_h != st->fb_height) return 1;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) if (d->q_color[i] != st->color[i]) return 1;
    return 0;
}
static void set_targets(sw_driver *d, const pgl_draw_state *st)
{
    if (d->queued && targets_differ(d, st)) sw_flush(&d->base);
    if (!d->queued) {
        memcpy(d->q_color, st->color, sizeof d->q_color);
        d->q_depth = st->depth; d->q_w = st->fb_width; d->q_h = st->fb_height;
        d->tx = (d->q_w + SW_TILE - 1) / SW_TILE; d->ty = (d->q_h + SW_TILE - 1) / SW_TILE;
        if (d->tx * d->ty > d->ntiles) {
            d->tiles = realloc(d->tiles, sizeof(sw_tile) * (size_t)(d->tx * d->ty));
            memset(d->tiles + d->ntiles, 0, sizeof(sw_tile) * (size_t)(d->tx * d->ty - d->ntiles));
            d->ntiles = d->tx * d->ty;
        }
    }
}
static void bin(sw_driver *d, void *cmd, int x0, int y0, int x1, int y1)
{
    int tx0 = x0 / SW_TILE, ty0 = y0 / SW_TILE, tx1 = (x1 - 1) / SW_TILE, ty1 = (y1 - 1) / SW_TILE;
    for (int ty = ty0; ty <= ty1; ty++)
        for (int tx = tx0; tx <= tx1; tx++) {
            sw_tile *t = &d->tiles[ty * d->tx + tx];
            if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 64; t->cmd = realloc(t->cmd, sizeof(void *) * (size_t)t->cap); }
            t->cmd[t->n++] = cmd;
        }
    d->queued = 1;
}

static sw_state *snapshot(sw_driver *d, const pgl_draw_state *st)
{
    sw_state *last = d->last;
    if (last && last->s.program == st->program && last->s.nslots == st->nslots) {
        pgl_draw_state tmp = *st;
        tmp.uniforms = last->s.uniforms;
        if (!memcmp(&tmp, &last->s, sizeof tmp) && !memcmp(st->uniforms, last->s.uniforms, sizeof(float[4]) * (size_t)st->nslots)) return last;
    }
    sw_state *s = q_alloc(d, sizeof *s);
    memset(s, 0, sizeof *s);
    s->s = *st;
    float (*u)[4] = q_alloc(d, sizeof(float[4]) * (size_t)(st->nslots + 1));
    memcpy(u, st->uniforms, sizeof(float[4]) * (size_t)st->nslots);
    s->s.uniforms = (const float (*)[4])u;
    const glsl_program *gp = st->program->gp;
    s->gp = gp;
    s->id = ++d->state_id;
    /* post-VS vertex: position, varyings, back colours, point size, clip distances */
    int nback = 0;
    for (int i = 0; i < gp->nvary; i++) s->back_slot[i] = gp->vary[i].back >= 0 ? nback++ : -1;
    s->vary_off = 4;
    s->back_off = s->vary_off + gp->nvary * 4;
    s->psize_off = s->back_off + nback * 4;
    s->clip_off = s->psize_off + 1;
    s->vsize = s->clip_off + 8;
    int zs_on = st->depth && (st->depth_test || st->stencil_test);
    s->early_z = zs_on && !gp->fs.uses_kill && gp->depth_reg < 0 && !st->alpha_test;
    for (int i = 0; i < gp->nfs_in; i++) if (gp->fs_in[i].src == PGL_FIN_FRAGCOORD) s->needs_fragz = 1;
    d->last = s;
    return s;
}

/* ==== triangle setup ===================================================== */
typedef struct { float x, y, z, iw; const float *v; } svert;

static inline s32 fix8(float f) { return (s32)pgl_floor(f * 256.0f + 0.5f); }

static void setup_tri(sw_driver *d, const sw_state *S, const svert *a, const svert *b, const svert *c, const float *flat, int force_front, const sw_prim *ptmpl)
{
    const pgl_draw_state *st = &S->s;
    const svert *v0 = a, *v1 = b, *v2 = c;
    s64 X0 = fix8(v0->x), Y0 = fix8(v0->y), X1 = fix8(v1->x), Y1 = fix8(v1->y), X2 = fix8(v2->x), Y2 = fix8(v2->y);
    s64 area = (X1 - X0) * (Y2 - Y0) - (X2 - X0) * (Y1 - Y0);
    d->base.tris_in++;
    if (area == 0) return;
    int ccw = area > 0, front = force_front ? 1 : (ccw == (st->front_ccw != 0));
    if (!force_front && ((front && (st->cull & 1)) || (!front && (st->cull & 2)))) return;
    if (!ccw) { const svert *t = v1; v1 = v2; v2 = t; s64 q = X1; X1 = X2; X2 = q; q = Y1; Y1 = Y2; Y2 = q; area = -area; }
    /* bounding box of pixel centres, clipped to the framebuffer and the scissor */
    s64 minX = PGL_MIN(X0, PGL_MIN(X1, X2)), maxX = PGL_MAX(X0, PGL_MAX(X1, X2));
    s64 minY = PGL_MIN(Y0, PGL_MIN(Y1, Y2)), maxY = PGL_MAX(Y0, PGL_MAX(Y1, Y2));
    int x0 = (int)((minX - 128 + 255) >> 8), x1 = (int)((maxX - 128) >> 8) + 1;
    int y0 = (int)((minY - 128 + 255) >> 8), y1 = (int)((maxY - 128) >> 8) + 1;
    int cx0 = 0, cy0 = 0, cx1 = st->fb_width, cy1 = st->fb_height;
    if (st->scissor_on) {
        cx0 = PGL_MAX(cx0, st->scissor[0]); cy0 = PGL_MAX(cy0, st->scissor[1]);
        cx1 = PGL_MIN(cx1, st->scissor[0] + st->scissor[2]); cy1 = PGL_MIN(cy1, st->scissor[1] + st->scissor[3]);
    }
    x0 = PGL_MAX(x0, cx0); y0 = PGL_MAX(y0, cy0); x1 = PGL_MIN(x1, cx1); y1 = PGL_MIN(y1, cy1);
    if (x0 >= x1 || y0 >= y1) return;

    sw_prim *p = q_alloc(d, sizeof *p);
    if (ptmpl) *p = *ptmpl; else memset(p, 0, sizeof *p);
    p->type = CMD_TRI; p->front = (u8)front; p->st = S;
    p->v[0] = v0->v; p->v[1] = v1->v; p->v[2] = v2->v; p->flat = flat;
    p->minx = x0; p->miny = y0; p->maxx = x1; p->maxy = y1;
    const s64 PX[3] = { X0, X1, X2 }, PY[3] = { Y0, Y1, Y2 };
    for (int i = 0; i < 3; i++) {
        s64 ax = PX[i], ay = PY[i], bx = PX[(i + 1) % 3], by = PY[(i + 1) % 3];
        s64 dx = bx - ax, dy = by - ay;
        p->e0[i] = dx * (128 - ay) - dy * (128 - ax);
        p->ea[i] = -dy * 256; p->eb[i] = dx * 256;
        if (!(dy < 0 || (dy == 0 && dx > 0))) p->e0[i] -= 1;       /* not a left or bottom edge: exclusive */
    }
    /* barycentric planes at pixel centres (px = x + 0.5): b1 for v1 (edge v2->v0), b2 for v2 (edge v0->v1) */
    double fx0 = (double)X0 / 256.0, fy0 = (double)Y0 / 256.0, fx1 = (double)X1 / 256.0, fy1 = (double)Y1 / 256.0, fx2 = (double)X2 / 256.0, fy2 = (double)Y2 / 256.0;
    double A = (double)area / 65536.0, ia = 1.0 / A;
    p->b1[0] = -(fy0 - fy2) * ia; p->b1[1] = (fx0 - fx2) * ia; p->b1[2] = (-(fx0 - fx2) * fy2 + (fy0 - fy2) * fx2) * ia;
    p->b2[0] = -(fy1 - fy0) * ia; p->b2[1] = (fx1 - fx0) * ia; p->b2[2] = (-(fx1 - fx0) * fy0 + (fy1 - fy0) * fx0) * ia;
    p->z0 = v0->z; p->dz1 = v1->z - v0->z; p->dz2 = v2->z - v0->z;
    p->iw0 = v0->iw; p->iw1 = v1->iw; p->iw2 = v2->iw;
    if (st->offset_fill && !ptmpl) {
        float dzdx = (float)(p->b1[0] * p->dz1 + p->b2[0] * p->dz2), dzdy = (float)(p->b1[1] * p->dz1 + p->b2[1] * p->dz2);
        p->zoff = st->offset_factor * pgl_max(pgl_fabs(dzdx), pgl_fabs(dzdy)) + st->offset_units * (1.0f / 16777216.0f);
    }
    p->zx = p->b1[0] * p->dz1 + p->b2[0] * p->dz2; p->zy = p->b1[1] * p->dz1 + p->b2[1] * p->dz2;
    p->zc = p->z0 + (p->b1[2] + 0.5 * (p->b1[0] + p->b1[1])) * p->dz1 + (p->b2[2] + 0.5 * (p->b2[0] + p->b2[1])) * p->dz2 + p->zoff;
    /* |base| stays below 2^63 / ZFIX_SCALE = 32768 for every block of a 16384 x 16384 target */
    p->zfix = p->zx > -0.5 && p->zx < 0.5 && p->zy > -0.5 && p->zy < 0.5 && p->zc > -8192.0 && p->zc < 8192.0;
    if (p->zfix) { p->zxf = (s64)(p->zx * ZFIX_SCALE); p->zyf = (s64)(p->zy * ZFIX_SCALE); }
    bin(d, p, x0, y0, x1, y1);
    d->base.tris_drawn++;
}

/* ==== clipping =========================================================== */
#define CLIP_USER 6
static inline u32 clip_code(const float *v, const sw_state *S)
{
    float x = v[0], y = v[1], z = v[2], w = v[3];
    u32 c = (x < -w ? 1u : 0) | (x > w ? 2u : 0) | (y < -w ? 4u : 0) | (y > w ? 8u : 0);
    if (!S->s.depth_clamp) c |= (z < (S->s.clip_z01 ? 0.0f : -w) ? 16u : 0) | (z > w ? 32u : 0);
    else c |= (w <= 0 ? 16u : 0);
    if (S->s.clip_planes) for (int i = 0; i < 8; i++) if ((S->s.clip_planes & (1 << i)) && v[S->clip_off + i] < 0) c |= 1u << (CLIP_USER + i);
    return c;
}
static inline float clip_dist(const float *v, int plane, const sw_state *S)
{
    switch (plane) {
    case 0: return v[3] + v[0];
    case 1: return v[3] - v[0];
    case 2: return v[3] + v[1];
    case 3: return v[3] - v[1];
    case 4: return S->s.depth_clamp ? v[3] - 1e-6f : S->s.clip_z01 ? v[2] : v[3] + v[2];
    case 5: return v[3] - v[2];
    default: return v[S->clip_off + plane - CLIP_USER];
    }
}

static inline void to_screen(const sw_state *S, const float *v, svert *o)
{
    const pgl_draw_state *st = &S->s;
    float iw = 1.0f / v[3];
    o->x = (v[0] * iw * 0.5f + 0.5f) * st->vp_w + st->vp_x;
    o->y = (v[1] * iw * 0.5f + 0.5f) * st->vp_h + st->vp_y;
    float z = (st->clip_z01 ? v[2] * iw : v[2] * iw * 0.5f + 0.5f) * (st->depth_far - st->depth_near) + st->depth_near;
    o->z = st->depth_clamp ? pgl_clampf(z, 0.0f, 1.0f) : z;
    o->iw = iw; o->v = v;
}

/* clip a convex polygon against the planes in `codes`; returns the vertex count (new vertices in the arena) */
static int clip_poly(sw_driver *d, const sw_state *S, const float **in, int n, u32 codes, const float **out)
{
    const float *bufa[24], *bufb[24];
    const float **src = bufa, **dst = bufb;
    memcpy(bufa, in, sizeof(float *) * (size_t)n);
    for (int plane = 0; plane < CLIP_USER + 8 && n >= 2; plane++) {
        if (!(codes & (1u << plane))) continue;
        int m = 0;
        for (int i = 0; i < n; i++) {
            const float *a = src[i], *b = src[(i + 1) % n];
            float da = clip_dist(a, plane, S), db = clip_dist(b, plane, S);
            if (da >= 0) dst[m++] = a;
            if ((da >= 0) != (db >= 0)) {
                float t = da / (da - db);
                float *nv = q_alloc(d, sizeof(float) * (size_t)S->vsize);
                /* always interpolate from the inside vertex so both triangles of a shared edge agree */
                if (da >= 0) for (int k = 0; k < S->vsize; k++) nv[k] = a[k] + t * (b[k] - a[k]);
                else { float u = db / (db - da); for (int k = 0; k < S->vsize; k++) nv[k] = b[k] + u * (a[k] - b[k]); }
                dst[m++] = nv;
            }
            if (m >= 22) break;
        }
        n = m;
        const float **t2 = src; src = dst; dst = t2;
    }
    memcpy(out, src, sizeof(float *) * (size_t)n);
    return n;
}

static void do_line(sw_driver *d, const sw_state *S, const float *a, const float *b, const float *flat);
static void do_point(sw_driver *d, const sw_state *S, const float *a);

static void do_tri(sw_driver *d, const sw_state *S, const float *a, const float *b, const float *c, const float *flat)
{
    u32 ca = clip_code(a, S), cb = clip_code(b, S), cc = clip_code(c, S);
    if (ca & cb & cc) { d->base.tris_in++; return; }
    const float *poly[24];
    int n = 3;
    poly[0] = a; poly[1] = b; poly[2] = c;
    if (ca | cb | cc) n = clip_poly(d, S, poly, 3, ca | cb | cc, poly);
    if (n < 3) return;
    svert sv[24];
    for (int i = 0; i < n; i++) to_screen(S, poly[i], &sv[i]);
    const pgl_draw_state *st = &S->s;
    if (st->poly_front != GL_FILL || st->poly_back != GL_FILL) {
        float area = (sv[1].x - sv[0].x) * (sv[2].y - sv[0].y) - (sv[2].x - sv[0].x) * (sv[1].y - sv[0].y);
        int front = (area > 0) == (st->front_ccw != 0);
        if ((front && (st->cull & 1)) || (!front && (st->cull & 2))) return;
        int mode = front ? st->poly_front : st->poly_back;
        if (mode == GL_LINE) { for (int i = 0; i < n; i++) do_line(d, S, poly[i], poly[(i + 1) % n], flat); return; }
        if (mode == GL_POINT) { for (int i = 0; i < n; i++) do_point(d, S, poly[i]); return; }
    }
    for (int i = 1; i + 1 < n; i++) setup_tri(d, S, &sv[0], &sv[i], &sv[i + 1], flat, 0, NULL);
}

static void do_line(sw_driver *d, const sw_state *S, const float *a, const float *b, const float *flat)
{
    u32 ca = clip_code(a, S), cb = clip_code(b, S);
    if (ca & cb) return;
    if (ca | cb) {
        float t0 = 0, t1 = 1;
        for (int plane = 0; plane < CLIP_USER + 8; plane++) {
            if (!((ca | cb) & (1u << plane))) continue;
            float da = clip_dist(a, plane, S), db = clip_dist(b, plane, S);
            if (da < 0 && db < 0) return;
            if (da < 0) t0 = pgl_max(t0, da / (da - db));
            else if (db < 0) t1 = pgl_min(t1, da / (da - db));
        }
        if (t0 > t1) return;
        float *na = q_alloc(d, sizeof(float) * (size_t)S->vsize * 2), *nb = na + S->vsize;
        for (int k = 0; k < S->vsize; k++) { na[k] = a[k] + t0 * (b[k] - a[k]); nb[k] = a[k] + t1 * (b[k] - a[k]); }
        a = na; b = nb;
    }
    svert s0, s1, q[4];
    to_screen(S, a, &s0); to_screen(S, b, &s1);
    float w = pgl_max(S->s.line_width, 1.0f) * 0.5f, dx = s1.x - s0.x, dy = s1.y - s0.y;
    q[0] = s0; q[1] = s1; q[2] = s1; q[3] = s0;
    if (pgl_fabs(dx) >= pgl_fabs(dy)) { q[0].y -= w; q[1].y -= w; q[2].y += w; q[3].y += w; }
    else { q[0].x -= w; q[1].x -= w; q[2].x += w; q[3].x += w; }
    sw_prim t;
    memset(&t, 0, sizeof t);
    if (S->s.offset_line) t.zoff = S->s.offset_units * (1.0f / 16777216.0f);
    setup_tri(d, S, &q[0], &q[1], &q[2], flat, 1, &t);
    setup_tri(d, S, &q[0], &q[2], &q[3], flat, 1, &t);
}

static void do_point(sw_driver *d, const sw_state *S, const float *a)
{
    if (clip_code(a, S) & ~15u) return;               /* clipped by depth or user planes; x/y are scissored */
    if (a[3] <= 0) return;
    svert c, q[4];
    to_screen(S, a, &c);
    float size = S->s.program_point_size ? a[S->psize_off] : S->s.point_size;
    if (!(size >= 1.0f)) size = 1.0f;
    if (size > 2048.0f) size = 2048.0f;
    float h = size * 0.5f, cx = c.x, cy = c.y;
    if (size == 1.0f) { cx = pgl_floor(cx) + 0.5f; cy = pgl_floor(cy) + 0.5f; }
    if (cx + h < 0 || cy + h < 0 || cx - h > (float)S->s.fb_width || cy - h > (float)S->s.fb_height) return;
    q[0] = c; q[1] = c; q[2] = c; q[3] = c;
    q[0].x = cx - h; q[0].y = cy - h; q[1].x = cx + h; q[1].y = cy - h; q[2].x = cx + h; q[2].y = cy + h; q[3].x = cx - h; q[3].y = cy + h;
    sw_prim t;
    memset(&t, 0, sizeof t);
    t.is_point = 1; t.pc_left = cx - h; t.pc_top = cy + h; t.pc_inv = 1.0f / size;
    if (S->s.offset_point) t.zoff = S->s.offset_units * (1.0f / 16777216.0f);
    setup_tri(d, S, &q[0], &q[1], &q[2], a, 1, &t);
    setup_tri(d, S, &q[0], &q[2], &q[3], a, 1, &t);
}

/* ==== draw: vertex processing and primitive assembly ===================== */
static void sw_draw(pgl_driver *drv, const pgl_draw_state *st, const pgl_draw *dr)
{
    sw_driver *d = (sw_driver *)drv;
    if (!st->program || (!st->color[0] && !st->depth)) return;
    if (dr->count <= 0 || dr->nverts <= 0 || st->fb_width <= 0 || st->fb_height <= 0) return;
    set_targets(d, st);
    if (d->arena_used > ARENA_LIMIT) { sw_flush(drv); set_targets(d, st); }
    sw_state *S = snapshot(d, st);
    const glsl_program *gp = S->gp;
    if (gp->pos_reg < 0) return;

    /* 1. the vertex program, 16 vertices at a time */
    int nv = dr->nverts, vs = S->vsize;
    float *vb = q_alloc(d, sizeof(float) * (size_t)vs * (size_t)nv);
    if (d->vs_nregs < gp->vs.nregs + 1) {
        pgl_aligned_free(d->vs_regs);
        d->vs_nregs = gp->vs.nregs + 64;
        d->vs_regs = pgl_aligned_alloc(sizeof(sw_reg) * (size_t)d->vs_nregs);
    }
    sw_reg *R = d->vs_regs;
    sw_ir_load(&gp->vs, R, S->s.uniforms);
    sw_ir_env env;
    memset(&env, 0, sizeof env);
    env.uniforms = S->s.uniforms; env.fragment = 0; env.ddy_sign = 1; env.tex_ctx = S; env.tex = sw_tex_sample;
    for (int base = 0; base < nv; base += L) {
        int cnt = nv - base < L ? nv - base : L;
        for (int i = 0; i < gp->nvs_in; i++) {
            sw_reg *r = &R[gp->vs_in[i].reg];
            int src = gp->vs_in[i].src;
            if (src == PGL_ATTR_VERTEXID) { for (int l = 0; l < L; l++) r->r[0][l] = (float)(dr->vertex_id_base + base + l); continue; }
            if (src == PGL_ATTR_INSTANCEID) { for (int l = 0; l < L; l++) r->r[0][l] = (float)dr->instance_id; continue; }
            const float (*stream)[4] = dr->attr[src];
            if (stream) {
                for (int l = 0; l < cnt; l++) { const float *a = stream[base + l]; r->r[0][l] = a[0]; r->r[1][l] = a[1]; r->r[2][l] = a[2]; r->r[3][l] = a[3]; }
                for (int l = cnt; l < L; l++) { r->r[0][l] = r->r[1][l] = r->r[2][l] = 0; r->r[3][l] = 1; }
            } else {
                const float *a = dr->attr_const[src];
                for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) r->r[c][l] = a[c];
            }
        }
        sw_run(st->program->jit_vs, &gp->vs, R, &env);
        for (int l = 0; l < cnt; l++) {
            float *o = vb + (size_t)(base + l) * vs;
            const sw_reg *pr = &R[gp->pos_reg];
            o[0] = pr->r[0][l]; o[1] = pr->r[1][l]; o[2] = pr->r[2][l]; o[3] = pr->r[3][l];
            for (int s = 0; s < gp->nvary; s++) {
                float *q = o + S->vary_off + s * 4;
                if (gp->vary[s].reg >= 0) { const sw_reg *vr = &R[gp->vary[s].reg]; q[0] = vr->r[0][l]; q[1] = vr->r[1][l]; q[2] = vr->r[2][l]; q[3] = vr->r[3][l]; }
                else { q[0] = q[1] = q[2] = 0; q[3] = 1; }
                if (S->back_slot[s] >= 0) {
                    const sw_reg *br = &R[gp->vary[s].back];
                    float *bq = o + S->back_off + S->back_slot[s] * 4;
                    bq[0] = br->r[0][l]; bq[1] = br->r[1][l]; bq[2] = br->r[2][l]; bq[3] = br->r[3][l];
                }
            }
            o[S->psize_off] = gp->psize_reg >= 0 ? R[gp->psize_reg].r[0][l] : 1.0f;
            for (int k = 0; k < 8; k++) o[S->clip_off + k] = gp->clipdist_reg >= 0 ? R[gp->clipdist_reg + k].r[0][l] : 0.0f;
        }
    }

    /* 2. primitives */
    const u32 *ix = dr->indices;
    int n = dr->count;
    #define V(i) (vb + (size_t)(ix ? (ix[i] < (u32)nv ? ix[i] : 0) : (u32)(i)) * vs)
    int ff = st->flat_first != 0;
    switch (dr->mode) {
    case GL_POINTS: for (int i = 0; i < n; i++) do_point(d, S, V(i)); break;
    case GL_LINES: for (int i = 0; i + 1 < n; i += 2) do_line(d, S, V(i), V(i + 1), V(i + 1 - ff)); break;
    case GL_LINE_STRIP: for (int i = 0; i + 1 < n; i++) do_line(d, S, V(i), V(i + 1), V(i + 1 - ff)); break;
    case GL_LINE_LOOP:
        for (int i = 0; i + 1 < n; i++) do_line(d, S, V(i), V(i + 1), V(i + 1 - ff));
        if (n > 2) do_line(d, S, V(n - 1), V(0), ff ? V(n - 1) : V(0));
        break;
    case GL_TRIANGLES: for (int i = 0; i + 2 < n; i += 3) do_tri(d, S, V(i), V(i + 1), V(i + 2), V(ff ? i : i + 2)); break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) { if (i & 1) do_tri(d, S, V(i + 1), V(i), V(i + 2), V(ff ? i : i + 2)); else do_tri(d, S, V(i), V(i + 1), V(i + 2), V(ff ? i : i + 2)); }
        break;
    case GL_TRIANGLE_FAN: for (int i = 1; i + 1 < n; i++) do_tri(d, S, V(0), V(i), V(i + 1), V(ff ? i : i + 1)); break;
    case GL_POLYGON: for (int i = 1; i + 1 < n; i++) do_tri(d, S, V(i), V(i + 1), V(0), V(0)); break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4) { do_tri(d, S, V(i), V(i + 1), V(i + 2), V(i + 3)); do_tri(d, S, V(i), V(i + 2), V(i + 3), V(i + 3)); }
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2) { do_tri(d, S, V(i), V(i + 1), V(i + 3), V(i + 3)); do_tri(d, S, V(i), V(i + 3), V(i + 2), V(i + 3)); }
        break;
    }
    #undef V
}

/* ==== per-fragment operations ============================================ */
static const u8 lane_dx[L] = { 0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3 };
static const u8 lane_dy[L] = { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3 };

static inline int cmp_func(int func, u32 a, u32 b)       /* a = incoming/reference, b = stored */
{
    switch (func) {
    case GL_NEVER: return 0;
    case GL_LESS: return a < b;
    case GL_EQUAL: return a == b;
    case GL_LEQUAL: return a <= b;
    case GL_GREATER: return a > b;
    case GL_NOTEQUAL: return a != b;
    case GL_GEQUAL: return a >= b;
    default: return 1;
    }
}
static inline u32 stencil_op(int op, u32 s, u32 ref)
{
    switch (op) {
    case GL_ZERO: return 0;
    case GL_REPLACE: return ref;
    case GL_INCR: return s < 255 ? s + 1 : 255;
    case GL_DECR: return s > 0 ? s - 1 : 0;
    case GL_INVERT: return ~s & 255;
    case GL_INCR_WRAP: return (s + 1) & 255;
    case GL_DECR_WRAP: return (s - 1) & 255;
    default: return s;
    }
}

/* depth and stencil for the lanes in cov; returns the lanes that pass (buffers updated) */
static u32 zs_test(const pgl_draw_state *st, drv_image *zs, int bx, int by, u32 cov, const u32 *zi, int front)
{
    const pgl_stencil_side *ss = &st->stencil[front ? 0 : 1];
    int dfunc = st->depth_func, dt = st->depth_test, dw = st->depth_write, stt = st->stencil_test;
    u32 out = cov;
    if (dt && !stt && dfunc == GL_LESS) {             /* the common case */
        for (int l = 0; l < L; l++) {
            if (!(cov & (1u << l))) continue;
            u32 *p = &zs->px[(size_t)(by + lane_dy[l]) * zs->w + bx + lane_dx[l]];
            if (zi[l] < (*p >> 8)) { if (dw) *p = (zi[l] << 8) | (*p & 255); }
            else out &= ~(1u << l);
        }
        if (dw && out && zs->hiz) hiz_block(zs, bx, by);
        return out;
    }
    for (int l = 0; l < L; l++) {
        if (!(cov & (1u << l))) continue;
        u32 *p = &zs->px[(size_t)(by + lane_dy[l]) * zs->w + bx + lane_dx[l]];
        u32 v = *p, dv = v >> 8, s = v & 255, ns = s;
        int pass = 1;
        if (stt && !cmp_func(ss->func, ss->ref & ss->mask, s & ss->mask)) { ns = stencil_op(ss->sfail, s, ss->ref); pass = 0; }
        else {
            int zp = dt ? cmp_func(dfunc, zi[l], dv) : 1;
            if (!zp) { pass = 0; if (stt) ns = stencil_op(ss->zfail, s, ss->ref); }
            else { if (stt) ns = stencil_op(ss->zpass, s, ss->ref); if (dt && dw) dv = zi[l]; }
        }
        if (stt) s = (ns & ss->wmask) | (s & ~(u32)ss->wmask);
        *p = (dv << 8) | (s & 255);
        if (!pass) out &= ~(1u << l);
    }
    if (dt && dw && out && zs->hiz) hiz_block(zs, bx, by);
    return out;
}

static inline void blend_factor(int f, const float *s, const float *d, const float *cc, float *o, int alpha_only)
{
    float r = 1, g = 1, b = 1, a = 1;
    switch (f) {
    case GL_ZERO: r = g = b = a = 0; break;
    case GL_ONE: break;
    case GL_SRC_COLOR: r = s[0]; g = s[1]; b = s[2]; a = s[3]; break;
    case GL_ONE_MINUS_SRC_COLOR: r = 1 - s[0]; g = 1 - s[1]; b = 1 - s[2]; a = 1 - s[3]; break;
    case GL_DST_COLOR: r = d[0]; g = d[1]; b = d[2]; a = d[3]; break;
    case GL_ONE_MINUS_DST_COLOR: r = 1 - d[0]; g = 1 - d[1]; b = 1 - d[2]; a = 1 - d[3]; break;
    case GL_SRC_ALPHA: r = g = b = a = s[3]; break;
    case GL_ONE_MINUS_SRC_ALPHA: r = g = b = a = 1 - s[3]; break;
    case GL_DST_ALPHA: r = g = b = a = d[3]; break;
    case GL_ONE_MINUS_DST_ALPHA: r = g = b = a = 1 - d[3]; break;
    case GL_CONSTANT_COLOR: r = cc[0]; g = cc[1]; b = cc[2]; a = cc[3]; break;
    case GL_ONE_MINUS_CONSTANT_COLOR: r = 1 - cc[0]; g = 1 - cc[1]; b = 1 - cc[2]; a = 1 - cc[3]; break;
    case GL_CONSTANT_ALPHA: r = g = b = a = cc[3]; break;
    case GL_ONE_MINUS_CONSTANT_ALPHA: r = g = b = a = 1 - cc[3]; break;
    case GL_SRC_ALPHA_SATURATE: r = g = b = pgl_min(s[3], 1 - d[3]); a = 1; break;
    }
    if (alpha_only) o[3] = a; else { o[0] = r; o[1] = g; o[2] = b; }
}
static inline float blend_eq(int eq, float s, float d, float sf, float df)
{
    switch (eq) {
    case GL_FUNC_SUBTRACT: return s * sf - d * df;
    case GL_FUNC_REVERSE_SUBTRACT: return d * df - s * sf;
    case GL_MIN: return pgl_min(s, d);
    case GL_MAX: return pgl_max(s, d);
    default: return s * sf + d * df;
    }
}
static inline u32 logic_op(int op, u32 s, u32 d)
{
    switch (op) {
    case GL_CLEAR: return 0;
    case GL_AND: return s & d;
    case GL_AND_REVERSE: return s & ~d;
    case GL_COPY: return s;
    case GL_AND_INVERTED: return ~s & d;
    case GL_NOOP: return d;
    case GL_XOR: return s ^ d;
    case GL_OR: return s | d;
    case GL_NOR: return ~(s | d);
    case GL_EQUIV: return ~(s ^ d);
    case GL_INVERT: return ~d;
    case GL_OR_REVERSE: return s | ~d;
    case GL_COPY_INVERTED: return ~s;
    case GL_OR_INVERTED: return ~s | d;
    case GL_NAND: return ~(s & d);
    case GL_SET: return 0xFFFFFFFFu;
    }
    return s;
}

static void write_color(const pgl_draw_state *st, drv_image *img, int bx, int by, u32 cov, const sw_reg *c)
{
    u32 keep = 0;
    if (!(st->color_mask & 1)) keep |= 0x00FF0000u;
    if (!(st->color_mask & 2)) keep |= 0x0000FF00u;
    if (!(st->color_mask & 4)) keep |= 0x000000FFu;
    if (!(st->color_mask & 8)) keep |= 0xFF000000u;
    if (keep == 0xFFFFFFFFu) return;
    int blend = st->blend && !st->logic_op_on;
    u32 px[L];
    if (!blend) {
        for (int l = 0; l < L; l++)
            px[l] = (pgl_unorm8(c->r[3][l]) << 24) | (pgl_unorm8(c->r[0][l]) << 16) | (pgl_unorm8(c->r[1][l]) << 8) | pgl_unorm8(c->r[2][l]);
    }
    for (int l = 0; l < L; l++) {
        if (!(cov & (1u << l))) continue;
        u32 *p = &img->px[(size_t)(by + lane_dy[l]) * img->w + bx + lane_dx[l]];
        u32 dpx = *p, o;
        if (blend) {
            float s[4] = { pgl_clampf(c->r[0][l], 0, 1), pgl_clampf(c->r[1][l], 0, 1), pgl_clampf(c->r[2][l], 0, 1), pgl_clampf(c->r[3][l], 0, 1) };
            float dc[4] = { (float)((dpx >> 16) & 255) * (1.0f / 255.0f), (float)((dpx >> 8) & 255) * (1.0f / 255.0f), (float)(dpx & 255) * (1.0f / 255.0f), (float)(dpx >> 24) * (1.0f / 255.0f) };
            float sf[4], df[4], r[4];
            blend_factor(st->blend_src_rgb, s, dc, st->blend_color, sf, 0); blend_factor(st->blend_src_a, s, dc, st->blend_color, sf, 1);
            blend_factor(st->blend_dst_rgb, s, dc, st->blend_color, df, 0); blend_factor(st->blend_dst_a, s, dc, st->blend_color, df, 1);
            for (int k = 0; k < 3; k++) r[k] = blend_eq(st->blend_eq_rgb, s[k], dc[k], sf[k], df[k]);
            r[3] = blend_eq(st->blend_eq_a, s[3], dc[3], sf[3], df[3]);
            o = (pgl_unorm8(r[3]) << 24) | (pgl_unorm8(r[0]) << 16) | (pgl_unorm8(r[1]) << 8) | pgl_unorm8(r[2]);
        } else {
            o = px[l];
            if (st->logic_op_on) o = logic_op(st->logic_op, o, dpx);
        }
        *p = (o & ~keep) | (dpx & keep);
    }
}

static void shade_block(sw_worker *W, const sw_prim *p, int bx, int by, u32 cov)
{
    const sw_state *S = p->st;
    const pgl_draw_state *st = &S->s;
    const glsl_program *gp = S->gp;
    float b1[L], b2[L], z[L];
    u32 zi[L];
    drv_image *zs = st->depth;
    int zs_on = zs && (st->depth_test || st->stencil_test);
    /* Depth first, in integers: the depth plane in 24.24 fixed point from the block's origin (float operations are
     * what an emulated CPU is slowest at, and most blocks of a scene with overdraw end right here, in the early
     * depth test). Steep planes (more than half the depth range per pixel) and programs that read gl_FragCoord.z take the
     * float way below. */
    int zfix = p->zfix && !S->needs_fragz && !sw_zfix_off;
    if (zfix) {
        s64 base = (s64)((p->zc + p->zx * (double)bx + p->zy * (double)by) * ZFIX_SCALE + ZFIX_HALF);
        for (int l = 0; l < L; l++) {
            s64 v = (base + p->zxf * lane_dx[l] + p->zyf * lane_dy[l]) >> 24;
            zi[l] = v < 0 ? 0u : v > 0xFFFFFF ? 0xFFFFFFu : (u32)v;
        }
        if (zs_on && S->early_z) { cov = zs_test(st, zs, bx, by, cov, zi, p->front); if (!cov) return; }
    }
    {
        double cx = (double)bx + 0.5, cy = (double)by + 0.5;
        float b1o = (float)(p->b1[0] * cx + p->b1[1] * cy + p->b1[2]), b2o = (float)(p->b2[0] * cx + p->b2[1] * cy + p->b2[2]);
        float b1x = (float)p->b1[0], b1y = (float)p->b1[1], b2x = (float)p->b2[0], b2y = (float)p->b2[1];
        for (int l = 0; l < L; l++) {
            float dx = (float)lane_dx[l], dy = (float)lane_dy[l];
            b1[l] = b1o + b1x * dx + b1y * dy; b2[l] = b2o + b2x * dx + b2y * dy;
        }
        if (!zfix) {
            for (int l = 0; l < L; l++) {
                float zz = p->z0 + b1[l] * p->dz1 + b2[l] * p->dz2 + p->zoff;
                z[l] = pgl_clampf(zz, 0.0f, 1.0f);
                zi[l] = pgl_z24(z[l]);
            }
            if (zs_on && S->early_z) { cov = zs_test(st, zs, bx, by, cov, zi, p->front); if (!cov) return; }
        }
    }
    int any_color = 0;
    for (int k = 0; k < PGL_MAX_DRAWBUFS; k++) if (st->color[k]) any_color = 1;
    if (S->early_z && (!any_color || !st->color_mask)) return;       /* depth-only pass */

    if (W->loaded != S) {
        if (W->nregs < gp->fs.nregs + 1) {
            pgl_aligned_free(W->regs);
            W->nregs = gp->fs.nregs + 64;
            W->regs = pgl_aligned_alloc(sizeof(sw_reg) * (size_t)W->nregs);
        }
        sw_ir_load(&gp->fs, W->regs, st->uniforms);
        W->loaded = S;
    }
    sw_reg *R = W->regs;
    /* perspective-correct barycentrics */
    float l1[L], l2[L], iw[L];
    if (p->iw0 == p->iw1 && p->iw0 == p->iw2) { for (int l = 0; l < L; l++) { l1[l] = b1[l]; l2[l] = b2[l]; iw[l] = p->iw0; } }
    else {
        float d1 = p->iw1 - p->iw0, d2 = p->iw2 - p->iw0, w1 = p->iw1, w2 = p->iw2;
        for (int l = 0; l < L; l++) {
            float q = p->iw0 + b1[l] * d1 + b2[l] * d2;
            float r = 1.0f / q;
            iw[l] = q; l1[l] = b1[l] * w1 * r; l2[l] = b2[l] * w2 * r;
        }
    }
    for (int i = 0; i < gp->nfs_in; i++) {
        sw_reg *r = &R[gp->fs_in[i].reg];
        int src = gp->fs_in[i].src;
        if (src >= PGL_FIN_FRAGCOORD) {
            if (src == PGL_FIN_FRAGCOORD) {
                for (int l = 0; l < L; l++) { r->r[0][l] = (float)(bx + lane_dx[l]) + 0.5f; r->r[1][l] = (float)(by + lane_dy[l]) + 0.5f; r->r[2][l] = z[l]; r->r[3][l] = iw[l]; }
            } else if (src == PGL_FIN_FACING) { float f = p->front ? 1.0f : 0.0f; for (int l = 0; l < L; l++) r->r[0][l] = f; }
            else if (src == PGL_FIN_POINTCOORD) {
                for (int l = 0; l < L; l++) {
                    r->r[0][l] = p->is_point ? ((float)(bx + lane_dx[l]) + 0.5f - p->pc_left) * p->pc_inv : 0.0f;
                    r->r[1][l] = p->is_point ? (p->pc_top - ((float)(by + lane_dy[l]) + 0.5f)) * p->pc_inv : 0.0f;
                }
            }
            continue;
        }
        int flags = gp->vary[src].flags;
        int off = S->vary_off + src * 4;
        if (!p->front && st->two_side && S->back_slot[src] >= 0) off = S->back_off + S->back_slot[src] * 4;
        if ((flags & PGL_VARY_FLAT) || ((flags & PGL_VARY_COLOR) && st->flatshade)) {
            const float *a = p->flat + off;
            for (int c = 0; c < 4; c++) { float v = a[c]; float *o = r->r[c]; for (int l = 0; l < L; l++) o[l] = v; }
            continue;
        }
        const float *a0 = p->v[0] + off, *a1 = p->v[1] + off, *a2 = p->v[2] + off;
        const float *u1 = (flags & PGL_VARY_NOPERSP) ? b1 : l1, *u2 = (flags & PGL_VARY_NOPERSP) ? b2 : l2;
        int nc = gp->vary[src].ncomp;
        for (int c = 0; c < nc; c++) {
            float v0 = a0[c], d1 = a1[c] - v0, d2 = a2[c] - v0;
            float *o = r->r[c];
            for (int l = 0; l < L; l++) o[l] = v0 + u1[l] * d1 + u2[l] * d2;
        }
    }
    sw_ir_env env;
    env.uniforms = st->uniforms; env.fragment = 1; env.ddy_sign = 1.0f; env.tex_ctx = (void *)S; env.tex = sw_tex_sample;
    sw_run(st->program->jit_fs, &gp->fs, R, &env);
    if (gp->fs.uses_kill) { for (int l = 0; l < L; l++) if (env.kill[l]) cov &= ~(1u << l); if (!cov) return; }
    const sw_reg *c0 = gp->color_reg[0] >= 0 ? &R[gp->color_reg[0]] : NULL;
    if (st->alpha_test && c0) {
        u32 ref = pgl_unorm8(st->alpha_ref);
        for (int l = 0; l < L; l++) if ((cov & (1u << l)) && !cmp_func(st->alpha_func, pgl_unorm8(c0->r[3][l]), ref)) cov &= ~(1u << l);
        if (!cov) return;
    }
    if (zs_on && !S->early_z) {
        if (gp->depth_reg >= 0) { const float *dz = R[gp->depth_reg].r[0]; for (int l = 0; l < L; l++) zi[l] = pgl_z24(dz[l]); }
        cov = zs_test(st, zs, bx, by, cov, zi, p->front);
        if (!cov) return;
    }
    W->fragments += (u64)__builtin_popcount(cov);
    for (int k = 0; k < PGL_MAX_DRAWBUFS; k++) {
        if (!st->color[k]) continue;
        int reg = gp->frag_broadcast ? gp->color_reg[0] : gp->color_reg[k];
        if (reg < 0) continue;
        write_color(st, st->color[k], bx, by, cov, &R[reg]);
    }
}

static void raster_tri(sw_worker *W, const sw_prim *p, int tx0, int ty0, int tx1, int ty1)
{
    int x0 = PGL_MAX(p->minx, tx0), y0 = PGL_MAX(p->miny, ty0), x1 = PGL_MIN(p->maxx, tx1), y1 = PGL_MIN(p->maxy, ty1);
    if (x0 >= x1 || y0 >= y1) return;
    s64 ea0 = p->ea[0], ea1 = p->ea[1], ea2 = p->ea[2], eb0 = p->eb[0], eb1 = p->eb[1], eb2 = p->eb[2];
    s64 m0 = (ea0 > 0 ? ea0 * 3 : 0) + (eb0 > 0 ? eb0 * 3 : 0), m1 = (ea1 > 0 ? ea1 * 3 : 0) + (eb1 > 0 ? eb1 * 3 : 0), m2 = (ea2 > 0 ? ea2 * 3 : 0) + (eb2 > 0 ? eb2 * 3 : 0);
    /* hierarchical depth: with a LESS / LEQUAL test and no stencil, a block (or the whole tile) whose largest
     * stored depth is below every depth the triangle can have there fails as a whole - nothing is shaded */
    const pgl_draw_state *st = &p->st->s;
    drv_image *hz = st->depth && st->depth->hiz && st->depth_test && !st->stencil_test && (st->depth_func == GL_LESS || st->depth_func == GL_LEQUAL) && p->st->gp->depth_reg < 0 && !sw_hiz_off ? st->depth : NULL;
    int hz_eq = hz && st->depth_func == GL_LESS;     /* LESS: fails when equal too */
    double hzmin = 0;
    if (hz) {
        hzmin = (p->zx < 0 ? p->zx * 3 : 0) + (p->zy < 0 ? p->zy * 3 : 0);
        if ((x1 - x0) * (y1 - y0) >= 512) {         /* worth a look at the whole tile */
            u32 tmax = hiz_tile_max(hz, tx0, ty0);
            double zmin = p->zc + (p->zx < 0 ? p->zx * (x1 - 1) : p->zx * x0) + (p->zy < 0 ? p->zy * (y1 - 1) : p->zy * y0);
            u32 zf = hiz_floor(zmin);
            if (hz_eq ? zf >= tmax : zf > tmax) { W->hiz_tiles++; return; }
        }
    }
    for (int by = y0 & ~3; by < y1; by += 4) {
        s64 r0 = p->e0[0] + eb0 * by, r1 = p->e0[1] + eb1 * by, r2 = p->e0[2] + eb2 * by;
        for (int bx = x0 & ~3; bx < x1; bx += 4) {
            s64 e0 = r0 + ea0 * bx, e1 = r1 + ea1 * bx, e2 = r2 + ea2 * bx;
            if (e0 + m0 < 0 || e1 + m1 < 0 || e2 + m2 < 0) continue;
            u32 cov = 0;
            for (int l = 0; l < L; l++) {
                int dx = lane_dx[l], dy = lane_dy[l];
                s64 a = e0 + ea0 * dx + eb0 * dy, b = e1 + ea1 * dx + eb1 * dy, c = e2 + ea2 * dx + eb2 * dy;
                cov |= (u32)((a | b | c) >= 0) << l;
            }
            if (bx < x0 || by < y0 || bx + 4 > x1 || by + 4 > y1)
                for (int l = 0; l < L; l++) { int x = bx + lane_dx[l], y = by + lane_dy[l]; if (x < x0 || x >= x1 || y < y0 || y >= y1) cov &= ~(1u << l); }
            if (!cov) continue;
            if (hz) {
                u32 zf = hiz_floor(p->zc + p->zx * bx + p->zy * by + hzmin), bmax = hz->hiz[(by >> 2) * hz->hzw + (bx >> 2)];
                if (hz_eq ? zf >= bmax : zf > bmax) { W->hiz_blocks++; continue; }
            }
            shade_block(W, p, bx, by, cov);
        }
    }
}

static void do_clear(const sw_clearcmd *c, int tx0, int ty0, int tx1, int ty1)
{
    int x0 = PGL_MAX(c->x0, tx0), y0 = PGL_MAX(c->y0, ty0), x1 = PGL_MIN(c->x1, tx1), y1 = PGL_MIN(c->y1, ty1);
    if (x0 >= x1 || y0 >= y1) return;
    if (c->what & PGL_CLEAR_COLOR)
        for (int k = 0; k < PGL_MAX_DRAWBUFS; k++) {
            drv_image *img = c->color[k];
            if (!img) continue;
            for (int y = y0; y < y1 && y < img->h; y++) {
                u32 *row = img->px + (size_t)y * img->w;
                int xe = PGL_MIN(x1, img->w);
                if (!c->color_keep) for (int x = x0; x < xe; x++) row[x] = c->color_px;
                else for (int x = x0; x < xe; x++) row[x] = (row[x] & c->color_keep) | (c->color_px & ~c->color_keep);
            }
        }
    if ((c->what & (PGL_CLEAR_DEPTH | PGL_CLEAR_STENCIL)) && c->depth) {
        drv_image *img = c->depth;
        for (int y = y0; y < y1 && y < img->h; y++) {
            u32 *row = img->px + (size_t)y * img->w;
            int xe = PGL_MIN(x1, img->w);
            if (!c->zs_keep) for (int x = x0; x < xe; x++) row[x] = c->zs;
            else for (int x = x0; x < xe; x++) row[x] = (row[x] & c->zs_keep) | (c->zs & ~c->zs_keep);
        }
        if (img->hiz && (c->zs_keep & 0xFFFFFF00u) != 0xFFFFFF00u) {
            int whole = !(c->zs_keep & 0xFFFFFF00u) && x0 == tx0 && y0 == ty0 && x1 == tx1 && y1 == ty1;
            if (whole) {                                   /* the common case: the whole tile has one depth now */
                int by1 = PGL_MIN((ty1 + 3) >> 2, img->hzh), bx1 = PGL_MIN((tx1 + 3) >> 2, img->hzw);
                for (int y = ty0 >> 2; y < by1; y++) for (int x = tx0 >> 2; x < bx1; x++) img->hiz[y * img->hzw + x] = c->zs >> 8;
                int ti = (ty0 / SW_TILE) * img->htw + tx0 / SW_TILE;
                img->hiz_tile[ti] = c->zs >> 8; img->hiz_tile_dirty[ti] = 0;
            } else for (int y = y0 & ~3; y < y1 && y < img->h; y += 4) for (int x = x0 & ~3; x < x1 && x < img->w; x += 4) hiz_block(img, x, y);
        }
    }
}

static void tile_task(void *ctx, int index, int worker)
{
    sw_driver *d = ctx;
    sw_tile *t = &d->tiles[index];
    if (!t->n) return;
    sw_worker *W = &d->w[worker < MAX_WORKERS ? worker : 0];
    int tx0 = (index % d->tx) * SW_TILE, ty0 = (index / d->tx) * SW_TILE;
    int tx1 = PGL_MIN(tx0 + SW_TILE, d->q_w), ty1 = PGL_MIN(ty0 + SW_TILE, d->q_h);
    for (int i = 0; i < t->n; i++) {
        u8 type = *(u8 *)t->cmd[i];
        if (type == CMD_TRI) raster_tri(W, t->cmd[i], tx0, ty0, tx1, ty1);
        else do_clear(t->cmd[i], tx0, ty0, tx1, ty1);
    }
    t->n = 0;
}

static void sw_flush(pgl_driver *drv)
{
    sw_driver *d = (sw_driver *)drv;
    if (!d->queued) return;
    plat_parallel(tile_task, d, d->tx * d->ty);
    for (int i = 0; i < MAX_WORKERS; i++) {
        sw_worker *w = &d->w[i];
        w->loaded = NULL; drv->fragments += w->fragments; drv->hiz_blocks += w->hiz_blocks; drv->hiz_tiles += w->hiz_tiles;
        w->fragments = w->hiz_blocks = w->hiz_tiles = 0;
    }
    d->queued = 0;
    d->last = NULL;
    q_reset(d);
}

static void sw_clear(pgl_driver *drv, const pgl_draw_state *st, int what, const float color[4], float depth, int stencil, int stencil_mask)
{
    sw_driver *d = (sw_driver *)drv;
    if (st->fb_width <= 0 || st->fb_height <= 0) return;
    set_targets(d, st);
    sw_clearcmd *c = q_alloc(d, sizeof *c);
    memset(c, 0, sizeof *c);
    c->type = CMD_CLEAR; c->what = what;
    memcpy(c->color, st->color, sizeof c->color);
    c->depth = st->depth;
    c->x0 = 0; c->y0 = 0; c->x1 = st->fb_width; c->y1 = st->fb_height;
    if (st->scissor_on) {
        c->x0 = PGL_MAX(0, st->scissor[0]); c->y0 = PGL_MAX(0, st->scissor[1]);
        c->x1 = PGL_MIN(c->x1, st->scissor[0] + st->scissor[2]); c->y1 = PGL_MIN(c->y1, st->scissor[1] + st->scissor[3]);
    }
    if (c->x0 >= c->x1 || c->y0 >= c->y1) return;
    c->color_px = (pgl_unorm8(color[3]) << 24) | (pgl_unorm8(color[0]) << 16) | (pgl_unorm8(color[1]) << 8) | pgl_unorm8(color[2]);
    if (!(st->color_mask & 1)) c->color_keep |= 0x00FF0000u;
    if (!(st->color_mask & 2)) c->color_keep |= 0x0000FF00u;
    if (!(st->color_mask & 4)) c->color_keep |= 0x000000FFu;
    if (!(st->color_mask & 8)) c->color_keep |= 0xFF000000u;
    c->zs = (pgl_z24(depth) << 8) | ((u32)stencil & 255);
    c->zs_keep = 0;
    if (!(what & PGL_CLEAR_DEPTH) || !st->depth_write) c->zs_keep |= 0xFFFFFF00u;
    if (!(what & PGL_CLEAR_STENCIL)) c->zs_keep |= 0xFFu; else c->zs_keep |= (~(u32)stencil_mask) & 0xFFu;
    if (c->zs_keep == 0xFFFFFFFFu) c->what &= ~(PGL_CLEAR_DEPTH | PGL_CLEAR_STENCIL);
    if (c->color_keep == 0xFFFFFFFFu) c->what &= ~PGL_CLEAR_COLOR;
    if (!c->what) return;
    bin(d, c, c->x0, c->y0, c->x1, c->y1);
}

static void sw_destroy(pgl_driver *drv)
{
    sw_driver *d = (sw_driver *)drv;
    sw_flush(drv);
    for (int i = 0; i < d->ntiles; i++) free(d->tiles[i].cmd);
    free(d->tiles);
    while (d->chunks) { achunk *c = d->chunks; d->chunks = c->next; free(c); }
    pgl_aligned_free(d->vs_regs);
    for (int i = 0; i < MAX_WORKERS; i++) pgl_aligned_free(d->w[i].regs);
    free(d);
}

pgl_driver *sw_driver_create(void)
{
    sw_driver *d = pgl_zalloc(sizeof *d);
    d->base.name = "Portals GL (software rasteriser, SSE2)";
    d->base.destroy = sw_destroy;
    d->base.image_create = sw_image_create; d->base.image_destroy = sw_image_destroy;
    d->base.image_write = sw_image_write; d->base.image_read = sw_image_read; d->base.image_map = sw_image_map; d->base.image_wrap = sw_image_wrap;
    { const char *v = getenv("PGL_HIZ"); if (v) sw_hiz_off = v[0] == '0'; }
    { const char *v = getenv("PGL_TEXFIX"); if (v) sw_tex_fixed_off = v[0] == '0'; }
    { const char *v = getenv("PGL_ZFIX"); if (v) sw_zfix_off = v[0] == '0'; }
    d->base.texture_create = sw_texture_create; d->base.texture_destroy = sw_texture_destroy; d->base.texture_set_image = sw_texture_set_image;
    d->base.program_create = sw_program_create; d->base.program_destroy = sw_program_destroy;
    d->base.draw = sw_draw; d->base.clear = sw_clear; d->base.flush = sw_flush;
    return &d->base;
}
