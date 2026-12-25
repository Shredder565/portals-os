/*
 * host9.c - the OpenGL conformance harness (tests/opengl/conf/host.c) with
 * the Gen9 backend instead of the software rasteriser: the 20 scenes run
 * through the batches and shaders the backend emits, executed by the
 * interpreter (sim.c). At exit: one line of counters (sim_ws.c). Built with
 * -DGEN9_KERNEL the batches go through the kernel driver (kernel_ws.c).
 * PGL_GEN9_KEEP=1: one driver for all scenes (with PGL_GEN9_FAIL_AT: the
 * scenes after the hang are drawn by its software fallback).
 */
#include "gen9.h"
#include "sim_ws.h"
#include <stdio.h>
#ifdef GEN9_KERNEL
gen9_winsys *kernel_winsys(void);
#define sim_winsys kernel_winsys
#endif
/* PGL_GEN9_WRAP=1: the window's colour buffer is a shared window surface (image_wrap, linear memory), as on Portals */
#ifdef GEN9_KERNEL
unsigned long long fake_share_make(u32 pid, u32 bytes, unsigned long long *phys); void fake_share_free(unsigned long long uva);
static void *share_make(u32 n) { unsigned long long ph; return (void *)(uintptr_t)fake_share_make(100, n, &ph); }
static void share_free(void *p) { fake_share_free((unsigned long long)(uintptr_t)p); }
#else
static void *share_make(u32 n) { return pgl_aligned_alloc(n); }
static void share_free(void *p) { pgl_aligned_free(p); }
#endif
static drv_image *(*real_create)(pgl_driver *, int, int, int); static void (*real_free)(pgl_driver *, drv_image *);
static drv_image *window; static void *window_mem;
static drv_image *create_window(pgl_driver *d, int w, int h, int fmt)
{
    if (window || w != 256 || h != 256 || fmt != PGL_FMT_BGRA8) return real_create(d, w, h, fmt);
    window_mem = share_make(256 * 256 * 4);
    window = d->image_wrap(d, w, h, fmt, window_mem);
    if (!window) { fprintf(stderr, "image_wrap failed\n"); exit(3); }
    return window;
}
static void free_window(pgl_driver *d, drv_image *i) { real_free(d, i); if (i == window) { share_free(window_mem); window = NULL; } }
static void keep(pgl_driver *d) { d->flush(d); }
static pgl_driver *gen9_test_driver(void)
{
    static pgl_driver *kept;
    if (kept) return kept;
    pgl_driver *d = gen9_driver_create(sim_winsys());
    if (!d) { fprintf(stderr, "no driver\n"); exit(3); }
    sim_attach(d);
    if (getenv("PGL_GEN9_WRAP")) { real_create = d->image_create; real_free = d->image_destroy; d->image_create = create_window; d->image_destroy = free_window; }
    if (getenv("PGL_GEN9_KEEP")) { kept = d; d->destroy = keep; }
    return d;
}
#define sw_driver_create gen9_test_driver
#include "../../opengl/conf/host.c"
