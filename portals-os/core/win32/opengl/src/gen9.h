/*
 * gen9.h - the Intel Gen9 backend behind drv.h: what it needs from the
 * system it runs on (gen9_winsys: buffer objects, submission, fences) and
 * how a front end gets a driver (pgl_driver_create).
 */
#ifndef PGL_GEN9_H
#define PGL_GEN9_H

#include "drv.h"

typedef struct gen9_bo { u32 handle, gpu, size; u8 *cpu; } gen9_bo;      /* gpu: address in this process's GPU address space (below 4 GB) */

typedef struct gen9_winsys gen9_winsys;
struct gen9_winsys {
    char name[64];                           /* "Intel Skylake GT2" */
    int  vs_threads, ps_threads;             /* thread limits of the part (3DSTATE_VS, per PSD in 3DSTATE_PS) */
    int  urb_kb, gt;                         /* URB size; GT1..GT4 (0: not known) */
    int  (*bo_create)(gen9_winsys *w, u32 size, gen9_bo *bo);                 /* zeroed, coherent with the CPU; 1 ok */
    int  (*bo_wrap)(gen9_winsys *w, void *mem, u32 size, gen9_bo *bo);        /* a window's shared surface; NULL: cannot */
    void (*bo_free)(gen9_winsys *w, gen9_bo *bo);                             /* the GPU is done with it */
    int  (*submit)(gen9_winsys *w, u32 batch, u32 bytes, u64 *fence);         /* 1 ok, 0: the context is lost */
    int  (*wait)(gen9_winsys *w, u64 fence, int ms);                          /* 1 done, 0 not yet, -1 the GPU hung or the context is lost */
    void (*destroy)(gen9_winsys *w);
};

typedef struct gen9_stats { u64 gpu_draws, sw_draws, clears, batches, submits_failed; int lost; char last_reason[96]; } gen9_stats;

pgl_driver *gen9_driver_create(gen9_winsys *w);          /* NULL: w stays the caller's */
void        gen9_driver_stats(pgl_driver *d, gen9_stats *s);
extern int  gen9_grf_limit, gen9_simd8_only;              /* tests: registers the allocator may use (0 = all); no SIMD16 kernels */
extern void (*gen9_code_hook)(u32 gpu, const u32 *code, int size, int grf_start);   /* tests: sees every kernel */

gen9_winsys *gen9_system_winsys(void);                    /* NULL: no usable GPU, or switched off */

/* Y-tiled and W-tiled memory (gen9_tile.c): pitch in bytes; X, Y, W, H in pixels (32-bit ones, 8-bit ones for W) */
void gen9_ytile_write(u8 *dst, u32 pitch, int x, int y, int w, int h, const u32 *src, int stride);
void gen9_ytile_read(const u8 *src, u32 pitch, int x, int y, int w, int h, u32 *dst, int stride);
static inline u32 gen9_wtile_offset(u32 pitch, u32 x, u32 y)     /* pitch: 64-byte multiple, bytes per row of stencil values */
{
    u32 bx = x & 63, by = y & 63;
    return (y >> 6) * (pitch << 6) + (x >> 6) * 4096 + ((bx >> 3) << 9) + ((by >> 3) << 6) +
           (((by >> 2) & 1) << 5 | ((bx >> 2) & 1) << 4 | ((by >> 1) & 1) << 3 | ((bx >> 1) & 1) << 2 | (by & 1) << 1 | (bx & 1));
}

#endif
