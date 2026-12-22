/*
 * host.c - Portals GL on the build host for the conformance harness: a
 * context with an off-screen "window" (colour + depth/stencil images),
 * made current; pixels read back through glReadPixels like any GL.
 */
#include "gl_ctx.h"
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
void harness_stats(void) { fprintf(stderr, "   tris in %llu drawn %llu fragments %llu\n", (unsigned long long)drv->tris_in, (unsigned long long)drv->tris_drawn, (unsigned long long)drv->fragments); }
