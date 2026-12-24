/*
 * host.c - Portals GL on the build host for the conformance harness: a
 * context with an off-screen "window" (colour + depth/stencil images),
 * made current; pixels read back through glReadPixels like any GL.
 */
#include "gl_ctx.h"
#include "sw.h"
#include <stdio.h>

static gl_context *ctx;
static pgl_driver *drv;
static drv_image *col, *zs;

int harness_init(int w, int h, int core)
{
    drv = sw_driver_create();
    ctx = pgl_context_create(drv, NULL, core, core ? 3 : 2, core ? 3 : 1);
    col = drv->image_create(drv, w, h, PGL_FMT_BGRA8);
    zs = drv->image_create(drv, w, h, PGL_FMT_D24S8);
    pgl_set_window(ctx, col, zs, w, h, 1);
    pgl_make_current(ctx);
    return 1;
}
void harness_done(void)
{
    pgl_make_current(NULL);
    pgl_context_destroy(ctx);
    drv->image_destroy(drv, col); drv->image_destroy(drv, zs);
    drv->destroy(drv);
}
/* fragments shaded and written so far, 4x4 blocks and (triangle, tile) pairs rejected by the hierarchical depth test */
void harness_counters(unsigned long long *frags, unsigned long long *hiz_blocks, unsigned long long *hiz_tiles)
{
    drv->flush(drv);
    *frags = drv->fragments; *hiz_blocks = drv->hiz_blocks; *hiz_tiles = drv->hiz_tiles;
}
void harness_stats(void) { fprintf(stderr, "   tris in %llu drawn %llu fragments %llu\n", (unsigned long long)drv->tris_in, (unsigned long long)drv->tris_drawn, (unsigned long long)drv->fragments); }
/* PGL_JIT_VERIFY=1: every vertex batch and pixel block ran through the interpreter and the JIT; returns the mismatches */
int harness_jit_check(void)
{
    u64 checked, bad;
    sw_jit_verify_stats(&checked, &bad);
    if (!sw_jit_verify_on) return 0;
    static const char *const names[] = { "off", "SSE2", "AVX2" };
    printf("%s opengl jit: %llu shader executions (vertex batches and 4x4 pixel blocks of every scene) compared with the interpreter, %s JIT: %llu differ\n",
           bad || !checked ? "FAIL" : "PASS", (unsigned long long)checked, names[sw_jit_mode()], (unsigned long long)bad);
    return bad || !checked ? 1 : 0;
}

const char *harness_jit_name(void) { static const char *const names[] = { "interpreter", "sse2", "avx2" }; return names[sw_jit_mode()]; }
/* wglGetProcAddress for the demo programs built for the host (apps/gltest_host.h) */
#include "gl_protos.h"
static const struct { const char *name; void *fn; } procs[] = {
#include "gl_procs.inc"
};
void *harness_proc(const char *name)
{
    for (size_t i = 0; i < sizeof procs / sizeof procs[0]; i++) if (!strcmp(name, procs[i].name)) return procs[i].fn;
    return NULL;
}
