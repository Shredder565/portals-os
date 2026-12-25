/*
 * test_gt.c - host tests of the Gen9 render engine driver
 * (drivers/gpu/intel/intel_gt.c) against fake_gt.c: nothing happens while
 * it is off; submission, fences, interrupts and polling; that a process
 * reaches only its own buffers; buffers freed while the GPU uses them; hangs,
 * page faults, reset, giving up and starting again; process exit; shared
 * window surfaces.
 */
#include "fake_gt.h"
#include "intel_gpu.h"
#include "../../../win32/gpu3d/gpu3d_abi.h"
driver_t *intel_host_driver(void); void intel_host_reset(void);
driver_t *intel_gt_host_driver(void); void intel_gt_host_reset(void);

static int fails, checks, scen_fail; static const char *scen;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; scen_fail++; printf("FAIL gt %s: ", scen); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const fake_scenario kbl = { .name = "Kaby Lake", .devid = 0x5916, .pch_devid = 0x9D58, .dver = 9, .edp_trans = 1, .ddi_mode = F_OUT_DP, .panel_on = 1, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111 };
static const fake_scenario kbl_poll = { .name = "Kaby Lake, no MSI", .devid = 0x5916, .pch_devid = 0x9D58, .dver = 9, .edp_trans = 1, .ddi_mode = F_OUT_DP, .panel_on = 1, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111, .no_msi = 1 };
static const fake_scenario icl = { .name = "Ice Lake", .devid = 0x8A52, .pch_devid = 0x3482, .dver = 11, .edp_trans = 1, .ddi_mode = F_OUT_DP, .panel_on = 1, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111 };

static void boot(const char *name, const fake_scenario *s, int on)
{
    scen = name; scen_fail = 0;
    fake_forget_displays(); intel_host_reset(); intel_gt_host_reset();
    fake_setup(s); fake_gt_power_on();
    intel_gt_host_driver()->init();
    intel_host_driver()->init(); intel_host_driver()->probe(fake_gpu_pci());
    fake_log_len = 0; fake_log[0] = 0;
    if (on) fake_shell_command("gpu3d")("on"); else fake_shell_command("gpu3d")("off");
}
static void end(void) { CHECK(!fake_violations, "%d violations: %.300s", fake_violations, fake_violation_text); if (!scen_fail) printf("PASS gt %s\n", scen); }
static int logged(const char *s) { return strstr(fake_log, s) != NULL; }

typedef struct { gpu3d_bo b; u32 *p; } buf;
static long long mk(buf *b, u32 n) { long long r = fake_gpu3d(GPU3D_BO_CREATE, n, (u64)(uintptr_t)&b->b, 0); b->p = (u32 *)(uintptr_t)b->b.cpu; return r; }
/* a batch that stores v at gpu address a */
static u32 store(buf *b, u32 a, u32 v, u32 flags) { u32 *p = b->p; *p++ = 0x10000002u | flags; *p++ = a; *p++ = 0; *p++ = v; *p++ = 10u << 23; *p++ = 0; return 24; }
static long long go(buf *b, u32 bytes, u64 *f) { return fake_gpu3d(GPU3D_SUBMIT, b->b.gpu, bytes, (u64)(uintptr_t)f); }
static long long wait_(u64 f) { return fake_gpu3d(GPU3D_WAIT, f, 5000, 0); }

static void off_by_default(void)
{
    boot("off: the default; nothing touches the engine", &kbl, 0);
    gpu3d_info i; u64 w = gt_writes, r = gt_reads;
    CHECK(fake_gpu3d(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0) == 0 && !i.on && i.usable && i.gfx_ver == 9 && i.gt == 2, "info: on %u usable %u gen %u gt %u", i.on, i.usable, i.gfx_ver, i.gt);
    CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == GPU3D_E_OFF, "open while off");
    buf b; CHECK(mk(&b, 4096) < 0, "buffer while off");
    fake_shell_command("gpu3d")("");
    CHECK(w == 0 && r == 0 && gt_writes == 0 && gt_reads == 0, "%llu register accesses", gt_writes + gt_reads);
    end();
    boot("Ice Lake: refused, not touched", &icl, 1);
    CHECK(fake_gpu3d(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0) == 0 && i.on && !i.usable, "usable %u", i.usable);
    CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == GPU3D_E_OFF && gt_writes == 0, "open");
    end();
}
static void basics(const fake_scenario *s, const char *name, int irqs)
{
    boot(name, s, 1);
    CHECK(logged("ready: execlists"), "log: %.200s", fake_log);
    fake_pid = 100;
    CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == 0, "open");
    buf b, d; u64 f = 0;
    CHECK(mk(&b, 4096) == 0 && mk(&d, 70000) == 0, "buffers");
    CHECK(d.b.size == 73728 && !(d.b.gpu & 4095) && d.b.gpu >= 0x100000, "size %u at %x", d.b.size, d.b.gpu);
    int z = 1; for (u32 i = 0; i < d.b.size / 4; i++) if (d.p[i]) z = 0;
    CHECK(z, "a new buffer is zeroed");
    for (u32 k = 0; k < 600; k++) {                        /* also wraps the ring several times */
        u32 at = (k * 1237 % 18000) * 4;
        store(&b, d.b.gpu + at, 0xC0DE0000u + k, 0);
        if (go(&b, 24, &f) || wait_(f) != 1 || d.p[at / 4] != 0xC0DE0000u + k) { CHECK(0, "request %u: fence %llu, memory %x, wait %lld, log %s", k, f, d.p[at / 4], wait_(f), fake_log); break; }
    }
    CHECK(gt_batches == 600, "%llu batches", gt_batches);
    CHECK(irqs ? fake_irqs_delivered >= 600 : fake_irqs_delivered == 0, "%llu interrupts", fake_irqs_delivered);
    /* the display goes on flipping while the engine works */
    display_t *dp = fake_registered_display(); fake_console_owns_screen = 0;
    for (int k = 0; k < 6; k++) { store(&b, d.b.gpu, (u32)k, 0); go(&b, 24, &f); display_rect_t rc = { 0, 0, 64, 64 }; dp->present(dp, &rc, 1); }
    CHECK(wait_(f) == 1 && d.p[0] == 5, "with page flips");
    CHECK(fake_gpu3d(GPU3D_CLOSE, 0, 0, 0) == 0, "close");
    CHECK(!fake_gt_running() && !(fake_gt_rd(0x0D84) & 1), "after the last close the GPU may sleep");
    fake_shell_command("gpu3d")("");
    end();
}
static void isolation(void)
{
    boot("isolation between processes", &kbl, 1);
    buf ab, ad, bb, bd; u64 f;
    fake_pid = 100; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); mk(&ab, 4096); mk(&ad, 4096);
    fake_pid = 200; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); mk(&bb, 4096); mk(&bd, 4096);
    CHECK(ad.b.gpu == bd.b.gpu, "the same GPU address in both: %x %x", ad.b.gpu, bd.b.gpu);
    ad.p[3] = 0x11111111;
    store(&bb, bd.b.gpu + 12, 0x22222222, 0); CHECK(!go(&bb, 24, &f) && wait_(f) == 1, "b");
    CHECK(ad.p[3] == 0x11111111 && bd.p[3] == 0x22222222, "b writes its own page: a has %x, b %x", ad.p[3], bd.p[3]);
    /* every address b does not own: a scratch page of its own */
    u32 out[] = { 0, 0x1000, bd.b.gpu + 4096, 0x7FFFF000u, 0xFFFFF000u };
    for (int i = 0; i < 5; i++) { store(&bb, out[i], 0xBADBAD00u + (u32)i, 0); CHECK(!go(&bb, 24, &f) && wait_(f) == 1, "stray write %x", out[i]); }
    int hit = 0; for (int i = 0; i < 1024; i++) if ((ad.p[i] & 0xFFFFFF00u) == 0xBADBAD00u || (ab.p[i] & 0xFFFFFF00u) == 0xBADBAD00u) hit = 1;
    CHECK(!hit, "a stray write reached the other process");
    /* privileged commands are no-ops */
    u32 tail0 = fake_gt_reg(0x2080);
    store(&bb, 0x40000000u, 0xEE, 1u << 22); go(&bb, 24, &f); CHECK(wait_(f) == 1 && gt_dropped == 1, "global GTT store");
    bb.p[0] = 0x11000001; bb.p[1] = 0x2080; bb.p[2] = 0; bb.p[3] = 10u << 23; go(&bb, 16, &f);
    CHECK(wait_(f) == 1 && gt_dropped == 2 && fake_gt_reg(0x2080) == tail0, "register write");
    /* requests the kernel refuses */
    CHECK(fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu + 4096, 16, (u64)(uintptr_t)&f) == GPU3D_E_PARAM, "a batch outside every buffer");
    CHECK(fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu + 4, 16, (u64)(uintptr_t)&f) == GPU3D_E_PARAM && fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu, 8192, (u64)(uintptr_t)&f) == GPU3D_E_PARAM, "unaligned, too long");
    CHECK(fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu, ~0ull, (u64)(uintptr_t)&f) == GPU3D_E_PARAM && fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu, 16, 0x10) == GPU3D_E_PARAM, "overflow, bad pointer");
    CHECK(fake_gpu3d(GPU3D_BO_CREATE, 0, (u64)(uintptr_t)&f, 0) < 0 && fake_gpu3d(GPU3D_BO_CREATE, 1ull << 40, (u64)(uintptr_t)&f, 0) < 0 && fake_gpu3d(GPU3D_BO_CREATE, 4096, 0x10, 0) < 0, "sizes, bad pointer");
    CHECK(fake_gpu3d(GPU3D_BO_FREE, 77, 0, 0) == GPU3D_E_PARAM && fake_gpu3d(99, 0, 0, 0) == GPU3D_E_PARAM, "unknown handle, unknown operation");
    fake_pid = 300; CHECK(fake_gpu3d(GPU3D_SUBMIT, bb.b.gpu, 16, (u64)(uintptr_t)&f) == GPU3D_E_OFF, "a process that did not open the GPU");
    fake_process_exit(100); fake_process_exit(200);
    end();
}
static void lifetimes(void)
{
    boot("buffers freed while the GPU uses them, process exit", &kbl, 1);
    fake_pid = 100;
    fake_gpu3d(GPU3D_OPEN, 0, 0, 0); fake_process_exit(100);
    unsigned base = vm_pages_used();
    fake_gpu3d(GPU3D_OPEN, 0, 0, 0);
    buf b, d; u64 f; mk(&b, 4096); mk(&d, 16384);
    gt_opts.batch_us = 100000;
    store(&b, d.b.gpu, 7, 0); go(&b, 24, &f);
    unsigned n = vm_pages_used();
    CHECK(fake_gpu3d(GPU3D_BO_FREE, d.b.handle, 0, 0) == 0 && vm_pages_used() == n && fake_gt_running(), "freed under a running batch: the pages stay");
    CHECK(fake_gpu3d(GPU3D_WAIT, f, 10, 0) == 0, "not finished after 10 ms");
    CHECK(wait_(f) == 1 && vm_pages_used() == n - 4, "and go when it is done (%u -> %u)", n, vm_pages_used());
    buf e; mk(&e, 16384); int z = 1; for (int i = 0; i < 4096; i++) if (e.p[i]) z = 0;
    CHECK(z, "a recycled buffer is zeroed");
    store(&b, e.b.gpu, 7, 0); go(&b, 24, &f);
    fake_process_exit(100);                                 /* in the middle of a batch */
    CHECK(!fake_gt_running() && vm_pages_used() == base, "exit: %u pages, before %u", vm_pages_used(), base);
    /* a window's shared surface */
    fake_gpu3d(GPU3D_OPEN, 0, 0, 0);
    u64 phys, va = fake_share_make(100, 100 * 100 * 4, &phys); buf s;
    CHECK(fake_gpu3d(GPU3D_BO_WRAP, va, 40000, (u64)(uintptr_t)&s.b) == 0, "wrap");
    fake_pid = 200; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); gpu3d_bo t;
    CHECK(fake_gpu3d(GPU3D_BO_WRAP, va, 40000, (u64)(uintptr_t)&t) == GPU3D_E_PARAM, "another process's surface");
    fake_pid = 100;
    CHECK(fake_gpu3d(GPU3D_BO_WRAP, va, 50000, (u64)(uintptr_t)&t) == GPU3D_E_PARAM && fake_gpu3d(GPU3D_BO_WRAP, (u64)(uintptr_t)&t, 16, (u64)(uintptr_t)&t) == GPU3D_E_PARAM, "too long, not a surface");
    mk(&b, 4096); store(&b, s.b.gpu + 400, 0xABCD, 0); go(&b, 24, &f);
    CHECK(fake_gt_running(), "running");
    u32 seen = 0; (void)seen;
    fake_share_free(va);                                    /* waits for the batch, then the GPU has no way to the pages */
    CHECK(!fake_gt_running() && vm_page_free_now(phys), "surface freed after the batch");
    store(&b, s.b.gpu + 400, 0x1234, 0); go(&b, 24, &f); wait_(f);
    CHECK(((u32 *)(uintptr_t)phys)[100] == 0xDDDDDDDDu, "the freed surface was written: %x", ((u32 *)(uintptr_t)phys)[100]);
    fake_process_exit(100); fake_process_exit(200);
    end();
}
static void hangs(void)
{
    boot("hang, reset, giving up, starting again", &kbl, 1);
    buf a, b, d; u64 f; long long r;
    fake_pid = 100; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); mk(&a, 4096);
    fake_pid = 200; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); mk(&b, 4096); mk(&d, 4096);
    fake_pid = 100; a.p[0] = 0x31u << 23 | 1u << 8 | 1; a.p[1] = a.b.gpu; a.p[2] = 0;       /* a batch that jumps to itself */
    u64 rs = gt_resets, t0 = tick_ms();
    CHECK(go(&a, 16, &f) == 0, "submit");
    while (!(r = wait_(f)) && tick_ms() - t0 < 20000) {}
    CHECK(r == GPU3D_E_LOST && gt_resets == rs + 1 && tick_ms() - t0 < 4000, "result %lld, resets %llu, %llu ms", r, gt_resets - rs, tick_ms() - t0);
    CHECK(logged("pid 100 hung the GPU"), "log");
    CHECK(go(&a, 16, &f) == GPU3D_E_LOST && fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == GPU3D_E_LOST, "the guilty process stays out");
    fake_pid = 200; store(&b, d.b.gpu, 42, 0);
    CHECK(!go(&b, 24, &f) && wait_(f) == 1 && d.p[0] == 42, "the other process goes on: %u", d.p[0]);
    CHECK(fake_gpu3d(GPU3D_BO_CREATE, 4096, (u64)(uintptr_t)&a.b, 0) == 0, "and allocates");
    fake_process_exit(100); fake_process_exit(200);
    for (u32 k = 0; k < 3; k++) {                          /* the 4th hang */
        fake_pid = 300 + k; fake_gpu3d(GPU3D_OPEN, 0, 0, 0); mk(&a, 4096); a.p[0] = 0x31u << 23 | 1u << 8 | 1; a.p[1] = a.b.gpu; a.p[2] = 0;
        go(&a, 16, &f); while (!(r = wait_(f))) {}
        CHECK(r == GPU3D_E_LOST, "hang %u: %lld", k + 2, r);
        fake_process_exit(fake_pid);
    }
    gpu3d_info i; fake_gpu3d(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0);
    CHECK(!i.usable && logged("too many hangs"), "off after four hangs: %s", i.why);
    fake_pid = 400; CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == GPU3D_E_OFF, "open");
    fake_shell_command("gpu3d")("on");
    CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == 0, "gpu3d on tries again");
    mk(&a, 4096); mk(&d, 4096); store(&a, d.b.gpu, 9, 0); CHECK(!go(&a, 24, &f) && wait_(f) == 1 && d.p[0] == 9, "works");
    fake_shell_command("gpu3d")("off");
    CHECK(go(&a, 24, &f) == GPU3D_E_LOST, "gpu3d off: running programs go on in software");
    CHECK(fake_gpu3d(GPU3D_CLOSE, 0, 0, 0) == 0, "and close");
    end();
}
static void broken(void)
{
    fake_gt_opts o[3] = { { .no_forcewake = 1 }, { .no_reset = 1 }, { .dead_engine = 1 } };
    static const char *n[3] = { "the GPU does not wake up", "the engine cannot be reset", "the engine runs nothing (self test)" };
    for (int k = 0; k < 3; k++) {
        boot(n[k], &kbl, 0);
        gt_opts = o[k];
        fake_shell_command("gpu3d")("on");
        gpu3d_info i; fake_gpu3d(GPU3D_INFO, (u64)(uintptr_t)&i, 0, 0);
        CHECK(i.on && !i.usable && i.why[0], "usable %u", i.usable);
        CHECK(fake_gpu3d(GPU3D_OPEN, 0, 0, 0) == GPU3D_E_OFF && logged("switched on, but it is not used"), "open");
        end();
    }
}
int main(int argc, char **argv)
{
    if (argc > 1) fake_fixture_dir = argv[1];
    off_by_default();
    basics(&kbl, "600 requests, fences, interrupts, page flips", 1);
    basics(&kbl_poll, "600 requests, polled (no interrupt vector)", 0);
    isolation(); lifetimes(); hangs(); broken();
    printf("== gt: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
