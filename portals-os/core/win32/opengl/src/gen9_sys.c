/*
 * gen9_sys.c - which driver a front end renders with. On Portals Core the
 * kernel (drivers/gpu/intel/intel_gt.c) says whether the graphics card can be
 * used and is switched on (shell: gpu3d on; off is the default); then the Gen9
 * backend draws, in every other case the software rasteriser, exactly as
 * without this file. PGL_GPU=0 in a program's environment keeps it in
 * software.
 */
#include "gen9.h"

#ifdef _WIN32
#include <windows.h>
#include "../../gpu3d/gpu3d_abi.h"

typedef long long(WINAPI *gpu_call)(int op, u64 a, u64 b, u64 c);
typedef struct { gen9_winsys w; gpu_call call; } portals_ws;

static int p_create(gen9_winsys *w, u32 size, gen9_bo *bo)
{
    gpu3d_bo b;
    if (((portals_ws *)w)->call(GPU3D_BO_CREATE, size, (u64)(uintptr_t)&b, 0) < 0) return 0;
    bo->handle = b.handle; bo->gpu = b.gpu; bo->size = b.size; bo->cpu = (u8 *)(uintptr_t)b.cpu;
    return 1;
}
static int p_wrap(gen9_winsys *w, void *mem, u32 size, gen9_bo *bo)
{
    gpu3d_bo b;
    if (((portals_ws *)w)->call(GPU3D_BO_WRAP, (u64)(uintptr_t)mem, size, (u64)(uintptr_t)&b) < 0) return 0;
    bo->handle = b.handle; bo->gpu = b.gpu; bo->size = b.size; bo->cpu = mem;
    return 1;
}
static void p_free(gen9_winsys *w, gen9_bo *bo) { ((portals_ws *)w)->call(GPU3D_BO_FREE, bo->handle, 0, 0); memset(bo, 0, sizeof *bo); }
static int p_submit(gen9_winsys *w, u32 batch, u32 bytes, u64 *fence) { return ((portals_ws *)w)->call(GPU3D_SUBMIT, batch, bytes, (u64)(uintptr_t)fence) >= 0; }
static int p_wait(gen9_winsys *w, u64 fence, int ms) { long long r = ((portals_ws *)w)->call(GPU3D_WAIT, fence, (u64)ms, 0); return r < 0 ? -1 : r > 0; }
static void p_destroy(gen9_winsys *w) { ((portals_ws *)w)->call(GPU3D_CLOSE, 0, 0, 0); free(w); }

gen9_winsys *gen9_system_winsys(void)
{
    HMODULE m = GetModuleHandleA("portalsgpu.dll");
    if (!m && GetModuleHandleA("gdi32.dll") && GetProcAddress(GetModuleHandleA("gdi32.dll"), "GdiSurfaceCreate")) m = LoadLibraryA("portalsgpu.dll");      /* only on Portals */
    gpu_call call = m ? (gpu_call)(void *)GetProcAddress(m, "PortalsGpuCall") : NULL;
    gpu3d_info i;
    if (!call || call(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0) < 0 || i.version != GPU3D_VERSION || !i.on || !i.usable || i.gfx_ver != 9) return NULL;
    if (call(GPU3D_OPEN, 0, 0, 0) < 0) return NULL;
    portals_ws *w = pgl_zalloc(sizeof *w);
    w->call = call;
    pgl_snprintf(w->w.name, sizeof w->w.name, "%s", i.name);
    w->w.vs_threads = (int)i.vs_threads; w->w.ps_threads = (int)i.ps_threads; w->w.urb_kb = (int)i.urb_kb; w->w.gt = (int)i.gt;
    w->w.bo_create = p_create; w->w.bo_wrap = p_wrap; w->w.bo_free = p_free; w->w.submit = p_submit; w->w.wait = p_wait; w->w.destroy = p_destroy;
    return &w->w;
}
#else
gen9_winsys *gen9_system_winsys(void) { return NULL; }
#endif

#ifdef PGL_GEN9_SIM                          /* the Direct3D scene tests: the interpreter of tests/gpu/gen9 instead of a GPU */
gen9_winsys *sim_winsys(void);
void sim_attach(pgl_driver *d);
#endif

pgl_driver *pgl_driver_create(void)
{
    const char *e = getenv("PGL_GPU");
    if (!(e && e[0] == '0')) {
#ifdef PGL_GEN9_SIM
        gen9_winsys *w = sim_winsys();
#else
        gen9_winsys *w = gen9_system_winsys();
#endif
        if (w) {
            pgl_driver *d = gen9_driver_create(w);
#ifdef PGL_GEN9_SIM
            if (d) sim_attach(d);
#endif
            if (d) return d;
            w->destroy(w);
        }
    }
    return sw_driver_create();
}
