/*
 * fake_gt.c - a register-level model of the Gen9 render engine for the
 * tests of drivers/gpu/intel/intel_gt.c: forcewake, reset, execlist
 * submission (ELSP, context status buffer), the logical ring context image
 * read through the global GTT, the ring's commands, batches through the
 * process's 4-level page tables, the fence write, interrupts, page faults,
 * hangs. Offsets and formats are written down here from the PRM again, not
 * taken from the driver. A batch of 3D commands goes to the interpreter
 * (gt_sim, tests/gpu/gen9/sim.c); MI commands are run here. Rules the
 * documentation gives are checked (violations, fake_hw.c).
 */
#include "fake_gt.h"
void fake_violation(const char *what, u32 v);
void fake_maybe_irq(void);
u8 *fake_gtt_ptr(u64 a);

fake_gt_opts gt_opts;
u64 gt_reads, gt_writes, gt_batches, gt_dropped, gt_resets, gt_scratch_hits, gt_regs_awake_errors;
int gt_last_us;
int (*gt_sim)(u64 pml4, u64 batch);
static u32 R[0x150000 / 4];
static u64 now;
static struct { u64 at_render, at_blt; int render, blt; } fw;
static u32 elsp[4]; static int nelsp;
static u32 csb[6][2]; static int csb_wp = 7, csb_rp;
static struct { int busy, hang; u32 lo, id; u64 end; struct { u32 addr; u64 val; } w[16]; int nw, irq; u32 tail; } run;

int fake_gt_owns(u32 r)
{
    return r == 0x0D84 || r == 0x130044 || r == 0xA278 || r == 0xA188 || (r >= 0x2000 && r < 0x2800) || (r >= 0x4000 && r < 0x5000) || r == 0x941C ||
           (r >= 0xB000 && r < 0xB200) || (r >= 0xC800 && r < 0xC900) || (r >= 0x44300 && r < 0x44310) || (r >= 0x7000 && r < 0x7400) || (r >= 0xE000 && r < 0xE800) || r == 0x145998 || r == 0xA01C;
}
static void awake(u32 r)
{
    int need = (r >= 0x2000 && r < 0x2700) || (r >= 0xB000 && r < 0xB480) || (r >= 0x7000 && r < 0x8000) || (r >= 0xE000 && r < 0xE900) ? 1 : (r >= 0x4000 && r < 0x5200) || r == 0x941C || (r >= 0xC800 && r < 0xD000) ? 2 : 0;
    if ((need == 1 && !(fw.render && now >= fw.at_render)) || (need == 2 && !(fw.blt && now >= fw.at_blt))) { gt_regs_awake_errors++; fake_violation("GPU register used while its power well sleeps:", r); }
}
void fake_gt_power_on(void)
{
    memset(R, 0, sizeof R); memset(&fw, 0, sizeof fw); memset(&run, 0, sizeof run); memset(&gt_opts, 0, sizeof gt_opts);
    nelsp = 0; csb_wp = 7; csb_rp = 0;
    gt_reads = gt_writes = gt_batches = gt_dropped = gt_resets = gt_scratch_hits = gt_regs_awake_errors = 0;
    R[0x20A8 / 4] = R[0x44304 / 4] = ~0u; R[0x209C / 4] = 1u << 9;
    now = fake_now_us();
}
int fake_gt_running(void) { return run.busy; }
u32 fake_gt_reg(u32 r) { return R[r / 4]; }

u8 *fake_gt_walk(u64 pml4, u64 va, int write)
{
    u64 *t = (u64 *)(uintptr_t)pml4;
    if (va >> 48) return NULL;
    for (int l = 3; l >= 0; l--) {
        u64 e = t[(va >> (12 + 9 * l)) & 511];
        if (!(e & 1) || (write && !(e & 2))) return NULL;
        if (e & 0xFFC) { if (e & 0x80 && l) fake_violation("large page in the page tables", (u32)e); }
        t = (u64 *)(uintptr_t)(e & 0xFFFFFFFFF000ull);
    }
    return (u8 *)t + (va & 4095);
}
static u32 g32(u32 a) { u8 *p = fake_gtt_ptr(a); if (!p) { fake_violation("the engine reads an unmapped global GTT address", a); return 0; } return *(u32 *)(void *)p; }
static void set32(u32 a, u32 v) { u8 *p = fake_gtt_ptr(a); if (p) *(u32 *)(void *)p = v; else fake_violation("the engine writes an unmapped global GTT address", a); }

static void irq(u32 bit) { if (!(R[0x20A8 / 4] & bit)) { if (!(R[0x44304 / 4] & bit)) R[0x44308 / 4] |= bit; } }
int fake_gt_irq(void) { return (R[0x44308 / 4] & R[0x4430C / 4]) != 0; }
static void status(u32 st, u32 id) { csb_wp = csb_wp >= 5 ? 0 : csb_wp + 1; csb[csb_wp][0] = st; csb[csb_wp][1] = id; irq(1u << 8); }

/* a user batch of MI commands: memory through the page tables, non-privileged. 0 ok, -1 runs forever, -2 a page fault */
static int mi_batch(u64 pml4, u64 a)
{
    for (int n = 0; n < 100000; n++) {
        u32 d[4];
        for (int i = 0; i < 4; i++) { u8 *p = fake_gt_walk(pml4, a + (u64)i * 4, 0); if (!p) return -2; d[i] = *(u32 *)(void *)p; }
        if (d[0] >> 29 == 3) return gt_sim ? gt_sim(pml4, a) : 0;
        if (d[0] >> 29) { fake_violation("unknown command in a batch", d[0]); return -1; }
        switch (d[0] >> 23 & 63) {
        case 0: a += 4; break;
        case 0x0A: return 0;
        case 0x20:                                            /* MI_STORE_DATA_IMM */
            if (d[0] & 1u << 22) gt_dropped++;               /* to the global GTT: privileged, a no-op here */
            else { u8 *p = fake_gt_walk(pml4, d[1] | (u64)d[2] << 32, 1); if (!p) return -2; *(u32 *)(void *)p = d[3]; }
            a += 16; break;
        case 0x22: gt_dropped++; a += 4 * ((d[0] & 0xFF) + 2ull); break;       /* registers: privileged */
        case 0x31: a = (d[1] & ~3u) | (u64)d[2] << 32; break;
        default: fake_violation("MI command in a batch", d[0]); return -1;
        }
    }
    return -1;
}

static void execute(void)
{
    u32 img = (run.lo & 0xFFFFF000u) + 4096, r[0x60];
    if ((run.lo & 0x1FF) != (1u | 3u << 3 | 1u << 5 | 1u << 8)) fake_violation("context descriptor flags", run.lo & 0xFFF);
    for (int i = 0; i < 0x60; i++) r[i] = g32(img + (u32)i * 4);
    if (r[1] != 0x1100101B || r[0x21] != 0x11001011 || r[0x41] != 0x11000001) fake_violation("context image: load register headers", r[1]);
    if (r[2] != 0x2244 || r[4] != 0x2034 || r[6] != 0x2030 || r[8] != 0x2038 || r[10] != 0x203C || r[0x30] != 0x2274 || r[0x32] != 0x2270 || r[0x42] != 0x20C8) fake_violation("context image: register offsets", r[2]);
    if (!(r[0x0B] & 1)) fake_violation("ring not enabled", r[0x0B]);
    int inhibit = (r[3] >> 16 & 1) && (r[3] & 1), saved = g32(img + 4096) == 0x5AFED;
    if (!inhibit && !saved) fake_violation("the engine restores a context image that was never saved, context", run.id);
    u64 pml4 = r[0x33] | (u64)r[0x31] << 32;
    u32 size = ((r[0x0B] >> 12 & 0x1FF) + 1) * 4096, head = r[5], tail = r[7], start = r[9];
    if (tail & 7) fake_violation("RING_TAIL not 8-byte aligned", tail);
    run.nw = 0; run.irq = 0; run.hang = 0; run.tail = tail;
    int tlb = 0, null_pc = 0, guard = 0;
    while (head != tail && guard++ < 100000) {
        u32 c = g32(start + head), n = 1;
        #define DW(i) g32(start + (head + 4u * (i)) % size)
        if (c == 0x7A000004) {
            u32 f = DW(1); n = 6;
            if ((f & 1u << 20) && !(f & (1u | 2u | 1u << 5 | 1u << 12 | 3u << 14))) fake_violation("PIPE_CONTROL stall alone", f);
            if ((f & 1u << 4) && !null_pc) fake_violation("vertex cache invalidate without an empty PIPE_CONTROL first", f);
            if ((f & 1u << 4) && !(f >> 14 & 3)) fake_violation("vertex cache invalidate without a post-sync write", f);
            null_pc = f == 0;
            if (f & 1u << 18) tlb = 1;
            if ((f >> 14 & 3) == 1) {
                if (!(f & 1u << 24)) fake_violation("fence written to the process's address space", f);
                if (DW(2) & 7) fake_violation("fence address", DW(2));
                run.w[run.nw].addr = DW(2); run.w[run.nw++].val = DW(4) | (u64)DW(5) << 32;
            }
        } else if (c == 0) { }
        else if (c >> 23 == 0x22) { n = (c & 0xFF) + 2; for (u32 i = 1; i + 1 < n; i += 2) { u32 q = DW(i); if (!fake_gt_owns(q)) fake_violation("ring writes register", q); else R[q / 4] = DW(i + 1); } }
        else if (c >> 23 == 0x31) {
            n = 3;
            if (!(c & 1u << 8)) fake_violation("a user batch started from the global GTT, that is privileged", c);
            if (!tlb) fake_violation("a batch without a TLB invalidate", c);
            gt_batches++;
            int k = mi_batch(pml4, DW(1) | (u64)DW(2) << 32);
            if (k == -2) { R[0x4094 / 4] = 1; R[0x4B10 / 4] = 0xBAD; }
            if (k) { run.hang = 1; R[0x2074 / 4] = DW(1); return; }
        } else if (c == 0x01000000) run.irq = 1;
        else { fake_violation("ring command", c); break; }
        head = (head + 4 * n) % size;
    }
}
static void finish(void)
{
    u32 img = (run.lo & 0xFFFFF000u) + 4096;
    for (int i = 0; i < run.nw; i++) { set32(run.w[i].addr, (u32)run.w[i].val); set32(run.w[i].addr + 4, (u32)(run.w[i].val >> 32)); }
    if (run.irq) irq(1);
    set32(img + 5 * 4, run.tail); set32(img + 4096, 0x5AFED);          /* the context is saved */
    run.busy = 0;
    status(1u << 4 | 1u << 3, run.id);
}
void fake_gt_tick(u64 t) { now = t; if (run.busy && !run.hang && now >= run.end && !gt_opts.dead_engine) finish(); }

u32 fake_gt_rd(u32 r)
{
    gt_reads++; awake(r);
    if (r == 0x0D84) return fw.render && now >= fw.at_render && !gt_opts.no_forcewake;
    if (r == 0x130044) return fw.blt && now >= fw.at_blt && !gt_opts.no_forcewake;
    if (r >= 0x2370 && r < 0x23A0) return csb[(r - 0x2370) / 8][(r >> 2) & 1];
    if (r == 0x23A0) return (u32)csb_wp | (u32)csb_rp << 8;
    return R[r / 4];
}
void fake_gt_wr(u32 r, u32 v)
{
    gt_writes++;
    if (r == 0xA278 || r == 0xA188) {
        int on = (v & 1) != 0;
        if (!(v & 1u << 16)) { fake_violation("forcewake write without its mask", v); return; }
        if (!on && run.busy && !run.hang) fake_violation("forcewake released while a request runs", r);
        if (r == 0xA278) { fw.render = on; fw.at_render = now + 20; } else { fw.blt = on; fw.at_blt = now + 20; }
        return;
    }
    awake(r);
    switch (r) {
    case 0x44308: R[r / 4] &= ~v; fake_maybe_irq(); return;
    case 0x44304: case 0x4430C: R[r / 4] = v; fake_maybe_irq(); return;
    case 0x209C: case 0x229C: case 0x20D0:                             /* masked registers */
        R[r / 4] = (R[r / 4] & ~(v >> 16)) | (v & (v >> 16) & 0xFFFF);
        if (r == 0x209C) R[r / 4] = (R[r / 4] & ~(1u << 9)) | (R[r / 4] & 1u << 8 ? 1u << 9 : 0);
        if (r == 0x20D0) R[r / 4] = (R[r / 4] & 1) ? 3 : 0;
        return;
    case 0x941C:
        if (v != 2) fake_violation("GDRST of more than the render engine", v);
        if (!(R[0x20D0 / 4] & 2)) fake_violation("render reset without the engine being ready for it", v);
        if (gt_opts.no_reset) { R[r / 4] = v; return; }
        gt_resets++;
        memset(&run, 0, sizeof run); nelsp = 0; csb_wp = 7; csb_rp = 0;
        R[0x229C / 4] = 0; R[0x209C / 4] = 1u << 9 | 1u << 8; R[0x2080 / 4] = 0; R[r / 4] = 0; R[0x20A8 / 4] = ~0u;
        return;
    case 0x23A0: if (v >> 24 & 7) csb_rp = (int)(v >> 8 & 7); return;
    case 0x2230:
        elsp[nelsp++] = v;
        if (nelsp < 4) return;
        nelsp = 0;
        if (elsp[0] || elsp[1]) fake_violation("second execlist element", elsp[1]);
        if (!(R[0x229C / 4] & 1u << 15)) fake_violation("ELSP written while execlists are off", 0);
        if (R[0x209C / 4] & 1u << 8) fake_violation("ELSP written while the ring is stopped", 0);
        if (!R[0x2080 / 4]) fake_violation("no status page", 0);
        if (run.busy) fake_violation("ELSP written before the previous context was saved", elsp[3]);
        memset(&run, 0, sizeof run);
        run.busy = 1; run.lo = elsp[3]; run.id = elsp[2];
        status(1, run.id);
        if (!gt_opts.dead_engine) execute();
        run.end = now + (u64)(gt_opts.batch_us ? gt_opts.batch_us : 150); gt_last_us = (int)(run.end - now);
        fake_maybe_irq();
        return;
    }
    R[r / 4] = v;
}

/* ---- kernel services with real memory behind them ------------------------------------------------ */
u32 fake_pid = 100;
static ksyscall_fn sys; static kapi_thread_exit_fn exit_fn;
int  ksyscall_register(u32 nr, ksyscall_fn fn) { if (nr != 0x1E40) return -1; sys = fn; return 0; }
int  kapi_on_thread_exit(kapi_thread_exit_fn fn) { exit_fn = fn; return 0; }
void *current_process(void) { return (void *)(uintptr_t)fake_pid; }
u32  current_pid(void) { return fake_pid; }
long long fake_gpu3d(int op, u64 a, u64 b, u64 c) { return (long long)sys((u64)op, a, b, c, 0, 0); }
void fake_process_exit(u32 pid) { u32 old = fake_pid; fake_pid = pid; exit_fn(1, pid, 0); exit_fn(2, pid, 1); fake_pid = old; }
u64  page_alloc_any(size_t n) { return vm_page_alloc(n); }
size_t mm_total_pages(void) { return 1u << 18; }
static struct { u64 va, size; } vas[4096];
u64  uvm_alloc(void *p, u64 a, u64 s, u32 t, u32 pr, u32 m)
{
    (void)p;
    if (a || t != 0x3000 || pr != 4 || m != 0x40000) fake_violation("uvm_alloc arguments", t);
    u64 v = vm_reserve(s);
    for (int i = 0; i < 4096; i++) if (!vas[i].va) { vas[i].va = v; vas[i].size = s; return v; }
    return 0;
}
int uvm_free(void *p, u64 a, u64 s, u32 t)
{
    (void)p; (void)s;
    if (t != 0x80008000u) fake_violation("uvm_free of a view needs UVM_FREE_VIEW", t);
    for (int i = 0; i < 4096; i++) if (vas[i].va == a) { vm_unreserve(a, vas[i].size); vas[i].va = 0; return 0; }
    fake_violation("uvm_free of an unknown address", (u32)a);
    return -1;
}
int uvm_view_set(void *p, u64 v, u64 f, int fl) { (void)p; if (fl != 1) fake_violation("view flags", (u32)fl); return vm_view(v, f); }
static u32 setting; static int have_setting;
int cm_kget(const char *p, const char *v, u32 *t, void *b, u32 *s) { (void)p; (void)v; if (!have_setting) return -1; *t = 4; *(u32 *)b = setting; *s = 4; return 0; }
int cm_kset(const char *p, const char *v, u32 t, const void *d, u32 s) { (void)p; (void)v; (void)t; (void)s; setting = *(const u32 *)d; have_setting = 1; return 0; }
int user_ok(const void *a, size_t n, int w) { (void)n; (void)w; return (u64)(uintptr_t)a > 0x10000; }
int copy_to_user(void *d, const void *s, size_t n) { if (!user_ok(d, n, 1)) return -1; memcpy(d, s, n); return 0; }
static struct { u32 pid; u64 uva, phys, pages; } shares[16];
void intel_gt_forget(u64 phys);
u64 fake_share_make(u32 pid, u32 bytes, u64 *phys)
{
    for (int i = 0; i < 16; i++) if (!shares[i].uva) {
        u64 n = (bytes + 4095ull) / 4096, f = vm_page_alloc(n), v = vm_reserve(n * 4096);
        for (u64 k = 0; k < n; k++) vm_view(v + k * 4096, f + k * 4096);
        shares[i].pid = pid; shares[i].uva = v; shares[i].phys = f; shares[i].pages = n; *phys = f;
        return v;
    }
    return 0;
}
void fake_share_free(u64 uva)                /* the order win32/gui/kernel/share.c has: out of the list, out of the GPU, then the pages */
{
    for (int i = 0; i < 16; i++) if (shares[i].uva == uva) { shares[i].uva = 0; intel_gt_forget(shares[i].phys); vm_page_free(shares[i].phys, shares[i].pages); vm_unreserve(uva, shares[i].pages * 4096); }
}
int share_find(u32 pid, u64 uva, u64 bytes, u64 *phys)
{
    for (int i = 0; i < 16; i++) if (shares[i].uva == uva && uva && shares[i].pid == pid && bytes <= shares[i].pages * 4096) { *phys = shares[i].phys; return 1; }
    return 0;
}

/* a machine with a Kaby Lake GPU, "gpu3d on" (tests/gpu/gen9/kernel_ws.c) */
driver_t *intel_host_driver(void); void intel_host_reset(void); driver_t *intel_gt_host_driver(void); void intel_gt_host_reset(void);
void fake_gen9_boot(const char *edid_dir)
{
    static const fake_scenario kbl = { .name = "Kaby Lake", .devid = 0x5916, .pch_devid = 0x9D58, .dver = 9, .edp_trans = 1, .ddi_mode = F_OUT_DP, .panel_on = 1, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111 };
    if (edid_dir) fake_fixture_dir = edid_dir;
    fake_setup(&kbl); fake_gt_power_on(); intel_host_reset(); intel_gt_host_reset();
    intel_gt_host_driver()->init(); intel_host_driver()->init(); intel_host_driver()->probe(fake_gpu_pci());
    fake_shell_command("gpu3d")("on");
}
