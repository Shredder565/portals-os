/*
 * gen9_drv.c - the Intel Gen9 (Skylake .. Comet Lake) backend of the 3D
 * pipeline (drv.h): resources in GPU memory, draws and clears as command
 * batches.
 *
 *  - Images are Y-tiled buffer objects (depth: D24X8 plus a W-tiled stencil
 *    buffer); a window's shared surface is wrapped and drawn into directly
 *    (linear). Textures with mipmaps or cube faces are copied into one
 *    surface in the hardware's layout when their images change.
 *  - Every batch is self-contained: it starts with the complete invariant
 *    state, and each draw with a new state block sets everything it depends
 *    on, so nothing a previous program left in the context can matter.
 *    Addresses are absolute (the kernel's are below 4 GB) except those of the
 *    dynamic state and the surface state, which are offsets in the batch's
 *    own buffers: a binding table must be within 64 KB of its base, a border
 *    colour within 16 MB.
 *  - What the hardware path does not do (3D textures, some shaders the
 *    compiler refuses ...) is drawn by the software rasteriser on copies of
 *    the images, per draw. When the GPU hangs or the kernel refuses a batch,
 *    everything is copied back once and the software rasteriser goes on
 *    alone (`lost`).
 *
 * Packet layouts: SKL PRM vol. 2a/2d. State that has no bearing here is sent
 * as zeros (disabled) once per batch.
 */
#include "gen9.h"
#include "gen9_eu.h"
#include "glenums.h"

#define NFRAMES 3
#define BATCH_BYTES (256u << 10)
#define DYN_BYTES   (1u << 20)
#define SURF_BYTES  (1u << 20)
#define UP_BYTES    (2u << 20)
#define MOCS_WB  (2u << 1)                    /* entry 2 of the kernel's table (drivers/gpu/intel/intel_gt.c): write-back, L3 + LLC */
#define MOCS_PTE (1u << 1)                    /* entry 1: as the page table says */

int gen9_grf_limit, gen9_simd8_only;
void (*gen9_code_hook)(u32 gpu, const u32 *code, int size, int grf_start);

typedef struct gen9_image {
    struct gen9_image *next, **prev;
    int w, h, fmt, linear;                   /* linear: a wrapped window surface */
    u32 pitch, spitch;
    gen9_bo bo, sbo;                         /* colour or depth; stencil */
    u32 *px;                                 /* wrapped: the caller's memory */
    u64 used, written;                       /* the last batch that touches / writes it */
    u32 serial;                              /* counts content changes */
    int gpu_ok, sw_ok;                       /* which copy is current */
    drv_image *sw;
} gen9_image;
typedef struct gen9_texture {
    int target; gen9_image *img[6][PGL_MAX_LEVELS];
    /* the mip tree: images copied together */
    gen9_bo tree; u64 used; int base, nlev, nface, w, h, fmt; u32 pitch, qpitch;
    gen9_image *from[6][PGL_MAX_LEVELS]; u32 serial[6][PGL_MAX_LEVELS];
    u32 sig;                                 /* the contents the current state was emitted for (tex_sig) */
    drv_texture *sw;
} gen9_texture;
typedef struct gen9_variant { gen9_fs_key key; gen9_shader sh; u32 ksp8, ksp16; int ok; struct gen9_variant *next; } gen9_variant;
typedef struct dead_bo { gen9_bo bo; u64 seq; struct dead_bo *next; } dead_bo;
struct gen9_program { struct gen9_program *next, **prev; const glsl_program *gp; gen9_shader vs; u32 vs_ksp; int vs_ok; gen9_variant *fs; dead_bo *code; u64 used; drv_program *sw; };
typedef struct gen9_program gen9_program;

typedef struct { gen9_bo batch, dyn, surf; gen9_bo up[64]; int nup; u64 seq, fence; } frame;
typedef struct gen9 {
    pgl_driver base;
    gen9_winsys *ws;
    pgl_driver *sw;
    frame f[NFRAMES], *cur;
    u64 seq, done;                           /* the batch being built; the last one known finished */
    u32 *bp, *bend;
    u32 dyn_at, bt_at, ss_at, up_at;
    int open;                                /* the batch has its preamble */
    int have_last; pgl_draw_state last; float (*last_u)[4]; int last_ucap;     /* the state the batch is in */
    int last_topo; gen9_shader *last_vs;
    drv_image *fb_color[PGL_MAX_DRAWBUFS], *fb_depth;
    gen9_image *images; gen9_program *programs; dead_bo *dead;
    gen9_bo scratch; u32 scratch_per;
    gen9_image *black; gen9_texture *black_tex;
    glsl_program *clear_gp; gen9_program *clear_prog;
    gen9_stats st;
    int logged;
} gen9;

static void g_flush_async(gen9 *d);
static void go_lost(gen9 *d, const char *why);

/* ==== buffer objects and batches ========================================= */
static void reap(gen9 *d)
{
    for (dead_bo **pp = &d->dead; *pp; ) {
        dead_bo *b = *pp;
        if (b->seq > d->done) { pp = &b->next; continue; }
        *pp = b->next; d->ws->bo_free(d->ws, &b->bo); free(b);
    }
}
static void bo_release(gen9 *d, gen9_bo *bo, u64 seq)
{
    if (!bo->size) return;
    if (seq <= d->done) d->ws->bo_free(d->ws, bo);
    else { dead_bo *b = pgl_zalloc(sizeof *b); b->bo = *bo; b->seq = seq; b->next = d->dead; d->dead = b; }
    memset(bo, 0, sizeof *bo);
}
/* until batch `seq` is finished (submitting it if it is the one being built) */
static void wait_seq(gen9 *d, u64 seq)
{
    if (d->st.lost || seq <= d->done) return;
    if (seq == d->seq) g_flush_async(d);
    if (d->st.lost) return;
    u64 best = 0, fence = 0;
    for (int i = 0; i < NFRAMES; i++) if (d->f[i].seq >= seq && d->f[i].seq < d->seq && (!best || d->f[i].seq < best)) { best = d->f[i].seq; fence = d->f[i].fence; }
    if (!best) { d->done = PGL_MAX(d->done, seq); return; }
    u64 t0 = plat_usec();
    int r;
    while ((r = d->ws->wait(d->ws, fence, 1000)) == 0) if (plat_usec() - t0 > 20000000u) { r = -1; break; }   /* the kernel resets a hung engine long before */
    if (r < 0) { go_lost(d, "the GPU stopped answering"); return; }
    d->done = PGL_MAX(d->done, best);
    reap(d);
}
static void new_batch(gen9 *d)
{
    frame *f = &d->f[d->seq % NFRAMES];
    if (f->seq > d->done) wait_seq(d, f->seq);
    if (d->st.lost) return;
    f->seq = d->seq;
    for (int i = 1; i < f->nup; i++) bo_release(d, &f->up[i], 0);        /* keep the first */
    if (f->nup > 1) f->nup = 1;
    d->cur = f; d->bp = (u32 *)f->batch.cpu; d->bend = d->bp + BATCH_BYTES / 4 - 64;
    d->dyn_at = 0; d->bt_at = 0; d->ss_at = 65536; d->up_at = 0;
    d->open = 0; d->have_last = 0; d->last_topo = -1; d->last_vs = NULL;
    memset(d->fb_color, 0, sizeof d->fb_color); d->fb_depth = NULL;
}
static u32 *bspace(gen9 *d, int dw) { u32 *p = d->bp; d->bp += dw; return p; }
#define OUT(...) do { const u32 v_[] = { __VA_ARGS__ }; memcpy(bspace(d, (int)PGL_COUNT(v_)), v_, sizeof v_); } while (0)
#define CMD(op, sub, len) (3u << 29 | 3u << 27 | (u32)(op) << 24 | (u32)(sub) << 16 | (u32)((len) - 2))
static void zeros(gen9 *d, int op, int sub, int len) { u32 *p = bspace(d, len); memset(p, 0, (size_t)len * 4); p[0] = CMD(op, sub, len); }

enum { PC_DEPTH_FLUSH = 1, PC_SCOREBOARD = 1 << 1, PC_STATE_INV = 1 << 2, PC_CONST_INV = 1 << 3, PC_DC_FLUSH = 1 << 5,
       PC_TEX_INV = 1 << 10, PC_INSTR_INV = 1 << 11, PC_RT_FLUSH = 1 << 12, PC_DEPTH_STALL = 1 << 13, PC_CS_STALL = 1 << 20 };
static void pipe_control(gen9 *d, u32 flags) { OUT(CMD(2, 0, 6), flags, 0, 0, 0, 0); }

/* dynamic state (viewports, blend, samplers ...): *at is its offset from the batch's dynamic state base */
static void *dyn(gen9 *d, u32 size, u32 align, u32 *off)
{
    u32 at = (d->dyn_at + align - 1) & ~(align - 1);
    d->dyn_at = at + size; *off = at;
    void *p = d->cur->dyn.cpu + at;
    memset(p, 0, size);
    return p;
}
/* vertex, index and constant data */
static void *upload(gen9 *d, u32 size, u32 align, u32 *gpu)
{
    frame *f = d->cur;
    if (f->nup) {
        gen9_bo *b = &f->up[f->nup - 1];
        u32 at = (d->up_at + align - 1) & ~(align - 1);
        if (at + size <= b->size && at + size >= at) { d->up_at = at + size; *gpu = b->gpu + at; return b->cpu + at; }
    }
    if (f->nup == 64) return NULL;
    gen9_bo b;
    if (!d->ws->bo_create(d->ws, size > UP_BYTES ? (size + 4095) & ~4095u : UP_BYTES, &b)) return NULL;
    f->up[f->nup++] = b;
    d->up_at = size; *gpu = b.gpu;
    return b.cpu;
}

/* what every batch starts with */
static void preamble(gen9 *d)
{
    d->open = 1;
    pipe_control(d, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH | PC_DC_FLUSH);
    pipe_control(d, PC_CS_STALL | PC_SCOREBOARD | PC_TEX_INV | PC_CONST_INV | PC_STATE_INV | PC_INSTR_INV);     /* (the vertex cache: the kernel, before every batch) */
    OUT(3u << 29 | 1u << 27 | 1u << 24 | 4u << 16 | 3u << 8 | 0);                                          /* PIPELINE_SELECT: 3D, with its mask bits */
    { u32 *p = bspace(d, 19); memset(p, 0, 19 * 4);                                                       /* STATE_BASE_ADDRESS */
      u32 m = MOCS_WB << 4 | 1;
      p[0] = 3u << 29 | 1u << 24 | 1u << 16 | 17; p[1] = m; p[3] = MOCS_WB << 16; p[4] = d->cur->surf.gpu | m; p[6] = d->cur->dyn.gpu | m; p[8] = m; p[10] = m;
      p[12] = p[13] = p[14] = p[15] = 0xFFFFF001u; p[16] = m; p[18] = 0xFFFFF000u; }
    pipe_control(d, PC_CS_STALL | PC_SCOREBOARD | PC_TEX_INV | PC_CONST_INV | PC_STATE_INV | PC_INSTR_INV);
    /* push constants: 16 KB for the vertex, 16 KB for the fragment shader, at the start of the URB */
    OUT(CMD(1, 18, 2), 16); OUT(CMD(1, 19, 2), 16u << 16); OUT(CMD(1, 20, 2), 16u << 16); OUT(CMD(1, 21, 2), 16u << 16); OUT(CMD(1, 22, 2), 16u << 16 | 16);
    OUT(3u << 29 | 1u << 27 | 11u << 16 | 0);                                                             /* 3DSTATE_VF_STATISTICS off */
    zeros(d, 0, 12, 2);                      /* VF: no cut index */
    zeros(d, 0, 85, 5);                      /* VF_COMPONENT_PACKING */
    zeros(d, 0, 74, 2);                      /* VF_SGVS: ids come as vertex data */
    zeros(d, 0, 27, 9); zeros(d, 0, 28, 4); zeros(d, 0, 29, 11); zeros(d, 0, 17, 10);                     /* HS TE DS GS off */
    zeros(d, 0, 25, 11); zeros(d, 0, 26, 11); zeros(d, 0, 22, 11);                                        /* their constants */
    zeros(d, 0, 39, 2); zeros(d, 0, 40, 2); zeros(d, 0, 41, 2);                                           /* their binding tables */
    zeros(d, 0, 44, 2); zeros(d, 0, 45, 2); zeros(d, 0, 46, 2);                                           /* their samplers */
    zeros(d, 0, 30, 5);                      /* STREAMOUT off */
    zeros(d, 0, 13, 2); OUT(CMD(0, 24, 2), 1);                                                            /* one sample per pixel, at the centre */
    { u32 *p = bspace(d, 9); memset(p, 0, 36); p[0] = CMD(1, 28, 9); p[8] = 0x88; }                         /* SAMPLE_PATTERN: 1x at (8/16, 8/16) */
    zeros(d, 0, 76, 2); zeros(d, 0, 82, 5);  /* WM_CHROMAKEY, WM_HZ_OP */
    zeros(d, 1, 10, 3); zeros(d, 1, 8, 3);   /* AA_LINE_PARAMETERS, LINE_STIPPLE */
}
static int need(gen9 *d)                     /* room for one more draw? */
{
    if (d->st.lost) return 0;
    if (d->bp + 1024 > d->bend || d->dyn_at + 8192 > DYN_BYTES || d->bt_at + 512 > 65536 || d->ss_at + 4096 > SURF_BYTES || (d->cur->nup > 60)) g_flush_async(d);
    if (d->st.lost) return 0;
    if (!d->open) preamble(d);
    return 1;
}
static void g_flush_async(gen9 *d)
{
    if (!d->open || d->st.lost) return;
    pipe_control(d, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH | PC_DC_FLUSH);
    OUT(10u << 23);                          /* MI_BATCH_BUFFER_END, padded to 8 bytes */
    if ((d->bp - (u32 *)d->cur->batch.cpu) & 1) OUT(0);
    u32 bytes = (u32)((u8 *)d->bp - d->cur->batch.cpu);
    d->st.batches++;
    if (!d->ws->submit(d->ws, d->cur->batch.gpu, bytes, &d->cur->fence)) { d->st.submits_failed++; go_lost(d, "the kernel did not take a batch"); return; }
    d->seq++;
    new_batch(d);
}

/* ==== images ============================================================= */
static int image_storage(gen9 *d, gen9_image *i)
{
    i->pitch = ((u32)i->w * 4 + 127) & ~127u;
    u32 rows = ((u32)i->h + 31) & ~31u;
    if ((u64)i->pitch * rows > 0x40000000u) return 0;
    if (!d->ws->bo_create(d->ws, i->pitch * rows, &i->bo)) return 0;
    if (i->fmt == PGL_FMT_D24S8) {
        i->spitch = ((u32)i->w + 63) & ~63u;
        if (!d->ws->bo_create(d->ws, i->spitch * (((u32)i->h + 63) & ~63u), &i->sbo)) { d->ws->bo_free(d->ws, &i->bo); memset(&i->bo, 0, sizeof i->bo); return 0; }
    }
    return 1;
}
static void raw_write(gen9_image *i, int x, int y, int w, int h, const u32 *px, int stride)
{
    if (i->linear) { for (int r = 0; r < h; r++) memcpy(i->px + (size_t)(y + r) * i->w + x, px + (ptrdiff_t)r * stride, (size_t)w * 4); return; }
    if (i->fmt != PGL_FMT_D24S8) { gen9_ytile_write(i->bo.cpu, i->pitch, x, y, w, h, px, stride); return; }
    u32 row[256];
    for (int r = 0; r < h; r++) for (int k = 0; k < w; k += 256) {
        int n = PGL_MIN(256, w - k);
        const u32 *s = px + (ptrdiff_t)r * stride + k;
        for (int j = 0; j < n; j++) { row[j] = s[j] >> 8; i->sbo.cpu[gen9_wtile_offset(i->spitch, (u32)(x + k + j), (u32)(y + r))] = (u8)s[j]; }
        gen9_ytile_write(i->bo.cpu, i->pitch, x + k, y + r, n, 1, row, n);
    }
}
static void raw_read(const gen9_image *i, int x, int y, int w, int h, u32 *px, int stride)
{
    if (i->linear) { for (int r = 0; r < h; r++) memcpy(px + (ptrdiff_t)r * stride, i->px + (size_t)(y + r) * i->w + x, (size_t)w * 4); return; }
    gen9_ytile_read(i->bo.cpu, i->pitch, x, y, w, h, px, stride);
    if (i->fmt == PGL_FMT_D24S8) for (int r = 0; r < h; r++) for (int k = 0; k < w; k++) {
        u32 *o = px + (ptrdiff_t)r * stride + k;
        *o = *o << 8 | i->sbo.cpu[gen9_wtile_offset(i->spitch, (u32)(x + k), (u32)(y + r))];
    }
}
/* the CPU may touch the image's memory */
static void sync_image(gen9 *d, gen9_image *i, int write) { wait_seq(d, write ? i->used : i->written); }
/* the software copy is current */
static drv_image *to_sw(gen9 *d, gen9_image *i)
{
    if (!i) return NULL;
    if (!i->sw) {
        i->sw = i->linear ? d->sw->image_wrap(d->sw, i->w, i->h, i->fmt, i->px) : d->sw->image_create(d->sw, i->w, i->h, i->fmt);
        if (!i->sw) return NULL;
    }
    if (i->linear) { sync_image(d, i, 1); i->sw_ok = 1; return i->sw; }
    if (!i->sw_ok) {
        sync_image(d, i, 0);
        u32 *p = d->sw->image_map(d->sw, i->sw);
        raw_read(i, 0, 0, i->w, i->h, p, i->w);
        i->sw_ok = 1;
    }
    return i->sw;
}
static void to_gpu(gen9 *d, gen9_image *i)
{
    if (i->linear) { if (i->sw) d->sw->flush(d->sw); return; }
    if (i->gpu_ok) return;
    sync_image(d, i, 1);
    if (d->st.lost) return;
    raw_write(i, 0, 0, i->w, i->h, d->sw->image_map(d->sw, i->sw), i->w);
    i->gpu_ok = 1;
}

static drv_image *g_image_create(pgl_driver *drv, int w, int h, int fmt)
{
    gen9 *d = (gen9 *)drv;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return NULL;
    gen9_image *i = pgl_zalloc(sizeof *i);
    i->w = w; i->h = h; i->fmt = fmt; i->serial = 1;
    if (d->st.lost) { i->sw = d->sw->image_create(d->sw, w, h, fmt); i->sw_ok = 1; if (!i->sw) { free(i); return NULL; } }
    else { if (!image_storage(d, i)) { free(i); return NULL; } i->gpu_ok = 1; }
    i->next = d->images; i->prev = &d->images; if (i->next) i->next->prev = &i->next; d->images = i;
    return (drv_image *)i;
}
static drv_image *g_image_wrap(pgl_driver *drv, int w, int h, int fmt, u32 *pixels)
{
    gen9 *d = (gen9 *)drv;
    if (w <= 0 || h <= 0 || !pixels || fmt != PGL_FMT_BGRA8) return NULL;
    gen9_image *i = pgl_zalloc(sizeof *i);
    i->w = w; i->h = h; i->fmt = fmt; i->linear = 1; i->px = pixels; i->pitch = (u32)w * 4; i->serial = 1; i->gpu_ok = 1;
    if (!d->st.lost && (!d->ws->bo_wrap || !d->ws->bo_wrap(d->ws, pixels, (u32)w * (u32)h * 4, &i->bo))) { free(i); return NULL; }
    if (d->st.lost && !to_sw(d, i)) { free(i); return NULL; }
    i->next = d->images; i->prev = &d->images; if (i->next) i->next->prev = &i->next; d->images = i;
    return (drv_image *)i;
}
static void g_image_destroy(pgl_driver *drv, drv_image *img)
{
    gen9 *d = (gen9 *)drv; gen9_image *i = (gen9_image *)img;
    if (!i) return;
    if (i->linear) wait_seq(d, i->used);     /* the memory goes away */
    if (i->sw) d->sw->image_destroy(d->sw, i->sw);
    bo_release(d, &i->bo, i->used); bo_release(d, &i->sbo, i->used);
    d->have_last = 0;                        /* a new image may get this address */
    for (int k = 0; k < PGL_MAX_DRAWBUFS; k++) if (d->fb_color[k] == img) d->fb_color[k] = (drv_image *)d;      /* not NULL: "something else" */
    if (d->fb_depth == img) d->fb_depth = (drv_image *)d;
    *i->prev = i->next; if (i->next) i->next->prev = i->prev;
    free(i);
}
static void g_image_write(pgl_driver *drv, drv_image *img, int x, int y, int w, int h, const u32 *px, int stride)
{
    gen9 *d = (gen9 *)drv; gen9_image *i = (gen9_image *)img;
    if (x < 0) { px -= x; w += x; x = 0; }
    if (y < 0) { px += (ptrdiff_t)-y * stride; h += y; y = 0; }
    if (w > i->w - x) w = i->w - x;
    if (h > i->h - y) h = i->h - y;
    if (w <= 0 || h <= 0) return;
    i->serial++;
    if (d->st.lost) { d->sw->image_write(d->sw, i->sw, x, y, w, h, px, stride); return; }
    if (!i->linear && w == i->w && h == i->h && i->used > d->done) {       /* all of it, and the GPU still reads the old contents: new storage */
        gen9_image n = *i;
        memset(&n.bo, 0, sizeof n.bo); memset(&n.sbo, 0, sizeof n.sbo);
        if (image_storage(d, &n)) { bo_release(d, &i->bo, i->used); bo_release(d, &i->sbo, i->used); i->bo = n.bo; i->sbo = n.sbo; i->used = i->written = 0; d->have_last = 0; }
    }
    if (w == i->w && h == i->h) i->gpu_ok = 1; else to_gpu(d, i);
    sync_image(d, i, 1);
    if (d->st.lost) { d->sw->image_write(d->sw, i->sw, x, y, w, h, px, stride); return; }
    raw_write(i, x, y, w, h, px, stride);
    i->sw_ok = 0;
}
static void g_image_read(pgl_driver *drv, drv_image *img, int x, int y, int w, int h, u32 *px, int stride)
{
    gen9 *d = (gen9 *)drv; gen9_image *i = (gen9_image *)img;
    if (!d->st.lost && !i->sw_ok) sync_image(d, i, 0);
    if (d->st.lost || i->sw_ok) { d->sw->image_read(d->sw, i->sw, x, y, w, h, px, stride); return; }
    if (x >= 0 && y >= 0 && x + w <= i->w && y + h <= i->h) { raw_read(i, x, y, w, h, px, stride); return; }
    for (int r = 0; r < h; r++) for (int c = 0; c < w; c++) {
        int in = x + c >= 0 && x + c < i->w && y + r >= 0 && y + r < i->h;
        if (in) raw_read(i, x + c, y + r, 1, 1, px + (ptrdiff_t)r * stride + c, 1); else px[(ptrdiff_t)r * stride + c] = 0;
    }
}
static u32 *g_image_map(pgl_driver *drv, drv_image *img)
{
    gen9 *d = (gen9 *)drv; gen9_image *i = (gen9_image *)img;
    if (d->st.lost) return d->sw->image_map(d->sw, i->sw);
    if (!i->linear) return NULL;
    if (i->sw) d->sw->flush(d->sw);
    sync_image(d, i, 1); i->serial++;
    return i->px;
}

/* ==== textures =========================================================== */
static drv_texture *g_texture_create(pgl_driver *drv, int target) { (void)drv; gen9_texture *t = pgl_zalloc(sizeof *t); t->target = target; return (drv_texture *)t; }
static void g_texture_destroy(pgl_driver *drv, drv_texture *tex)
{
    gen9 *d = (gen9 *)drv; gen9_texture *t = (gen9_texture *)tex;
    if (!t) return;
    bo_release(d, &t->tree, t->used);
    if (t->sw) d->sw->texture_destroy(d->sw, t->sw);
    d->have_last = 0;
    free(t);
}
static void g_texture_set_image(pgl_driver *drv, drv_texture *tex, int face, int level, drv_image *img)
{
    gen9 *d = (gen9 *)drv; gen9_texture *t = (gen9_texture *)tex;
    if (face < 0 || face >= 6 || level < 0 || level >= PGL_MAX_LEVELS) return;
    if (t->img[face][level] != (gen9_image *)img) { t->img[face][level] = (gen9_image *)img; d->have_last = 0; }
}
static drv_texture *tex_sw(gen9 *d, gen9_texture *t)
{
    if (!t) return NULL;
    if (!t->sw) t->sw = d->sw->texture_create(d->sw, t->target);
    for (int f = 0; f < 6; f++) for (int l = 0; l < PGL_MAX_LEVELS; l++) d->sw->texture_set_image(d->sw, t->sw, f, l, to_sw(d, t->img[f][l]));
    return t->sw;
}
/* where level l of a mip tree is: level 1 below level 0, level 2 right of level 1, the others below level 2 (SKL PRM vol. 5, "2D surfaces") */
static void mip_origin(int w, int h, int l, int *x, int *y)
{
    #define AL(v) ((((v) > 1 ? (v) : 1) + 3) & ~3)
    *x = 0; *y = 0;
    if (l >= 1) *y = AL(h);
    if (l >= 2) { *x = AL(w >> 1); for (int k = 2; k < l; k++) *y += AL(h >> k); }
}
static void tree_size(int w, int h, int n, int *tw, int *th)
{
    *tw = *th = 0;
    for (int l = 0; l < n; l++) { int x, y; mip_origin(w, h, l, &x, &y); *tw = PGL_MAX(*tw, x + AL(w >> l)); *th = PGL_MAX(*th, y + AL(h >> l)); }
    #undef AL
}
static u32 tex_sig(const gen9_texture *t)
{
    u32 s = 1;
    for (int f = 0; f < 6; f++) for (int l = 0; l < PGL_MAX_LEVELS; l++) if (t->img[f][l]) s = s * 31 + t->img[f][l]->serial * 2 + (u32)!t->img[f][l]->gpu_ok;
    return s;
}
typedef struct { u32 addr, pitch, qpitch; int w, h, fmt, nlev, cube, linear; } texview;

/* what the sampler reads for this texture and sampler state. 0: not on the GPU */
static int tex_view(gen9 *d, gen9_texture *t, const pgl_sampler *sm, texview *v)
{
    memset(v, 0, sizeof *v);
    int base = t ? sm->base_level : 0;
    gen9_image *i0 = t && base >= 0 && base < PGL_MAX_LEVELS ? t->img[0][base] : NULL;
    if (!i0) { t = d->black_tex; i0 = d->black; base = 0; }                /* incomplete: opaque black */
    if (t->target == PGL_TEX_3D || t->target == PGL_TEX_2D_ARRAY) return 0;
    int nlev = 1, nface = t->target == PGL_TEX_CUBE ? 6 : 1;
    while (base + nlev < PGL_MAX_LEVELS && base + nlev <= sm->max_level && t->img[0][base + nlev]) {
        gen9_image *m = t->img[0][base + nlev];
        if (m->w != PGL_MAX(1, i0->w >> nlev) || m->h != PGL_MAX(1, i0->h >> nlev) || m->fmt != i0->fmt) return 0;       /* software samples odd chains its own way */
        nlev++;
    }
    v->w = i0->w; v->h = i0->h; v->fmt = i0->fmt; v->nlev = nlev; v->cube = nface == 6;
    if (nface == 6 && i0->w != i0->h) return 0;
    if (nlev == 1 && nface == 1) {
        to_gpu(d, i0);
        if (d->st.lost) return 0;
        i0->used = d->seq;
        v->addr = i0->bo.gpu; v->pitch = i0->pitch; v->linear = i0->linear; v->qpitch = (u32)(i0->h + 3) & ~3u;
        return 1;
    }
    int same = t->tree.size && t->base == base && t->nlev == nlev && t->w == i0->w && t->h == i0->h && t->fmt == i0->fmt && t->nface == nface, stale = !same;
    for (int f = 0; f < nface; f++) for (int l = 0; l < nlev; l++) {
        gen9_image *m = t->img[f][base + l] ? t->img[f][base + l] : i0;
        if (m->w != PGL_MAX(1, i0->w >> l) || m->h != PGL_MAX(1, i0->h >> l) || m->fmt != i0->fmt) return 0;
        if (t->from[f][l] != m || t->serial[f][l] != m->serial) stale = 1;
    }
    if (stale) {
        for (int f = 0; f < nface; f++) for (int l = 0; l < nlev; l++) { gen9_image *m = t->img[f][base + l] ? t->img[f][base + l] : i0; to_gpu(d, m); sync_image(d, m, 0); }
        if (d->st.lost) return 0;
        int tw, th;
        tree_size(i0->w, i0->h, nlev, &tw, &th);
        t->pitch = ((u32)tw * 4 + 127) & ~127u; t->qpitch = (u32)th;
        u32 size = t->pitch * (((u32)th * (u32)nface + 31) & ~31u);
        bo_release(d, &t->tree, t->used); t->used = 0;
        if (!d->ws->bo_create(d->ws, size, &t->tree)) return 0;
        t->base = base; t->nlev = nlev; t->nface = nface; t->w = i0->w; t->h = i0->h; t->fmt = i0->fmt;
        u32 *tmp = malloc((size_t)i0->w * (size_t)i0->h * 4);
        if (!tmp) return 0;
        for (int f = 0; f < nface; f++) for (int l = 0; l < nlev; l++) {
            gen9_image *m = t->img[f][base + l] ? t->img[f][base + l] : i0;
            int x, y;
            mip_origin(i0->w, i0->h, l, &x, &y);
            if (m->linear) raw_read(m, 0, 0, m->w, m->h, tmp, m->w); else gen9_ytile_read(m->bo.cpu, m->pitch, 0, 0, m->w, m->h, tmp, m->w);
            gen9_ytile_write(t->tree.cpu, t->pitch, x, y + f * th, m->w, m->h, tmp, m->w);
            t->from[f][l] = m; t->serial[f][l] = m->serial;
        }
        free(tmp);
        if (!d->open) return -1;             /* waiting closed the batch: start this draw again */
    }
    t->used = d->seq;
    v->addr = t->tree.gpu; v->pitch = t->pitch; v->qpitch = t->qpitch;
    return 1;
}

/* ==== programs =========================================================== */
static u32 put_code(gen9 *d, gen9_program *p, const gen9_kernel *k)
{
    dead_bo *b = pgl_zalloc(sizeof *b);
    u32 size = ((u32)k->size + 256 + 4095) & ~4095u;
    if (!d->ws->bo_create(d->ws, size, &b->bo)) { free(b); return 0; }
    memcpy(b->bo.cpu, k->code, (size_t)k->size);
    b->next = p->code; p->code = b;
    if (gen9_code_hook) gen9_code_hook(b->bo.gpu, k->code, k->size, k->grf_start);
    return b->bo.gpu;
}
static drv_program *g_program_create(pgl_driver *drv, const glsl_program *ir)
{
    gen9 *d = (gen9 *)drv;
    gen9_program *p = pgl_zalloc(sizeof *p);
    p->gp = ir;
    if (!d->st.lost) {
        p->vs_ok = gen9_compile_vs(ir, &p->vs, gen9_grf_limit);
        if (p->vs_ok && !(p->vs_ksp = put_code(d, p, &p->vs.k8))) p->vs_ok = 0;
    }
    p->next = d->programs; p->prev = &d->programs; if (p->next) p->next->prev = &p->next; d->programs = p;
    return (drv_program *)p;
}
static void g_program_destroy(pgl_driver *drv, drv_program *prog)
{
    gen9 *d = (gen9 *)drv; gen9_program *p = (gen9_program *)prog;
    if (!p) return;
    if (p->sw) d->sw->program_destroy(d->sw, p->sw);
    for (dead_bo *b = p->code; b; ) { dead_bo *n = b->next; bo_release(d, &b->bo, p->used); free(b); b = n; }
    for (gen9_variant *v = p->fs; v; ) { gen9_variant *n = v->next; gen9_shader_free(&v->sh); free(v); v = n; }
    gen9_shader_free(&p->vs);
    d->have_last = 0; d->last_vs = NULL;
    *p->prev = p->next; if (p->next) p->next->prev = p->prev;
    free(p);
}
static drv_program *prog_sw(gen9 *d, gen9_program *p) { if (!p->sw) p->sw = d->sw->program_create(d->sw, p->gp); return p->sw; }

static gen9_variant *fs_variant(gen9 *d, gen9_program *p, const pgl_draw_state *st)
{
    gen9_fs_key k;
    memset(&k, 0, sizeof k);
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) if (st->color[i]) k.rt_mask |= (u8)(1 << i);
    for (int i = 0; i < p->gp->nvary; i++) {
        if (p->gp->vary[i].back >= 0 && st->two_side) k.two_side = 1;
        if ((p->gp->vary[i].flags & PGL_VARY_COLOR) && st->flatshade) k.flatshade = 1;
    }
    if (st->alpha_test && st->alpha_func != GL_ALWAYS) k.alpha_func = (u8)(8 | (st->alpha_func & 7));
    for (gen9_variant *v = p->fs; v; v = v->next) if (!memcmp(&v->key, &k, sizeof k)) return v;
    gen9_variant *v = pgl_zalloc(sizeof *v);
    v->key = k;
    v->ok = gen9_compile_fs(p->gp, &k, &v->sh, gen9_grf_limit);
    if (gen9_simd8_only) { free(v->sh.k16.code); v->sh.k16.code = NULL; }
    if (v->ok && !(v->ksp8 = put_code(d, p, &v->sh.k8))) v->ok = 0;
    if (v->ok && v->sh.k16.code && !(v->ksp16 = put_code(d, p, &v->sh.k16))) v->ok = 0;
    v->next = p->fs; p->fs = v;
    return v;
}

/* ==== state ============================================================== */
static u32 cmp_hw(int f) { static const u8 t[8] = { 1, 2, 3, 4, 5, 6, 7, 0 }; return t[f & 7]; }                /* GL_NEVER .. GL_ALWAYS */
static u32 stencil_hw(int o)
{
    switch (o) { case GL_ZERO: return 1; case GL_REPLACE: return 2; case GL_INCR: return 3; case GL_DECR: return 4; case GL_INCR_WRAP: return 5; case GL_DECR_WRAP: return 6; case GL_INVERT: return 7; default: return 0; }
}
static u32 factor_hw(int f)
{
    switch (f) {
    case GL_ZERO: return 17; case GL_SRC_COLOR: return 2; case GL_ONE_MINUS_SRC_COLOR: return 18; case GL_DST_COLOR: return 5; case GL_ONE_MINUS_DST_COLOR: return 21;
    case GL_SRC_ALPHA: return 3; case GL_ONE_MINUS_SRC_ALPHA: return 19; case GL_DST_ALPHA: return 4; case GL_ONE_MINUS_DST_ALPHA: return 20;
    case GL_CONSTANT_COLOR: return 7; case GL_ONE_MINUS_CONSTANT_COLOR: return 23; case GL_CONSTANT_ALPHA: return 8; case GL_ONE_MINUS_CONSTANT_ALPHA: return 24;
    case GL_SRC_ALPHA_SATURATE: return 6; default: return 1;
    }
}
static u32 blendeq_hw(int e) { switch (e) { case GL_FUNC_SUBTRACT: return 1; case GL_FUNC_REVERSE_SUBTRACT: return 2; case GL_MIN: return 3; case GL_MAX: return 4; default: return 0; } }
static u32 logic_hw(int o)                   /* GL_CLEAR + n -> the hardware's numbering */
{
    static const u8 t[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };
    return t[o & 15];
}
static u32 wrap_hw(int w) { switch (w) { case GL_REPEAT: return 0; case GL_MIRRORED_REPEAT: return 1; case GL_CLAMP_TO_BORDER: return 4; default: return 2; } }

static u32 surface_state(gen9 *d, u32 *bt, int slot)     /* a new RENDER_SURFACE_STATE, entered in the binding table; returns its offset */
{
    u32 at = d->ss_at;
    d->ss_at += 64;
    memset(d->cur->surf.cpu + at, 0, 64);
    bt[slot] = at;
    return at;
}
#define SS(at) ((u32 *)(d->cur->surf.cpu + (at)))
#define FMT_BGRA8 0x0C0u
#define FMT_R24X8 0x0D9u
#define FMT_RGBA32F 0x000u

static void ss_2d(gen9 *d, u32 at, u32 addr, u32 fmt, int w, int h, u32 pitch, u32 qpitch, int linear, int cube, int nlev, int rt, u32 mocs)
{
    u32 *s = SS(at);
    s[0] = (cube ? 3u : 1u) << 29 | (u32)cube << 28 | fmt << 18 | 1u << 16 | 1u << 14 | (linear ? 0u : 3u) << 12 | (cube ? 0x3Fu : 0);
    s[1] = mocs << 24 | qpitch >> 2;
    s[2] = (u32)(h - 1) << 16 | (u32)(w - 1);
    s[3] = pitch - 1;                        /* cube: one cube = depth 0 */
    s[4] = cube ? 5u << 7 : 0;
    s[5] = rt ? 0 : (u32)(nlev - 1);
    s[7] = fmt == FMT_R24X8 ? 4u << 25 | 4u << 22 | 4u << 19 | 1u << 16 : 4u << 25 | 5u << 22 | 6u << 19 | 7u << 16;      /* depth reads as (d, d, d, 1) */
    s[8] = addr;
}

static void sampler_state(gen9 *d, u32 *s, const pgl_sampler *sm, const texview *v, int target, int shadow)
{
    int mipf = 0, minl = sm->min_filter == GL_LINEAR || sm->min_filter == GL_LINEAR_MIPMAP_NEAREST || sm->min_filter == GL_LINEAR_MIPMAP_LINEAR, magl = sm->mag_filter == GL_LINEAR;
    int rect = target == PGL_TEX_RECT;
    if (sm->min_filter != GL_NEAREST && sm->min_filter != GL_LINEAR && v->nlev > 1 && !rect) mipf = (sm->min_filter == GL_NEAREST_MIPMAP_LINEAR || sm->min_filter == GL_LINEAR_MIPMAP_LINEAR) ? 3 : 1;
    float bias = pgl_clampf(sm->lod_bias, -16.0f, 15.996f), mn = pgl_clampf(sm->min_lod, 0.0f, 14.0f), mx = pgl_clampf(sm->max_lod, 0.0f, 14.0f);
    int b = (int)(bias * 256.0f);
    s[0] = ((u32)b & 0x1FFF) << 1 | (u32)minl << 14 | (u32)magl << 17 | (u32)mipf << 20 | 2u << 27;
    s[1] = (u32)(mx * 256.0f) << 8 | (u32)(mn * 256.0f) << 20;
    if (shadow) {                            /* the hardware computes !(texel OP ref) */
        static const u8 inv[8] = { 0 /* never: "always" fails */, 4 /* less */, 6, 2 /* lequal */, 7 /* greater */, 3, 5 /* gequal */, 1 };
        s[1] |= (u32)inv[sm->compare_func & 7] << 1;
    }
    u32 ga; float *bc = dyn(d, 16, 64, &ga);
    memcpy(bc, sm->border, 16);
    s[2] = ga;
    u32 ws = wrap_hw(sm->wrap_s), wt = wrap_hw(sm->wrap_t);
    if (target == PGL_TEX_CUBE) ws = wt = 2;
    if (target == PGL_TEX_1D) wt = 2;
    if (rect) { if (ws != 4) ws = 2; if (wt != 4) wt = 2; }
    s[3] = ws << 6 | wt << 3 | 2u | (u32)rect << 10 | (minl ? (1u << 13 | 1u << 15 | 1u << 17) : 0) | (magl ? (1u << 14 | 1u << 16 | 1u << 18) : 0);
}

static int scratch_for(gen9 *d, int per_thread)          /* one block for every thread that can run */
{
    if (!per_thread) return 1;
    u32 want = (u32)per_thread * 1024;
    if (d->scratch.size < want) {
        bo_release(d, &d->scratch, d->seq);
        if (!d->ws->bo_create(d->ws, want, &d->scratch)) return 0;
    }
    return 1;
}
static u32 log2k(int bytes) { u32 n = 0; while ((1024 << n) < bytes) n++; return n; }

static u32 push_constants(gen9 *d, const gen9_shader *s, const pgl_draw_state *st)       /* returns the address (constant buffers take a full one); 0: none */
{
    if (!s->npush) return 0;
    u32 g; u32 *p = dyn(d, (u32)((s->npush + 7) & ~7) * 4, 64, &g); g += d->cur->dyn.gpu;
    for (int i = 0; i < s->npush; i++) {
        const gen9_push *q = &s->push[i];
        if (q->kind == GEN9_PUSH_CONST) p[i] = q->v;
        else if (q->kind == GEN9_PUSH_ALPHAREF) p[i] = f2u((float)pgl_unorm8(st->alpha_ref));
        else p[i] = (int)q->v < st->nslots ? f2u(st->uniforms[q->v][q->comp]) : 0;
    }
    return g;
}
static void emit_push(gen9 *d, int sub, const gen9_shader *s, u32 addr)       /* buffer 3: slot 0 may only be used when slot 3 is */
{
    u32 *p = bspace(d, 11);
    memset(p, 0, 44);
    p[0] = CMD(0, sub, 11) | MOCS_WB << 8;
    if (addr) { p[2] = (u32)((s->npush + 7) / 8) << 16; p[9] = addr; }
}

/* the textures and samplers of one stage: 1 ok, 0 not possible, -1 start again */
static int bind_textures(gen9 *d, const gen9_shader *s, const pgl_draw_state *st, texview *views)
{
    for (int i = 0; i < s->ntex; i++) {
        int unit = s->tex[i].slot < st->nslots ? (int)st->uniforms[s->tex[i].slot][0] : -1;
        const pgl_sampler *sm = unit >= 0 && unit < PGL_MAX_TEX_UNITS ? &st->samp[unit] : &st->samp[0];
        gen9_texture *t = unit >= 0 && unit < PGL_MAX_TEX_UNITS ? (gen9_texture *)st->tex[unit] : NULL;
        int target = s->tex[i].target & 15;
        if ((s->tex[i].target & PGL_TEX_SHADOW) && sm->compare_mode != GL_COMPARE_REF_TO_TEXTURE) { pgl_snprintf(d->st.last_reason, 96, "a shadow sampler without comparison"); return 0; }
        if (t && t->img[0][0] && (t->target == PGL_TEX_CUBE) != (target == PGL_TEX_CUBE)) { pgl_snprintf(d->st.last_reason, 96, "a sampler of another texture type"); return 0; }
        int r = tex_view(d, t, sm, &views[i]);
        if (r <= 0) { if (!r) pgl_snprintf(d->st.last_reason, 96, "a texture layout"); return r; }
    }
    return 1;
}
static u32 stage_tables(gen9 *d, const gen9_shader *s, const pgl_draw_state *st, const texview *views, u32 *bt, u32 *samplers)
{
    if (s->uses_ubo) {                       /* all uniforms as a buffer of vec4 */
        int n = PGL_MAX(st->nslots, 1);
        u32 g; void *p = upload(d, (u32)n * 16, 64, &g);
        if (p) memcpy(p, st->uniforms, (size_t)st->nslots * 16);
        u32 at = surface_state(d, bt, s->ubo_bti), *q = SS(at), m = (u32)n - 1;
        q[0] = 4u << 29 | FMT_RGBA32F << 18 | 1u << 16 | 1u << 14;
        q[1] = MOCS_WB << 24; q[2] = (m & 0x7F) | ((m >> 7) & 0x3FFF) << 16; q[3] = (m >> 21) << 21 | 15; q[7] = 4u << 25 | 5u << 22 | 6u << 19 | 7u << 16; q[8] = p ? g : 0;
    }
    u32 sg = 0;
    if (s->ntex) {
        u32 *sp = dyn(d, (u32)s->ntex * 16, 32, &sg);
        for (int i = 0; i < s->ntex; i++) {
            int unit = (int)st->uniforms[s->tex[i].slot][0];
            const texview *v = &views[i];
            u32 at = surface_state(d, bt, s->tex_base + i);
            ss_2d(d, at, v->addr, v->fmt == PGL_FMT_D24S8 ? FMT_R24X8 : FMT_BGRA8, v->w, v->h, v->pitch, v->qpitch, v->linear, v->cube, v->nlev, 0, MOCS_WB);
            sampler_state(d, sp + i * 4, &st->samp[unit >= 0 && unit < PGL_MAX_TEX_UNITS ? unit : 0], v, s->tex[i].target & 15, s->tex[i].target & PGL_TEX_SHADOW);
        }
    }
    *samplers = sg;
    return 0;
}

enum { TOPO_POINTS = 1, TOPO_LINES = 2, TOPO_TRIS = 4 };

static int emit_state(gen9 *d, const pgl_draw_state *st, gen9_program *p, gen9_variant *fv, int topo)
{
    gen9_shader *vs = &p->vs, *fs = &fv->sh;
    texview vv[GEN9_MAX_TEX], fvw[GEN9_MAX_TEX];
    int r = bind_textures(d, vs, st, vv);
    if (r > 0) r = bind_textures(d, fs, st, fvw);
    if (r <= 0) return r;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) if (st->color[i]) to_gpu(d, (gen9_image *)st->color[i]);
    if (st->depth) to_gpu(d, (gen9_image *)st->depth);
    if (!scratch_for(d, vs->scratch) || !scratch_for(d, fs->scratch)) return 0;
    if (d->st.lost) return 0;
    if (!d->open) return -1;
    p->used = d->seq;

    /* a new framebuffer: what was drawn may be sampled now */
    int newfb = d->fb_depth != st->depth || memcmp(d->fb_color, st->color, sizeof d->fb_color) || !d->have_last;
    if (newfb) {
        pipe_control(d, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH);
        pipe_control(d, PC_CS_STALL | PC_SCOREBOARD | PC_TEX_INV | PC_CONST_INV);
    }
    /* vertex shader, URB: entries after the 32 KB of push constants */
    u32 unit = (u32)(vs->vue_slots * 16 + 63) / 64, avail = (u32)(d->ws->urb_kb - 32) * 1024, n = PGL_MIN(avail / (unit * 64), d->ws->gt == 1 ? 928u : 1856u) & ~7u, end = 4 + (n * unit * 64 + 8191) / 8192;
    if (d->last_vs != vs) {
        OUT(CMD(0, 48, 2), 4u << 25 | (unit - 1) << 16 | n);
        OUT(CMD(0, 49, 2), end << 25); OUT(CMD(0, 50, 2), end << 25); OUT(CMD(0, 51, 2), end << 25);
        d->last_vs = vs;
    }
    u32 rdlen = (u32)PGL_MAX(1, (vs->nelem + 1) / 2), outlen = (u32)PGL_MAX(1, (vs->vue_slots + 1) / 2 - 1);
    u32 clipmask = vs->clip_slots ? st->clip_planes : 0;
    u32 ns = (u32)PGL_MIN(4, (vs->ntex + 3) / 4);
    OUT(CMD(0, 16, 9), p->vs_ksp, 0, ns << 27 | (u32)(vs->tex_base + vs->ntex) << 18, vs->scratch ? d->scratch.gpu | log2k(vs->scratch) : 0, 0,
        (u32)vs->k8.grf_start << 20 | rdlen << 11, (u32)(d->ws->vs_threads - 1) << 23 | 1u << 10 | 1u << 2 | 1, 1u << 21 | outlen << 16 | clipmask << 8);

    /* viewport, clipping, rasteriser */
    int tris = topo == TOPO_TRIS;
    { u32 g; float *m = dyn(d, 64, 64, &g);
      float sx = st->vp_w * 0.5f, sy = st->vp_h * 0.5f, zn = st->depth_near, zf = st->depth_far;
      m[0] = sx; m[1] = sy; m[3] = st->vp_x + sx; m[4] = st->vp_y + sy;
      if (st->clip_z01) { m[2] = zf - zn; m[5] = zn; } else { m[2] = (zf - zn) * 0.5f; m[5] = (zf + zn) * 0.5f; }
      float ax = pgl_fabs(sx) > 1e-3f ? pgl_fabs(sx) : 1e-3f, ay = pgl_fabs(sy) > 1e-3f ? pgl_fabs(sy) : 1e-3f;       /* guard band: +-16384 pixels */
      m[8] = -(16384.0f + m[3] * (sx < 0 ? -1.0f : 1.0f)) / ax; m[9] = (16384.0f - m[3] * (sx < 0 ? -1.0f : 1.0f)) / ax;
      m[10] = -(16384.0f + m[4] * (sy < 0 ? -1.0f : 1.0f)) / ay; m[11] = (16384.0f - m[4] * (sy < 0 ? -1.0f : 1.0f)) / ay;
      if (tris) {
          float x0 = pgl_min(st->vp_x, st->vp_x + st->vp_w), x1 = pgl_max(st->vp_x, st->vp_x + st->vp_w), y0 = pgl_min(st->vp_y, st->vp_y + st->vp_h), y1 = pgl_max(st->vp_y, st->vp_y + st->vp_h);
          m[12] = pgl_max(0, pgl_floor(x0)); m[13] = pgl_max(0, pgl_ceil(x1) - 1.0f); m[14] = pgl_max(0, pgl_floor(y0)); m[15] = pgl_max(0, pgl_ceil(y1) - 1.0f);
      } else { m[13] = (float)(st->fb_width - 1); m[15] = (float)(st->fb_height - 1); }
      OUT(CMD(0, 33, 2), g); }
    { u32 g; float *m = dyn(d, 8, 32, &g); m[0] = 0.0f; m[1] = 1.0f; OUT(CMD(0, 35, 2), g); }
    { u32 g; u32 *m = dyn(d, 8, 32, &g);
      int x0 = 0, y0 = 0, x1 = st->fb_width, y1 = st->fb_height;
      if (st->scissor_on) { x0 = PGL_MAX(0, st->scissor[0]); y0 = PGL_MAX(0, st->scissor[1]); x1 = PGL_MIN(x1, st->scissor[0] + st->scissor[2]); y1 = PGL_MIN(y1, st->scissor[1] + st->scissor[3]); }
      if (x0 >= x1 || y0 >= y1) { m[0] = 1u << 16 | 1u; m[1] = 0; }                                       /* empty: min > max */
      else { m[0] = (u32)y0 << 16 | (u32)x0; m[1] = (u32)(y1 - 1) << 16 | (u32)(x1 - 1); }
      OUT(CMD(0, 15, 2), g); }
    u32 pv = st->flat_first ? 0u : 2u | 1u << 2 | 2u << 4;                                                /* provoking vertex: fan, line, triangle */
    if (st->flat_first) pv = 1u;
    OUT(CMD(0, 18, 4), 1u << 17 | 1u << 20 | 1u << 10, 1u << 31 | (u32)(st->clip_z01 != 0) << 30 | (u32)tris << 28 | 1u << 26 | clipmask << 16 | (u32)fs->linear_bary << 8 | pv,
        1u << 17 | 0x7FFu << 6 | 1u << 5);
    float lw = pgl_clampf(st->line_width, 1.0f, 2047.0f), ps = pgl_clampf(st->point_size, 1.0f, 255.875f);
    OUT(CMD(0, 19, 4), (u32)(lw * 128.0f + 0.5f) << 12 | 1u << 10 | 2, 0,
        (st->flat_first ? 0u << 29 | 0u << 27 | 1u << 25 : 2u << 29 | 1u << 27 | 2u << 25) | (st->program_point_size ? 0u : 1u << 11) | (u32)(ps * 8.0f + 0.5f));
    { static const u8 fill[3] = { 2, 1, 0 };  /* GL_POINT, GL_LINE, GL_FILL */
      u32 cull = st->cull == 3 ? 0u : st->cull == 1 ? 2u : st->cull == 2 ? 3u : 1u, zc = st->depth_clamp ? 0u : 1u;
      /* our row 0 is the hardware's top row: counter-clockwise turns around */
      OUT(CMD(0, 80, 5), zc | zc << 26 | 1u << 1 | (u32)fill[(st->poly_back - GL_POINT) % 3] << 3 | (u32)fill[(st->poly_front - GL_POINT) % 3] << 5 |
          (u32)(st->offset_point != 0) << 7 | (u32)(st->offset_line != 0) << 8 | (u32)(st->offset_fill != 0) << 9 | cull << 16 | (st->front_ccw ? 0u : 1u) << 21,
          f2u(st->offset_units), f2u(st->offset_factor), 0); }
    /* interpolation */
    { u32 rl = (u32)PGL_MAX(1, (fs->nattr + 1) / 2);
      OUT(CMD(0, 31, 6), 1u << 29 | 1u << 28 | (u32)fs->nattr << 22 | 1u << 20 | rl << 11 | (u32)(1 + vs->clip_slots / 2) << 5,
          st->point_sprite || topo == TOPO_POINTS ? fs->point_mask : 0, fs->flat_mask, 0xFFFFFFFFu, 0xFFFFFFFFu); }
    zeros(d, 0, 81, 11);
    OUT(CMD(0, 20, 2), 1u << 31 | (1u | (fs->linear_bary ? 8u : 0u)) << 11);

    /* fragment shader */
    { int two = fs->k16.code != NULL;
      u32 nf = (u32)PGL_MIN(4, (fs->ntex + 3) / 4);
      OUT(CMD(0, 32, 12), fv->ksp8, 0, 1u << 30 | nf << 27 | (u32)(fs->tex_base + fs->ntex) << 18, fs->scratch ? d->scratch.gpu | log2k(fs->scratch) : 0, 0,
          (u32)(d->ws->ps_threads - 1) << 23 | (u32)(fs->npush > 0) << 11 | (u32)two << 1 | 1u,
          (u32)fs->k8.grf_start << 16 | (two ? (u32)fs->k16.grf_start : 0u), 0, 0, two ? fv->ksp16 : 0, 0);
      OUT(CMD(0, 79, 2), 1u << 31 | (u32)(fs->uses_kill != 0) << 28 | (u32)(fs->writes_depth != 0) << 26 | (u32)fs->uses_depth << 24 | (u32)fs->uses_w << 23 | (u32)(fs->nattr > 0) << 8); }

    /* blending */
    int any = 0;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) any |= st->color[i] != NULL;
    { u32 g; u32 *b = dyn(d, 4 + 8 * 8, 64, &g);
      int on = st->blend && !st->logic_op_on;
      u32 sr = factor_hw(st->blend_src_rgb), dr = factor_hw(st->blend_dst_rgb), sa = factor_hw(st->blend_src_a), da = factor_hw(st->blend_dst_a), er = blendeq_hw(st->blend_eq_rgb), ea = blendeq_hw(st->blend_eq_a);
      if (er >= 3) sr = dr = 1;               /* min and max take the plain values */
      if (ea >= 3) sa = da = 1;
      if (sa == 6) sa = 1;                    /* alpha of GL_SRC_ALPHA_SATURATE is 1 */
      if (da == 6) da = 1;
      u32 e0 = (u32)!(st->color_mask & 4) | (u32)!(st->color_mask & 2) << 1 | (u32)!(st->color_mask & 1) << 2 | (u32)!(st->color_mask & 8) << 3;
      e0 |= ea << 5 | da << 8 | sa << 13 | er << 18 | dr << 21 | sr << 26 | (u32)on << 31;
      u32 e1 = 3u | (st->logic_op_on ? 1u << 31 | logic_hw(st->logic_op) << 27 : 0);                       /* clamp to [0, 1] before and after */
      b[0] = on ? 1u << 30 : 0;
      for (int i = 0; i < 8; i++) { b[1 + 2 * i] = e0; b[2 + 2 * i] = e1; }
      OUT(CMD(0, 36, 2), g | 1);
      OUT(CMD(0, 77, 2), (u32)(any && st->color_mask) << 30 | (u32)on << 29 | sa << 24 | da << 19 | sr << 14 | dr << 9 | (u32)on << 7); }
    { u32 g; u32 *b = dyn(d, 24, 64, &g); memcpy(b + 2, st->blend_color, 16); OUT(CMD(0, 14, 2), g | 1); }
    /* depth and stencil */
    { const pgl_stencil_side *a = &st->stencil[0], *b = &st->stencil[1];
      int dt = st->depth && st->depth_test, sten = st->depth && st->stencil_test;
      u32 w1 = (u32)(dt && st->depth_write) | (u32)dt << 1 | cmp_hw(st->depth_func) << 5;
      if (sten) w1 |= 1u << 2 | 1u << 3 | 1u << 4 | cmp_hw(a->func) << 8 | stencil_hw(a->sfail) << 29 | stencil_hw(a->zfail) << 26 | stencil_hw(a->zpass) << 23 |
                      cmp_hw(b->func) << 20 | stencil_hw(b->sfail) << 17 | stencil_hw(b->zfail) << 14 | stencil_hw(b->zpass) << 11;
      OUT(CMD(0, 78, 4), w1, sten ? (u32)a->mask << 24 | (u32)a->wmask << 16 | (u32)b->mask << 8 | b->wmask : 0, sten ? (u32)a->ref << 8 | b->ref : 0); }
    if (newfb) {
        gen9_image *z = (gen9_image *)st->depth;
        pipe_control(d, PC_DEPTH_STALL); pipe_control(d, PC_DEPTH_FLUSH); pipe_control(d, PC_DEPTH_STALL);
        if (z) {
            OUT(CMD(0, 5, 8), 1u << 29 | 1u << 28 | 1u << 27 | 3u << 18 | (z->pitch - 1), z->bo.gpu, 0, (u32)(z->h - 1) << 18 | (u32)(z->w - 1) << 4, MOCS_WB, 0, ((u32)z->h + 3) >> 2);
            zeros(d, 0, 7, 5);
            OUT(CMD(0, 6, 5), 1u << 31 | MOCS_WB << 22 | (z->spitch * 2 - 1), z->sbo.gpu, 0, ((u32)z->h + 7) >> 2 & ~1u);
        } else {
            OUT(CMD(0, 5, 8), 7u << 29 | 1u << 18, 0, 0, 0, 0, 0, 0);
            zeros(d, 0, 7, 5); zeros(d, 0, 6, 5);
        }
        OUT(CMD(0, 4, 3), 0, 1);             /* CLEAR_PARAMS */
        OUT(CMD(1, 0, 4), 0, (u32)(st->fb_height - 1) << 16 | (u32)(st->fb_width - 1), 0);                 /* DRAWING_RECTANGLE */
        memcpy(d->fb_color, st->color, sizeof d->fb_color); d->fb_depth = st->depth;
    }

    /* constants, then the binding tables (gen9 takes over new constants with the binding table pointer) */
    u32 vc = push_constants(d, vs, st), fc = push_constants(d, fs, st), vbt = d->bt_at, vsam, fsam;
    u32 *bt = (u32 *)(d->cur->surf.cpu + vbt);
    int nv = vs->tex_base + vs->ntex, nf = fs->tex_base + fs->ntex;
    u32 fbt = vbt + (((u32)nv * 4 + 31) & ~31u);
    d->bt_at = fbt + (((u32)nf * 4 + 31) & ~31u);
    memset(bt, 0, d->bt_at - vbt);
    u32 *fb = (u32 *)(d->cur->surf.cpu + fbt);
    if (!vs->uses_ubo) { u32 at = surface_state(d, bt, 0); SS(at)[0] = 7u << 29 | FMT_BGRA8 << 18 | 3u << 12; }
    for (int i = 0; i < fs->nrt; i++) {
        gen9_image *c = (gen9_image *)st->color[i];
        u32 at = surface_state(d, fb, i);
        if (c) ss_2d(d, at, c->bo.gpu, FMT_BGRA8, c->w, c->h, c->pitch, (u32)(c->h + 3) & ~3u, c->linear, 0, 1, 1, c->linear ? MOCS_PTE : MOCS_WB);
        else { SS(at)[0] = 7u << 29 | FMT_BGRA8 << 18 | 3u << 12; SS(at)[2] = (u32)(st->fb_height - 1) << 16 | (u32)(st->fb_width - 1); }
    }
    if (!fs->uses_ubo) { u32 at = surface_state(d, fb, fs->ubo_bti); SS(at)[0] = 7u << 29 | FMT_BGRA8 << 18 | 3u << 12; }
    stage_tables(d, vs, st, vv, bt, &vsam); stage_tables(d, fs, st, fvw, fb, &fsam);
    OUT(CMD(0, 43, 2), vsam); OUT(CMD(0, 47, 2), fsam);
    emit_push(d, 21, vs, vc); emit_push(d, 23, fs, fc);
    OUT(CMD(0, 38, 2), vbt); OUT(CMD(0, 42, 2), fbt);
    return 1;
}

/* ==== drawing ============================================================ */
/* the primitives as lists of points, lines or triangles, with the provoking vertex where the hardware looks for it (last, or first in
 * Direct3D's order). Returns the number of indices, *seq: they are just 0, 1, 2 ... */
static int flat_used(const glsl_program *gp, const pgl_draw_state *st)
{
    for (int i = 0; i < gp->nvary; i++) if ((gp->vary[i].flags & PGL_VARY_FLAT) || ((gp->vary[i].flags & PGL_VARY_COLOR) && st->flatshade)) return 1;
    return 0;
}
static int list_size(u32 mode, int n)
{
    switch (mode) {
    case GL_POINTS: return n;
    case GL_LINES: return n & ~1;
    case GL_LINE_STRIP: return n > 1 ? (n - 1) * 2 : 0;
    case GL_LINE_LOOP: return n > 2 ? n * 2 : n == 2 ? 2 : 0;
    case GL_TRIANGLES: return n / 3 * 3;
    case GL_TRIANGLE_STRIP: case GL_TRIANGLE_FAN: case GL_POLYGON: return n > 2 ? (n - 2) * 3 : 0;
    case GL_QUADS: return n / 4 * 6;
    case GL_QUAD_STRIP: return n > 3 ? (n - 2) / 2 * 6 : 0;
    }
    return 0;
}
static void build_list(u32 *o, const pgl_draw *dr, int ff, int flat)
{
    const u32 *ix = dr->indices;
    int n = dr->count;
    u32 nv = (u32)dr->nverts;
    #define I(i) (ix ? (ix[i] < nv ? ix[i] : 0) : (u32)(i) < nv ? (u32)(i) : 0)
    /* a triangle whose provoking corner is number p: turned so that it comes first / last; the winding stays */
    #define TRI(a, b, c, p) do { u32 t_[3] = { I(a), I(b), I(c) }; int r_ = ((p) + (ff ? 0 : 1)) % 3; *o++ = t_[r_]; *o++ = t_[(r_ + 1) % 3]; *o++ = t_[(r_ + 2) % 3]; } while (0)
    switch (dr->mode) {
    case GL_POINTS: case GL_LINES: case GL_TRIANGLES: { int m = list_size(dr->mode, n); for (int i = 0; i < m; i++) *o++ = I(i); break; }
    case GL_LINE_LOOP: case GL_LINE_STRIP:
        for (int i = 0; i + 1 < n; i++) { *o++ = I(i); *o++ = I(i + 1); }
        if (dr->mode == GL_LINE_LOOP && n > 2) { *o++ = I(n - 1); *o++ = I(0); }
        break;
    case GL_TRIANGLE_STRIP: for (int i = 0; i + 2 < n; i++) { if (i & 1) TRI(i + 1, i, i + 2, ff ? 1 : 2); else TRI(i, i + 1, i + 2, ff ? 0 : 2); } break;
    case GL_TRIANGLE_FAN: for (int i = 1; i + 1 < n; i++) TRI(0, i, i + 1, ff ? 1 : 2); break;
    case GL_POLYGON: for (int i = 1; i + 1 < n; i++) TRI(i, i + 1, 0, 2); break;
    case GL_QUADS:                           /* flat colours need corner 3 in both halves; else the software rasteriser's diagonal */
        for (int i = 0; i + 3 < n; i += 4) { if (flat) { TRI(i, i + 1, i + 3, 2); TRI(i + 1, i + 2, i + 3, 2); } else { TRI(i, i + 1, i + 2, 2); TRI(i, i + 2, i + 3, 2); } }
        break;
    case GL_QUAD_STRIP: for (int i = 0; i + 3 < n; i += 2) { TRI(i, i + 1, i + 3, 2); TRI(i, i + 3, i + 2, 1); } break;
    }
    #undef TRI
    #undef I
}

static void sw_state_of(gen9 *d, const pgl_draw_state *st, pgl_draw_state *s)
{
    *s = *st;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) s->color[i] = to_sw(d, (gen9_image *)st->color[i]);
    s->depth = to_sw(d, (gen9_image *)st->depth);
    for (int i = 0; i < PGL_MAX_TEX_UNITS; i++) s->tex[i] = tex_sw(d, (gen9_texture *)st->tex[i]);
    s->program = st->program ? prog_sw(d, (gen9_program *)st->program) : NULL;
}
static void sw_drew(gen9 *d, const pgl_draw_state *st)      /* the software copies of the targets are the current ones */
{
    if (d->st.lost) return;
    for (int i = 0; i <= PGL_MAX_DRAWBUFS; i++) {
        gen9_image *m = (gen9_image *)(i < PGL_MAX_DRAWBUFS ? st->color[i] : st->depth);
        if (m) { m->serial++; m->sw_ok = 1; if (m->linear) d->sw->flush(d->sw); else m->gpu_ok = 0; }
    }
}
static void sw_draw(gen9 *d, const pgl_draw_state *st, const pgl_draw *dr)
{
    pgl_draw_state s;
    if (!d->st.lost) d->st.sw_draws++;
    sw_state_of(d, st, &s);
    d->sw->draw(d->sw, &s, dr);
    sw_drew(d, st);
}

static int gpu_draw(gen9 *d, const pgl_draw_state *st, const pgl_draw *dr)
{
    gen9_program *p = (gen9_program *)st->program;
    if (!p->vs_ok) { memcpy(d->st.last_reason, p->vs.why, 96); return 0; }
    int topo = dr->mode == GL_POINTS ? TOPO_POINTS : (dr->mode == GL_LINES || dr->mode == GL_LINE_STRIP || dr->mode == GL_LINE_LOOP) ? TOPO_LINES : TOPO_TRIS;
    int count = list_size(dr->mode, dr->count);
    if (!count) return 1;
    if (topo == TOPO_POINTS && !st->program_point_size && st->point_size > 255.0f) { pgl_snprintf(d->st.last_reason, 96, "points over 255 pixels"); return 0; }
    if (st->fb_width > 16384 || st->fb_height > 16384) return 0;
    gen9_variant *fv = fs_variant(d, p, st);
    if (!fv->ok) { memcpy(d->st.last_reason, fv->sh.why, 96); return 0; }
    for (int tries = 0; ; tries++) {
        if (!need(d)) return 0;
        int same = d->have_last && d->last_topo == topo && d->last.program == st->program && d->last.nslots == st->nslots;
        if (same) { pgl_draw_state t = *st; t.uniforms = d->last.uniforms; same = !memcmp(&t, &d->last, sizeof t) && !memcmp(st->uniforms, d->last_u, sizeof(float[4]) * (size_t)st->nslots); }
        if (same) for (int i = 0; i < PGL_MAX_TEX_UNITS && same; i++) {        /* a texture's contents changed */
            gen9_texture *t = (gen9_texture *)st->tex[i];
            if (t && tex_sig(t) != t->sig) same = 0;
        }
        if (same) for (int i = 0; i <= PGL_MAX_DRAWBUFS; i++) { gen9_image *m = (gen9_image *)(i < PGL_MAX_DRAWBUFS ? st->color[i] : st->depth); if (m && !m->gpu_ok) same = 0; }
        if (same) break;
        int r = emit_state(d, st, p, fv, topo);
        if (r > 0) {
            if (d->last_ucap < st->nslots + 1) { d->last_ucap = st->nslots + 64; d->last_u = realloc(d->last_u, sizeof(float[4]) * (size_t)d->last_ucap); }
            memcpy(d->last_u, st->uniforms, sizeof(float[4]) * (size_t)st->nslots);
            for (int i = 0; i < PGL_MAX_TEX_UNITS; i++) if (st->tex[i]) ((gen9_texture *)st->tex[i])->sig = tex_sig((gen9_texture *)st->tex[i]);
            d->last = *st; d->last.uniforms = (const float (*)[4])d->last_u; d->have_last = 1; d->last_topo = topo;
            break;
        }
        d->have_last = 0;
        if (r == 0 || tries > 3) return 0;
    }
    /* vertex data: one buffer per attribute of the program */
    const glsl_program *gp = p->gp;
    int ne = gp->nvs_in, nv = dr->nverts, pairs = PGL_MAX(2, (ne + 1) & ~1);
    u32 vb[34][3];
    for (int i = 0; i < ne; i++) {
        int src = gp->vs_in[i].src;
        const float (*s)[4] = src < PGL_ATTR_COUNT ? dr->attr[src] : NULL;
        if (src == PGL_ATTR_VERTEXID) {
            float *o = upload(d, (u32)nv * 4, 64, &vb[i][0]);
            if (!o) return 0;
            for (int k = 0; k < nv; k++) o[k] = (float)(dr->vertex_id_base + k);
            vb[i][1] = 4; vb[i][2] = (u32)nv * 4;
        } else if (src == PGL_ATTR_INSTANCEID || !s) {
            float *o = upload(d, 16, 64, &vb[i][0]);
            if (!o) return 0;
            if (src == PGL_ATTR_INSTANCEID) { o[0] = (float)dr->instance_id; o[1] = o[2] = 0; o[3] = 1; } else memcpy(o, dr->attr_const[src], 16);
            vb[i][1] = 0; vb[i][2] = 16;
        } else {
            if ((u64)nv * 16 > 0x10000000u) return 0;
            void *o = upload(d, (u32)nv * 16, 64, &vb[i][0]);
            if (!o) return 0;
            memcpy(o, s, (size_t)nv * 16);
            vb[i][1] = 16; vb[i][2] = (u32)nv * 16;
        }
    }
    int seq = !dr->indices && (dr->mode == GL_TRIANGLES || dr->mode == GL_LINES || dr->mode == GL_POINTS) && count <= nv;
    u32 ig = 0;
    if (!seq) {
        u32 *o = upload(d, (u32)count * 4, 64, &ig);
        if (!o) return 0;
        build_list(o, dr, st->flat_first != 0, flat_used(gp, st));
    }
    if (ne) {
        u32 *o = bspace(d, 1 + 4 * ne);
        *o++ = CMD(0, 8, 1 + 4 * ne);
        for (int i = 0; i < ne; i++) { *o++ = (u32)i << 26 | MOCS_WB << 16 | 1u << 14 | vb[i][1]; *o++ = vb[i][0]; *o++ = 0; *o++ = vb[i][2]; }
    }
    { u32 *o = bspace(d, 1 + 2 * pairs);
      *o++ = CMD(0, 9, 1 + 2 * pairs);
      for (int i = 0; i < pairs; i++) {
          int id = i < ne && gp->vs_in[i].src == PGL_ATTR_VERTEXID;
          if (i < ne) { *o++ = (u32)i << 26 | 1u << 25 | (id ? 0xD8u : 0u) << 16; *o++ = id ? 1u << 28 | 2u << 24 | 2u << 20 | 3u << 16 : 1u << 28 | 1u << 24 | 1u << 20 | 1u << 16; }
          else { *o++ = 1u << 25; *o++ = 2u << 28 | 2u << 24 | 2u << 20 | 3u << 16; }                       /* filler: (0, 0, 0, 1) without a fetch */
      } }
    for (int i = 0; i < pairs; i++) OUT(CMD(0, 73, 3), (u32)i, 0);
    if (!seq) OUT(CMD(0, 10, 5), 2u << 8 | MOCS_WB, ig, 0, (u32)count * 4);
    OUT(CMD(0, 75, 2), (u32)topo);
    OUT(CMD(3, 0, 7), (seq ? 0u : 1u << 8) | (u32)topo, (u32)count, 0, 1, 0, 0);
    for (int i = 0; i <= PGL_MAX_DRAWBUFS; i++) {
        gen9_image *m = (gen9_image *)(i < PGL_MAX_DRAWBUFS ? st->color[i] : st->depth);
        if (m) { m->used = m->written = d->seq; m->serial++; m->sw_ok = 0; }
    }
    p->used = d->seq;
    return 1;
}

static void g_draw(pgl_driver *drv, const pgl_draw_state *st, const pgl_draw *dr)
{
    gen9 *d = (gen9 *)drv;
    if (!st->program || (!st->color[0] && !st->depth)) return;
    if (dr->count <= 0 || dr->nverts <= 0 || st->fb_width <= 0 || st->fb_height <= 0) return;
    if (((gen9_program *)st->program)->gp->pos_reg < 0) return;
    if (!d->st.lost && gpu_draw(d, st, dr)) { d->st.gpu_draws++; return; }
    if (!d->st.lost && !d->logged) { d->logged = 1; plat_log("Intel Gen9 3D: a draw goes to the software rasteriser: %s\n", d->st.last_reason); }
    sw_draw(d, st, dr);
}

/* ==== clears: a rectangle over the scissor ================================ */
static void make_clear_program(gen9 *d)
{
    glsl_program *g = pgl_zalloc(sizeof *g);
    ir_inst *v = pgl_zalloc(sizeof *v), *f = pgl_zalloc(sizeof *f);
    v->op = f->op = IR_MOV; v->wmask = f->wmask = 15; v->swz[0] = f->swz[0] = SWZ_XYZW; v->swz[1] = v->swz[2] = f->swz[1] = f->swz[2] = SWZ_XYZW;
    v->dst = 1; v->src[0] = 0; f->dst = 1; f->src[0] = 0;
    v->src[1] = v->src[2] = 2; f->src[1] = f->src[2] = 2;
    g->vs.code = v; g->vs.ncode = 1; g->vs.nregs = 3; g->vs.nin = 1;
    g->fs.code = f; g->fs.ncode = 1; g->fs.nregs = 3;
    g->fs.ubc = pgl_zalloc(sizeof *g->fs.ubc); g->fs.nubc = 1;
    g->nslots = 1; g->nvs_in = 1;
    g->pos_reg = 1; g->psize_reg = g->clipdist_reg = g->clipvertex_reg = g->depth_reg = -1;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) g->color_reg[i] = i ? -1 : 1;
    g->frag_broadcast = 1;
    d->clear_gp = g;
    d->clear_prog = (gen9_program *)g_program_create(&d->base, g);
}
static void g_clear(pgl_driver *drv, const pgl_draw_state *st, int what, const float color[4], float depth, int stencil, int stencil_mask)
{
    gen9 *d = (gen9 *)drv;
    if (st->fb_width <= 0 || st->fb_height <= 0) return;
    if (!st->depth) what &= ~(PGL_CLEAR_DEPTH | PGL_CLEAR_STENCIL);
    int any = 0;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) any |= st->color[i] != NULL;
    if (!any || !(st->color_mask & 15)) what &= ~PGL_CLEAR_COLOR;
    if (!st->depth_write) what &= ~PGL_CLEAR_DEPTH;
    if (!(stencil_mask & 255)) what &= ~PGL_CLEAR_STENCIL;
    if (!what) return;
    if (!d->st.lost) {
        if (!d->clear_prog) make_clear_program(d);
        pgl_draw_state s;
        memset(&s, 0, sizeof s);
        if (what & PGL_CLEAR_COLOR) memcpy(s.color, st->color, sizeof s.color);
        s.depth = st->depth; s.fb_width = st->fb_width; s.fb_height = st->fb_height;
        s.vp_w = (float)st->fb_width; s.vp_h = (float)st->fb_height; s.depth_far = 1.0f;
        s.scissor_on = st->scissor_on; memcpy(s.scissor, st->scissor, sizeof s.scissor);
        s.poly_front = s.poly_back = GL_FILL; s.depth_clamp = 1; s.clip_z01 = 1; s.line_width = s.point_size = 1.0f; s.color_mask = st->color_mask;
        s.blend_src_rgb = s.blend_src_a = GL_ONE; s.blend_eq_rgb = s.blend_eq_a = GL_FUNC_ADD; s.logic_op = GL_COPY; s.alpha_func = GL_ALWAYS;
        s.depth_func = GL_ALWAYS;
        if (what & PGL_CLEAR_DEPTH) s.depth_test = s.depth_write = 1;
        if (what & PGL_CLEAR_STENCIL) {
            s.stencil_test = 1;
            for (int i = 0; i < 2; i++) { s.stencil[i].func = GL_ALWAYS; s.stencil[i].sfail = s.stencil[i].zfail = s.stencil[i].zpass = GL_REPLACE; s.stencil[i].ref = (u8)stencil; s.stencil[i].mask = 255; s.stencil[i].wmask = (u8)stencil_mask; }
        }
        float u[1][4]; memcpy(u[0], color, 16);
        for (int i = 0; i < 4; i++) u[0][i] = pgl_clampf(u[0][i], 0.0f, 1.0f);
        s.uniforms = (const float (*)[4])u; s.nslots = 1; s.program = (drv_program *)d->clear_prog;
        float z = pgl_clampf(depth, 0.0f, 1.0f);
        const float pos[4][4] = { { -1, -1, z, 1 }, { 1, -1, z, 1 }, { 1, 1, z, 1 }, { -1, 1, z, 1 } };
        pgl_draw dr;
        memset(&dr, 0, sizeof dr);
        dr.mode = GL_TRIANGLE_FAN; dr.count = dr.nverts = 4; dr.attr[0] = pos;
        if (gpu_draw(d, &s, &dr)) { d->st.clears++; return; }
        if (!d->st.lost) d->st.sw_draws++;
    }
    pgl_draw_state s;
    sw_state_of(d, st, &s);
    d->sw->clear(d->sw, &s, what, color, depth, stencil, stencil_mask);
    sw_drew(d, st);
}

/* ==== the end of a GPU context =========================================== */
static void go_lost(gen9 *d, const char *why)
{
    if (d->st.lost) return;
    d->st.lost = 1;
    pgl_snprintf(d->st.last_reason, 96, "%s", why);
    plat_log("Intel Gen9 3D: %s; the software rasteriser takes over\n", why);
    /* the images are ordinary memory: what the GPU wrote so far is there */
    for (gen9_image *i = d->images; i; i = i->next) {
        if (i->sw_ok && i->sw) continue;
        if (!i->sw) i->sw = i->linear ? d->sw->image_wrap(d->sw, i->w, i->h, i->fmt, i->px) : d->sw->image_create(d->sw, i->w, i->h, i->fmt);
        if (!i->sw) continue;
        if (!i->linear) raw_read(i, 0, 0, i->w, i->h, d->sw->image_map(d->sw, i->sw), i->w);
        i->sw_ok = 1;
    }
}
static void g_flush(pgl_driver *drv)
{
    gen9 *d = (gen9 *)drv;
    if (!d->st.lost) { u64 s = d->open ? d->seq : d->seq - 1; wait_seq(d, s); }
    if (d->st.lost || d->st.sw_draws) d->sw->flush(d->sw);
}
static void g_destroy(pgl_driver *drv)
{
    gen9 *d = (gen9 *)drv;
    g_flush(drv);
    while (d->programs) g_program_destroy(drv, (drv_program *)d->programs);
    if (d->black_tex) g_texture_destroy(drv, (drv_texture *)d->black_tex);
    while (d->images) g_image_destroy(drv, (drv_image *)d->images);
    d->done = ~0ull; reap(d);
    for (int i = 0; i < NFRAMES; i++) {
        frame *f = &d->f[i];
        bo_release(d, &f->batch, 0); bo_release(d, &f->dyn, 0); bo_release(d, &f->surf, 0);
        for (int k = 0; k < f->nup; k++) bo_release(d, &f->up[k], 0);
    }
    bo_release(d, &d->scratch, 0);
    if (d->clear_gp) { free(d->clear_gp->vs.code); free(d->clear_gp->fs.code); free(d->clear_gp->fs.ubc); free(d->clear_gp); }
    d->ws->destroy(d->ws);
    d->sw->destroy(d->sw);
    free(d->last_u); free(d);
}

void gen9_driver_stats(pgl_driver *drv, gen9_stats *s) { *s = ((gen9 *)drv)->st; }

pgl_driver *gen9_driver_create(gen9_winsys *w)
{
    gen9 *d = pgl_zalloc(sizeof *d);
    d->ws = w; d->seq = 1; d->sw = sw_driver_create();
    static char name[96];
    pgl_snprintf(name, sizeof name, "Portals GL (%s, Gen9)", w->name);
    d->base.name = name;
    d->base.destroy = g_destroy;
    d->base.image_create = g_image_create; d->base.image_destroy = g_image_destroy; d->base.image_write = g_image_write; d->base.image_read = g_image_read;
    d->base.image_map = g_image_map; d->base.image_wrap = g_image_wrap;
    d->base.texture_create = g_texture_create; d->base.texture_destroy = g_texture_destroy; d->base.texture_set_image = g_texture_set_image;
    d->base.program_create = g_program_create; d->base.program_destroy = g_program_destroy;
    d->base.draw = g_draw; d->base.clear = g_clear; d->base.flush = g_flush;
    int ok = 1;
    for (int i = 0; i < NFRAMES && ok; i++)
        ok = w->bo_create(w, BATCH_BYTES, &d->f[i].batch) && w->bo_create(w, DYN_BYTES, &d->f[i].dyn) && w->bo_create(w, SURF_BYTES, &d->f[i].surf);
    if (ok) {
        new_batch(d);
        d->black = (gen9_image *)g_image_create(&d->base, 1, 1, PGL_FMT_BGRA8);
        ok = d->black != NULL;
    }
    if (!ok) {
        for (int i = 0; i < NFRAMES; i++) { if (d->f[i].batch.size) w->bo_free(w, &d->f[i].batch); if (d->f[i].dyn.size) w->bo_free(w, &d->f[i].dyn); if (d->f[i].surf.size) w->bo_free(w, &d->f[i].surf); }
        d->sw->destroy(d->sw); free(d);
        return NULL;
    }
    const u32 px = 0xFF000000u;
    g_image_write(&d->base, (drv_image *)d->black, 0, 0, 1, 1, &px, 1);
    d->black_tex = (gen9_texture *)g_texture_create(&d->base, PGL_TEX_2D);
    d->black_tex->img[0][0] = d->black;
    return &d->base;
}
