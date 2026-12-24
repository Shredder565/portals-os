/*
 * sw.h - internals of the software backend ("Portals GL" software
 * rasteriser): the IR interpreter (sw_exec.c), texture sampling (sw_tex.c),
 * vertex processing, clipping, setup, tile binning and fragment processing
 * (sw_raster.c), resources and the command queue (sw_drv.c).
 */
#ifndef PGL_SW_H
#define PGL_SW_H

#include "drv.h"
#include "glenums.h"

#define SW_LANES 16
#define SW_TILE 64
typedef struct { float r[4][SW_LANES]; } __attribute__((aligned(64))) sw_reg;

typedef struct sw_ir_env {
    const float (*uniforms)[4];
    int fragment;
    float ddy_sign;
    void *tex_ctx;
    void (*tex)(void *ctx, int unit, int op, int target, const float *const coord[4], const float *const a1[4],
                const float *const a2[4], float out[4][SW_LANES], int fragment);
    u32 kill[SW_LANES] __attribute__((aligned(64)));
} sw_ir_env;
void  sw_ir_load(const ir_prog *p, sw_reg *R, const float (*uniforms)[4]);
void  sw_ir_exec(const ir_prog *p, sw_reg *R, sw_ir_env *env);
float sw_mat_inverse(const float *m, float *out, int n);
void  sw_ir_exec_inst(const ir_inst *q, sw_reg *R, sw_ir_env *env, const u32 *exec);    /* one data instruction; exec NULL: all lanes */

/* the x86-64 JIT (sw_jit.c): the same contract as sw_ir_exec(), bit-identical results */
enum { SW_JIT_OFF, SW_JIT_SSE2, SW_JIT_AVX2 };
typedef struct sw_jit sw_jit;
int     sw_jit_cpu(void);                    /* the best mode this CPU and OS run */
int     sw_jit_mode(void);                   /* the mode in use: sw_jit_cpu() unless PGL_JIT=0|sse2|avx2 or sw_jit_set_mode() */
void    sw_jit_set_mode(int mode);
sw_jit *sw_jit_compile(const ir_prog *p, int avx2);      /* NULL: not compiled, interpret */
void    sw_jit_run(const sw_jit *j, sw_reg *R, sw_ir_env *env);
void    sw_jit_free(sw_jit *j);
size_t  sw_jit_code_size(const sw_jit *j);
void    sw_jit_stats(const sw_jit *j, int *inline_insts, int *call_insts);
extern int sw_jit_verify_on;                 /* PGL_JIT_VERIFY=1: run both and compare (tests) */
int     sw_regs_equal(const sw_reg *a, const sw_reg *b, int nregs, int *reg, int *comp, int *lane);
void    sw_jit_run_verified(const sw_jit *j, const ir_prog *p, sw_reg *R, sw_ir_env *env);
void    sw_jit_verify_stats(u64 *checked, u64 *mismatch);
static inline void sw_run(const sw_jit *j, const ir_prog *p, sw_reg *R, sw_ir_env *env)
{
    if (!j) sw_ir_exec(p, R, env);
    else if (__builtin_expect(sw_jit_verify_on, 0)) sw_jit_run_verified(j, p, R, env);
    else sw_jit_run(j, R, env);
}

struct drv_image {
    int w, h, fmt; u32 *px;
    int wrapped;                 /* px belongs to the caller (image_wrap) */
    /* hierarchical depth (D24S8 images): the largest depth of every 4x4 block and of every tile; always
     * >= what the buffer holds (0xFFFFFF where unknown), kept by the rasteriser, the clears and the writes */
    u32 *hiz, *hiz_tile; u8 *hiz_tile_dirty; int hzw, hzh, htw;
};
void sw_hiz_reset(drv_image *img);       /* nothing is known about the depths any more */
extern int sw_hiz_off, sw_tex_fixed_off, sw_zfix_off;  /* PGL_HIZ=0, PGL_TEXFIX=0, PGL_ZFIX=0: without the hierarchical depth test / the integer texture filter / integer depth */
struct drv_texture { int target; drv_image *img[6][PGL_MAX_LEVELS]; };
struct drv_program { const glsl_program *gp; sw_jit *jit_vs, *jit_fs; };

/* a state block as the queue keeps it */
typedef struct sw_state {
    pgl_draw_state s;
    const glsl_program *gp;
    int vsize, vary_off, back_off, psize_off, clip_off;     /* post-VS vertex layout (floats) */
    int back_slot[PGL_MAX_VARYING];
    int early_z;
    int needs_fragz;             /* the fragment program reads gl_FragCoord: the float depth per pixel is needed */
    int id;
} sw_state;

void sw_tex_sample(void *ctx, int unit, int op, int target, const float *const coord[4], const float *const a1[4],
                   const float *const a2[4], float out[4][SW_LANES], int fragment);

#endif
