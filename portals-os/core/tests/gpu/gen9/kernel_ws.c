/*
 * kernel_ws.c - the whole way: a gen9_winsys that makes the real system calls of the kernel driver (drivers/gpu/intel/
 * intel_gt.c, built for the host) running on the register-level fake of the engine (tests/gpu/intel/fake_gt.c), which
 * hands 3D batches to the interpreter. The interpreter then sees memory only through the page tables the driver wrote.
 */
#include "gen9.h"
#include "sim_ws.h"
#include "../../../win32/gpu3d/gpu3d_abi.h"
#include <stdio.h>
long long fake_gpu3d(int op, u64 a, u64 b, u64 c);
void fake_gen9_boot(const char *edid_dir);
unsigned char *fake_gt_walk(unsigned long long pml4, unsigned long long va, int write);
extern int (*gt_sim)(unsigned long long pml4, unsigned long long batch);
extern int fake_violations; extern char fake_violation_text[];
static gen9_sim S; static unsigned long long tables;
static unsigned char *xl(void *c, unsigned long long a, int w) { (void)c; return fake_gt_walk(tables, a, w); }
static int run(unsigned long long pml4, unsigned long long batch)
{
    tables = pml4; S.translate = xl; S.urb_kb = 384;
    if (gen9_sim_run(&S, batch)) { fprintf(stderr, "sim: %s\n", S.error); return -1; }
    return 0;
}
static int c_create(gen9_winsys *w, u32 size, gen9_bo *bo) { (void)w; gpu3d_bo b; if (fake_gpu3d(GPU3D_BO_CREATE, size, (u64)(uintptr_t)&b, 0) < 0) return 0; bo->handle = b.handle; bo->gpu = b.gpu; bo->size = b.size; bo->cpu = (u8 *)(uintptr_t)b.cpu; return 1; }
static int c_wrap(gen9_winsys *w, void *mem, u32 size, gen9_bo *bo) { (void)w; gpu3d_bo b; if (fake_gpu3d(GPU3D_BO_WRAP, (u64)(uintptr_t)mem, size, (u64)(uintptr_t)&b) < 0) return 0; bo->handle = b.handle; bo->gpu = b.gpu; bo->size = b.size; bo->cpu = mem; return 1; }
static void c_free(gen9_winsys *w, gen9_bo *bo) { (void)w; fake_gpu3d(GPU3D_BO_FREE, bo->handle, 0, 0); memset(bo, 0, sizeof *bo); }
static int c_submit(gen9_winsys *w, u32 batch, u32 bytes, u64 *f) { (void)w; return fake_gpu3d(GPU3D_SUBMIT, batch, bytes, (u64)(uintptr_t)f) >= 0; }
static int c_wait(gen9_winsys *w, u64 f, int ms) { (void)w; long long r = fake_gpu3d(GPU3D_WAIT, f, (u64)ms, 0); return r < 0 ? -1 : r > 0; }
static void c_destroy(gen9_winsys *w) { fake_gpu3d(GPU3D_CLOSE, 0, 0, 0); free(w); }
static void report(void)
{
    printf("GEN9-KERNEL prims=%u pixels=%u violations=%u faults=%u kernel_violations=%d%s%s%.300s\n", (unsigned)S.prims, (unsigned)S.pixels, (unsigned)S.violations, (unsigned)S.faults, fake_violations, S.error[0] ? " first=" : "", S.error, fake_violation_text);
}
gen9_winsys *kernel_winsys(void)
{
    static int once;
    if (!once) { once = 1; fake_gen9_boot(getenv("EDID_DIR")); gt_sim = run; atexit(report); }
    gpu3d_info i;
    if (fake_gpu3d(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0) || !i.usable || fake_gpu3d(GPU3D_OPEN, 0, 0, 0) < 0) { fprintf(stderr, "gpu3d: %s\n", i.why); exit(3); }
    gen9_winsys *w = pgl_zalloc(sizeof *w);
    pgl_snprintf(w->name, sizeof w->name, "%s", i.name);
    w->vs_threads = (int)i.vs_threads; w->ps_threads = (int)i.ps_threads; w->urb_kb = (int)i.urb_kb; w->gt = (int)i.gt;
    w->bo_create = c_create; w->bo_wrap = c_wrap; w->bo_free = c_free; w->submit = c_submit; w->wait = c_wait; w->destroy = c_destroy;
    return w;
}
