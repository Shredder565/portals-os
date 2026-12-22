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
    u32 kill[SW_LANES];
} sw_ir_env;
void  sw_ir_load(const ir_prog *p, sw_reg *R, const float (*uniforms)[4]);
void  sw_ir_exec(const ir_prog *p, sw_reg *R, sw_ir_env *env);
float sw_mat_inverse(const float *m, float *out, int n);

struct drv_image { int w, h, fmt; u32 *px; };
struct drv_texture { int target; drv_image *img[6][PGL_MAX_LEVELS]; };
struct drv_program { const glsl_program *gp; };

/* a state block as the queue keeps it */
typedef struct sw_state {
    pgl_draw_state s;
    const glsl_program *gp;
    int vsize, vary_off, back_off, psize_off, clip_off;     /* post-VS vertex layout (floats) */
    int back_slot[PGL_MAX_VARYING];
    int early_z;
    int id;
} sw_state;

void sw_tex_sample(void *ctx, int unit, int op, int target, const float *const coord[4], const float *const a1[4],
                   const float *const a2[4], float out[4][SW_LANES], int fragment);

#endif
