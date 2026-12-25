/*
 * intel_gt.c - Intel integrated graphics, the render engine of Gen9
 * (Skylake, Kaby Lake, Coffee / Whiskey / Amber Lake, Comet Lake): command
 * submission for the 3D backend of the user-mode pipeline
 * (win32/opengl/src/gen9_*.c) through system call GPU3D_SYS
 * (win32/gpu3d/gpu3d_abi.h). Off unless switched on (shell: gpu3d on, or the
 * registry value HKLM\SOFTWARE\Portals\Graphics\Gpu3D = 1): nothing here
 * touches the hardware before that.
 *
 * How work gets to the GPU. Gen9 has no plain ring mode worth relying on:
 * the engine takes "execlists", i.e. a context descriptor written to
 * ELSP. Each process that opens the GPU gets one context: a state image and a
 * ring in the global GTT (kernel only) and its own page tables. A submission
 * writes a few privileged commands to that ring - invalidate the TLBs and
 * caches, start the user's batch, flush, write a sequence number, interrupt -
 * and hands the context to the engine. One context runs at a time and is
 * handed over again only after the engine has saved it (the context status
 * buffer says so): no preemption, no "lite restore".
 *
 * Isolation. A program can write anything into its batches, at any time, also
 * after we would have looked at them, so checking commands proves nothing;
 * two hardware mechanisms do the work instead:
 *   - per-process page tables (PPGTT, 4 levels): every address a batch, a
 *     shader or a fixed function uses goes through them, and they only map the
 *     process's own buffers. All other addresses lead to one scratch page of
 *     that process, so stray accesses neither fault nor reach anybody;
 *   - the batch is started from the ring with the "PPGTT" address space bit,
 *     which makes it non-privileged: commands that reach registers outside the
 *     hardware's small white list, the global GTT, or the display are turned
 *     into no-ops by the command streamer.
 * The kernel only checks that the batch starts inside one of the buffers.
 * Buffers are zeroed when they are made and their pages are given back only
 * after the last batch of the context is finished.
 *
 * When something goes wrong. A batch that has not finished after
 * GT_HANG_MS is a hang: the engine is reset, its process's context is lost
 * (every later call returns GPU3D_E_LOST and the user side goes on in
 * software); others continue. After GT_MAX_HANGS hangs, or when a reset does
 * not bring the engine back, the GPU is left alone until "gpu3d on".
 * A machine with this GPU still refuses standby (no pm_register), as before.
 *
 * Registers and layouts: SKL PRM vol. 2c "Command Reference: Registers",
 * vol. 3 "Memory interface and command stream" (execlists, logical ring
 * context format), vol. 5 "Memory Views" (page tables, MOCS). Nothing here
 * has run on hardware; see drivers/gpu/README.md, "Intel Gen9 3D".
 */
#include "intel_gpu.h"
#include "intel_gt.h"
#include "../../../win32/gpu3d/gpu3d_abi.h"

/* kernel services outside kapi.h (src/core.h) */
struct process;
struct process *current_process(void);
u64  page_alloc_any(size_t pages);
size_t mm_total_pages(void);
u64  uvm_alloc(struct process *p, u64 addr, u64 size, u32 type, u32 prot, u32 memtype);
int  uvm_free(struct process *p, u64 addr, u64 size, u32 type);
int  uvm_view_set(struct process *p, u64 va, u64 frame, int flags);
int  cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int  cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
int  share_find(u32 pid, u64 uva, u64 bytes, u64 *phys);       /* win32/gui/kernel/share.c: a surface shared with this process */
#define REG_PATH "MACHINE\\SOFTWARE\\Portals\\Graphics"

typedef struct bo {
    struct bo *next;
    u32 handle, gpu, pages;          /* gpu: address >> 0 (below 4 GB) */
    u64 *phys;                       /* one entry per page; NULL: `ext`, contiguous, not ours */
    u64 ext, uva, seq;               /* seq: freed; the memory goes when this submission is done */
} bo_t;
typedef struct gctx {
    struct gctx *next;
    u32 pid, id; int opens, lost, fresh;
    u64 img_phys, ring_phys; u32 img_gtt, ring_gtt, tail;
    u64 pml4, pd[4], *pt[4];         /* the first 4 GB: 4 page directories, tables on demand (pt[i][j]: physical, 0 = scratch) */
    u64 scratch, scratch_pt, scratch_pd, scratch_pdp, pdp;
    bo_t *bos, *dying; u32 next_va, next_handle;
    u64 seq, pages, submits;
} gctx_t;

static struct gt {
    igpu *g;
    int on, asked;                   /* switched on; the registry was read */
    int up;                          /* 0 not started, 1 running, -1 does not work */
    char why[80];
    u64 status_phys, ring_scratch;   /* the status page (GGTT): sequence numbers */
    volatile u32 *status;
    u32 ggtt, ggtt_next, ggtt_end, status_gtt;
    gctx_t *ctx, *running; u32 next_id;
    gctx_t kctx;                     /* the kernel's own context: the self test */
    u64 seq, done; u64 deadline, started;
    int csb;                         /* status buffer entries read */
    int fw;                          /* forcewake held */
    kevent_t irq_ev, lock_ev; spinlock_t lk; int locked;
    u64 submits, hangs, resets, irqs, polls, faults, busy_us;
    int hangs_now;
} T;

static const struct { u16 id; u8 gt; } gts[] = {
    { 0x1902, 1 }, { 0x1906, 1 }, { 0x190A, 1 }, { 0x190B, 1 }, { 0x190E, 1 }, { 0x1923, 3 }, { 0x1926, 3 }, { 0x1927, 3 }, { 0x192A, 4 }, { 0x192B, 3 }, { 0x192D, 3 }, { 0x1932, 4 }, { 0x193A, 4 }, { 0x193B, 4 }, { 0x193D, 4 },
    { 0x5902, 1 }, { 0x5906, 1 }, { 0x5908, 1 }, { 0x590A, 1 }, { 0x590B, 1 }, { 0x590E, 1 }, { 0x5913, 1 }, { 0x5915, 1 }, { 0x5923, 3 }, { 0x5926, 3 }, { 0x5927, 3 }, { 0x593B, 4 },
    { 0x3E90, 1 }, { 0x3E93, 1 }, { 0x3E99, 1 }, { 0x3E9C, 1 }, { 0x3EA1, 1 }, { 0x3EA4, 1 }, { 0x3EA5, 3 }, { 0x3EA6, 3 }, { 0x3EA7, 3 }, { 0x3EA8, 3 },
    { 0x9B21, 1 }, { 0x9BA0, 1 }, { 0x9BA2, 1 }, { 0x9BA4, 1 }, { 0x9BA5, 1 }, { 0x9BA8, 1 }, { 0x9BAA, 1 }, { 0x9BAB, 1 }, { 0x9BAC, 1 },
};
static int gt_level(u16 id) { for (unsigned i = 0; i < sizeof gts / sizeof gts[0]; i++) if (gts[i].id == id) return gts[i].gt; return 2; }

/* kevent_wait returns at once in a thread that is being terminated: let the others run then */
static void nap(kevent_t *e, u64 ms) { if (kevent_wait(e, ms) < 0) kthread_yield(); }

/* ---- a sleeping lock around everything ---------------------------------------------------- */
static void gt_lock(void)
{
    for (;;) {
        u64 f = spin_lock_irqsave(&T.lk);
        int mine = !T.locked;
        if (mine) T.locked = 1;
        spin_unlock_irqrestore(&T.lk, f);
        if (mine) return;
        nap(&T.lock_ev, 10);
    }
}
static void gt_unlock(void) { u64 f = spin_lock_irqsave(&T.lk); T.locked = 0; spin_unlock_irqrestore(&T.lk, f); kevent_set(&T.lock_ev); }

static u32  rd(u32 r) { return ig_rd(T.g, r); }
static void wr(u32 r, u32 v) { ig_wr(T.g, r, v); }
static void set_bits(u32 r, u32 bits) { wr(r, bits << 16 | bits); }     /* "masked" registers: the upper half says which bits are meant */
static void clr_bits(u32 r, u32 bits) { wr(r, bits << 16); }
static int wait_reg(u32 r, u32 mask, u32 want, u32 us)
{
    for (u32 t = 0; ; t += 10) { if ((rd(r) & mask) == want) return 1; if (t >= us) return 0; udelay(10); }
}
static void flush_cpu(const void *p, u64 n)
{
#ifndef INTEL_HOST_TEST
    for (u64 i = 0; i < n; i += 64) __asm__ volatile("clflush (%0)" : : "r"((const u8 *)p + i) : "memory");
#else
    (void)p; (void)n;
#endif
    mb();
}

/* ---- power: the render and the blitter ("GT") well must be awake for register access --------- */
static int forcewake(int on)
{
    if (T.fw == on) return 1;
    static const struct { u32 req, ack; } w[2] = { { FW_RENDER, FW_RENDER_ACK }, { FW_BLITTER, FW_BLITTER_ACK } };
    for (int i = 0; i < 2; i++) {
        wr(w[i].req, on ? 1u << 16 | 1 : 1u << 16);
        if (on && !wait_reg(w[i].ack, 1, 1, 50000)) { for (int k = i; k >= 0; k--) wr(w[k].req, 1u << 16); return 0; }
    }
    T.fw = on;
    return 1;
}

/* ---- the global GTT: ours is a small range nobody else uses ---------------------------------- */
#define GT_GGTT_PAGES 2048u
static int ggtt_range(void)
{
    igpu *g = T.g;
    u64 fb = (u64)g->stride * g->h;
    for (u32 at = 0x40000000u >> 12; at + GT_GGTT_PAGES < g->gtt_entries && at + GT_GGTT_PAGES < 0xF0000000u >> 12; at += 0x2000000u >> 12) {
        u32 lo = at << 12, hi = (at + GT_GGTT_PAGES) << 12; int ok = 1;
        if (lo < g->gop_surf + fb && g->gop_surf < hi) ok = 0;
        for (int i = 0; i < IG_NBUF && !g->stage2_off; i++) if (lo < g->buf_gtt[i] + fb + 0x100000 && g->buf_gtt[i] < hi) ok = 0;
        for (int i = 0; i < 2 && !g->stage2_off; i++) if (lo < g->cur_gtt[i] + 0x100000 && g->cur_gtt[i] < hi) ok = 0;
        for (u32 k = 0; k < GT_GGTT_PAGES && ok; k += 16) { u64 e = ig_gtt_rd(g, at + k); if ((e & 1) && (e & GTT_PTE_ADDR) >= g->gop_page && (e & GTT_PTE_ADDR) < g->gop_page + fb) ok = 0; }
        if (ok) { T.ggtt = T.ggtt_next = at; T.ggtt_end = at + GT_GGTT_PAGES; return 1; }
    }
    return 0;
}
static u32 ggtt_map(u64 phys, u32 pages)                   /* returns the GGTT address, 0: full */
{
    if (T.ggtt_next + pages + 1 > T.ggtt_end) return 0;
    u32 at = T.ggtt_next;
    for (u32 i = 0; i < pages; i++) ig_gtt_wr(T.g, at + i, (phys + (u64)i * PAGE_SIZE) | GTT_PTE_PRESENT);
    ig_gtt_wr(T.g, at + pages, T.ring_scratch | GTT_PTE_PRESENT);
    (void)ig_gtt_rd(T.g, at + pages);
    wr(GFX_FLSH_CNTL, 1); (void)rd(GFX_FLSH_CNTL);
    T.ggtt_next += pages + 1;
    return at << 12;
}

/* ---- per-process page tables ----------------------------------------------------------------- */
static u64 *P(u64 phys) { return phys_to_virt(phys); }
static u64 table(u64 fill)                                   /* a page of 512 equal entries */
{
    u64 t = page_alloc(1);
    if (!t) return 0;
    for (int i = 0; i < 512; i++) P(t)[i] = fill;
    flush_cpu(P(t), PAGE_SIZE);
    return t;
}
static void ppgtt_free(gctx_t *c)
{
    for (int i = 0; i < 4; i++) {
        if (c->pt[i]) { for (int j = 0; j < 512; j++) if (c->pt[i][j]) page_free(c->pt[i][j], 1); kfree(c->pt[i]); c->pt[i] = NULL; }
        if (c->pd[i]) page_free(c->pd[i], 1);
        c->pd[i] = 0;
    }
    u64 *one[] = { &c->pml4, &c->pdp, &c->scratch, &c->scratch_pt, &c->scratch_pd, &c->scratch_pdp };
    for (int i = 0; i < 6; i++) { if (*one[i]) page_free(*one[i], 1); *one[i] = 0; }
}
static int ppgtt_make(gctx_t *c)
{
    if (!(c->scratch = page_alloc(1)) || !(c->scratch_pt = table(c->scratch | PPGTT_RW)) || !(c->scratch_pd = table(c->scratch_pt | PPGTT_RW)) || !(c->scratch_pdp = table(c->scratch_pd | PPGTT_RW)) ||
        !(c->pdp = table(c->scratch_pd | PPGTT_RW)) || !(c->pml4 = table(c->scratch_pdp | PPGTT_RW))) return 0;
    for (int i = 0; i < 4; i++) {
        c->pt[i] = kzalloc(512 * sizeof(u64));
        if (!c->pt[i] || !(c->pd[i] = table(c->scratch_pt | PPGTT_RW))) return 0;
        P(c->pdp)[i] = c->pd[i] | PPGTT_RW;
    }
    P(c->pml4)[0] = c->pdp | PPGTT_RW;
    flush_cpu(P(c->pdp), PAGE_SIZE); flush_cpu(P(c->pml4), 64);
    return 1;
}
/* phys 0: back to the scratch page */
static int ppgtt_set(gctx_t *c, u32 va, u64 phys)
{
    u32 i = va >> 30, j = (va >> 21) & 511, k = (va >> 12) & 511;
    if (!c->pt[i][j]) {
        if (!phys) return 1;
        u64 t = table(c->scratch | PPGTT_RW);
        if (!t) return 0;
        c->pt[i][j] = t;
        P(c->pd[i])[j] = t | PPGTT_RW; flush_cpu(&P(c->pd[i])[j], 8);
    }
    P(c->pt[i][j])[k] = (phys ? phys : c->scratch) | PPGTT_RW;
    flush_cpu(&P(c->pt[i][j])[k], 8);
    return 1;
}

/* ---- the logical context: state image and ring ------------------------------------------------ */
#define IMG_PAGES 24                                         /* page 0: the context's status page, page 1: ring state, then the engine's (Gen9 render: 22 pages in all) */
#define RING_PAGES 4
static void image_init(gctx_t *c)
{
    u32 *r = (u32 *)(void *)((u8 *)phys_to_virt(c->img_phys) + PAGE_SIZE);
    memset(r, 0, PAGE_SIZE);
    /* three MI_LOAD_REGISTER_IMM blocks at fixed places */
    static const u32 regs1[14] = { RING_CTX_CONTROL, RING_HEAD, RING_TAIL, RING_START, RING_CTL, 0x2168, 0x2140, 0x2110, 0x211C, 0x2114, 0x2118, 0x21C0, 0x21C4, 0x21C8 };
    static const u32 regs2[9] = { 0x23A8, 0x228C, 0x2288, 0x2284, 0x2280, 0x227C, 0x2278, 0x2274, 0x2270 };
    r[1] = MI_LRI(14) | MI_LRI_FORCE_POSTED;
    for (int i = 0; i < 14; i++) r[2 + 2 * i] = regs1[i];
    r[0x21] = MI_LRI(9) | MI_LRI_FORCE_POSTED;
    for (int i = 0; i < 9; i++) r[0x22 + 2 * i] = regs2[i];
    r[0x41] = MI_LRI(1); r[0x42] = 0x20C8; r[0x43] = 0;            /* R_PWR_CLK_STATE */
    r[0x44] = MI_BATCH_BUFFER_END;
    /* the first run restores nothing: the rest of the image has never been written */
    r[CTX_CONTROL] = CTX_INHIBIT_SYNC << 16 | CTX_INHIBIT_SYNC | CTX_RESTORE_INHIBIT << 16 | CTX_RESTORE_INHIBIT;
    r[CTX_RING_START] = c->ring_gtt; r[CTX_RING_CTL] = (RING_PAGES - 1) << 12 | 1;
    r[CTX_BB_STATE] = 1u << 5;                                /* batch buffers from the PPGTT */
    r[CTX_PML4_HI] = (u32)(c->pml4 >> 32); r[CTX_PML4_LO] = (u32)c->pml4;
    c->tail = 0; c->fresh = 1;
    flush_cpu(r, PAGE_SIZE);
}
static int ctx_make(gctx_t *c)
{
    if (!ppgtt_make(c)) return 0;
    if (!c->img_gtt) {                                         /* (contexts are recycled with their GGTT range: ctx_get) */
        if (!(c->img_phys = page_alloc(IMG_PAGES)) || !(c->ring_phys = page_alloc(RING_PAGES))) return 0;
        flush_cpu(phys_to_virt(c->img_phys), IMG_PAGES * PAGE_SIZE); flush_cpu(phys_to_virt(c->ring_phys), RING_PAGES * PAGE_SIZE);
        if (!(c->img_gtt = ggtt_map(c->img_phys, IMG_PAGES)) || !(c->ring_gtt = ggtt_map(c->ring_phys, RING_PAGES))) return 0;
    } else memset(phys_to_virt(c->img_phys), 0, IMG_PAGES * PAGE_SIZE);
    c->id = ++T.next_id & 0xFFFFF;
    if (!c->id) c->id = ++T.next_id;
    c->next_va = 0x100000; c->next_handle = 1; c->lost = 0;
    image_init(c);
    return 1;
}

/* ---- the engine ------------------------------------------------------------------------------- */
static const u32 mocs[3][2] = {                                /* control, L3: 0 uncached; 1 as the page table says; 2 write-back */
    { 0x00000009, 0x0010 }, { 0x00000038, 0x0030 }, { 0x0000003B, 0x0030 } };
static void engine_init(void)
{
    /* page attribute table, 8 bits an entry: 1:0 memory type (0 uncached, 1 write-combining, 2 write-through, 3 write-back), 3:2 cache
     * (1 last-level, 2 with eDRAM), 5:4 age. Entry 0, what our page tables use: write-back in the last-level cache */
    wr(GEN8_PAT_LO, 0x000A0907); wr(GEN8_PAT_HI, 0x3B2B1B0B);
    for (u32 i = 0; i < 62; i++) wr(GEN9_MOCS(i), mocs[i < 3 ? i : 0][0]);
    for (u32 i = 0; i < 31; i++) wr(GEN9_L3_MOCS(i), mocs[i * 2 < 3 ? i * 2 : 0][1] | mocs[i * 2 + 1 < 3 ? i * 2 + 1 : 0][1] << 16);
    /* interrupts of this engine: the user interrupt after a fence, and context switches */
    wr(RING_HWSTAM, ~0u);
    wr(RING_HWS_PGA, T.status_gtt); (void)rd(RING_HWS_PGA);
    clr_bits(RING_MI_MODE, MI_MODE_STOP);
    set_bits(RING_MODE, RING_MODE_EXECLISTS);
    /* workarounds outside the context (Intel's list for Gen9 GT2/GT3/GT4, all steppings that were sold) */
    wr(GEN9_GAMT_ECO, rd(GEN9_GAMT_ECO) | 1u << 18);           /* in-place decompression hang */
    wr(GAM_ECOCHK, rd(GAM_ECOCHK) | 1u << 8 | 1u << 25);       /* TLB "kill" logic; HDC invalidation */
    wr(L3SQCREG4, rd(L3SQCREG4) | 1u << 21);                   /* flush coherent L3 lines */
    wr(GEN8_FAULT, 0);
    int v = T.g->irq_ok;                                        /* display interrupts work: ours come the same way */
    wr(GT_IMR(0), ~0u); wr(GT_IIR(0), ~0u); wr(GT_IIR(0), ~0u);
    wr(GT_IER(0), v ? GT_IRQ_USER | GT_IRQ_CSB : 0); wr(GT_IMR(0), v ? ~(GT_IRQ_USER | GT_IRQ_CSB) : ~0u);
    wr(RING_IMR, ~(GT_IRQ_USER | GT_IRQ_CSB));
    T.csb = (int)(rd(RING_CSB_PTR) & 7);                        /* start reading the status buffer where the engine writes next; 7 after a reset: at entry 0 */
    if (T.csb > 5) T.csb = 5;
}
static int engine_reset(void)
{
    T.resets++;
    set_bits(RING_MI_MODE, MI_MODE_STOP);
    wait_reg(RING_MI_MODE, MI_MODE_IDLE, MI_MODE_IDLE, 1000);
    set_bits(RING_RESET_CTL, 1);                                /* ask, wait until it is ready, reset the render domain */
    int ready = wait_reg(RING_RESET_CTL, 2, 2, 1000);
    wr(GEN6_GDRST, GRDOM_RENDER);
    int ok = wait_reg(GEN6_GDRST, GRDOM_RENDER, 0, 5000);
    clr_bits(RING_RESET_CTL, 1);
    if (!ready || !ok) klog("gpu", "Gen9 3D: engine reset: %s%s\n", ready ? "" : "not ready; ", ok ? "done" : "GDRST does not clear");
    return ok;
}

/* what the engine reported since last time: idle again? */
static int csb_idle(void)
{
    u32 wp = rd(RING_CSB_PTR) & 7; int idle = 0;
    if (wp > 5) return 0;                                       /* nothing written since the reset */
    while (T.csb != (int)wp) {
        T.csb = (T.csb + 1) % 6;
        u32 st = rd(RING_CSB_LO((u32)T.csb));
        if (st & (CSB_ACTIVE_IDLE | CSB_COMPLETE)) idle = 1;
    }
    wr(RING_CSB_PTR, 7u << 24 | (u32)T.csb << 8);               /* the read pointer, masked write */
    return idle;
}
static u32 *emit(u32 *p, u32 a) { *p = a; return p + 1; }
static u32 *pipe_control(u32 *p, u32 flags, u32 addr, u32 val)
{
    p = emit(p, 0x7A000004); p = emit(p, flags); p = emit(p, addr); p = emit(p, 0); p = emit(p, val); return emit(p, 0);
}
/* per-context workarounds and the L3 partition; registers saved with the context, so once */
static u32 *ctx_setup(u32 *p)
{
    static const u32 w[][2] = {
        { 0x7034, 0x60000060 },                                 /* L3: 48 ways URB, 48 ways for everything else */
        { 0x7014, 1u << 29 | 1u << 13 | 1u << 24 | 1u << 8 },   /* COMMON_SLICE_CHICKEN2: compressed hash selection; push constant bug (KBL) */
        { 0xE194, 0x01140114 },                                 /* HALF_SLICE_CHICKEN7 */
        { 0xE4F0, 0x80008000 },                                 /* ROW_CHICKEN: flow control */
        { 0x7004, 0x00420042 },                                 /* CACHE_MODE_1: 4x4 STC optimisation, partial resolve */
        { 0xE188, 0x00080000 },                                 /* HALF_SLICE_CHICKEN5 */
        { 0x7300, 0x80308030 },                                 /* HDC_CHICKEN0: non-coherent accesses */
        { 0xE184, 0x00020002 },                                 /* HALF_SLICE_CHICKEN3: sampler power bypass */
        { 0xE180, 0x20002000 },                                 /* HALF_SLICE_CHICKEN2: ST unit power optimisation */
        { 0x2580, 0x00070004 },                                 /* CS_CHICKEN1: preemption at command level only */
    };
    int n = sizeof w / sizeof w[0];
    p = emit(p, MI_LRI(n));
    for (int i = 0; i < n; i++) { p = emit(p, w[i][0]); p = emit(p, w[i][1]); }
    return emit(p, MI_NOOP);
}
#define FENCE_SLOT 0x40                                        /* dword of the status page the sequence number goes to */

/* give a context with one batch (0: none) to the idle engine */
static void submit(gctx_t *c, u32 batch, u64 seq)
{
    u32 size = RING_PAGES * (u32)PAGE_SIZE, *ring = phys_to_virt(c->ring_phys), *r = (u32 *)(void *)((u8 *)phys_to_virt(c->img_phys) + PAGE_SIZE);
    if (c->tail + 512 > size) {                                 /* no wrapping inside a request: pad to the end */
        for (u32 i = c->tail / 4; i < size / 4; i++) ring[i] = MI_NOOP;
        flush_cpu((u8 *)ring + c->tail, size - c->tail);
        c->tail = 0;
    }
    u32 *p = ring + c->tail / 4, *p0 = p;
    p = pipe_control(p, 0, 0, 0);
    p = pipe_control(p, PC_CS_STALL | PC_TLB_INV | PC_INSTR_INV | PC_TEX_INV | PC_VF_INV | PC_CONST_INV | PC_STATE_INV | PC_QW_WRITE | PC_GGTT, T.status_gtt + FENCE_SLOT * 4 + 16, 0);
    if (c->fresh) p = ctx_setup(p);
    if (batch) { p = emit(p, MI_BATCH_BUFFER_START | MI_BB_PPGTT); p = emit(p, batch); p = emit(p, 0); p = emit(p, MI_NOOP); }
    p = pipe_control(p, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH | PC_DC_FLUSH | PC_FLUSH_ENABLE | PC_QW_WRITE | PC_GGTT, T.status_gtt + FENCE_SLOT * 4, (u32)seq);
    p = emit(p, MI_USER_INTERRUPT); p = emit(p, MI_NOOP);
    if ((p - p0) & 1) p = emit(p, MI_NOOP);
    flush_cpu(p0, (u64)(p - p0) * 4);
    c->tail = (u32)(p - ring) * 4;
    if (c->tail >= size) c->tail = 0;
    r[CTX_RING_TAIL] = c->tail;
    if (!c->fresh) r[CTX_CONTROL] = CTX_INHIBIT_SYNC << 16 | CTX_INHIBIT_SYNC | CTX_RESTORE_INHIBIT << 16;        /* the image is complete now: restore it */
    c->fresh = 0;
    flush_cpu(r, 256);
    c->seq = seq; c->submits++;
    T.running = c; T.submits++;
    T.started = tick_ms(); T.deadline = T.started + GT_HANG_MS;
    kevent_reset(&T.irq_ev);
    /* the descriptor: valid, a 4-level PPGTT, coherent with the last-level cache, privileged ring; two slots, high half first */
    u32 lo = (c->img_gtt & ~0xFFFu) | 1u | 3u << 3 | 1u << 5 | 1u << 8;
    wr(RING_ELSP, 0); wr(RING_ELSP, 0); wr(RING_ELSP, c->id); wr(RING_ELSP, lo);
    (void)rd(RING_EXECLIST_LO);
}

static void hang_report(gctx_t *c)
{
    u32 fault = rd(GEN8_FAULT);
    u64 acthd = rd(RING_ACTHD) | (u64)rd(RING_ACTHD_UDW) << 32;
    klog("gpu", "Gen9 3D: pid %u hung the GPU: request %llu (last finished %u), ACTHD %llx, IPEHR %08x, IPEIR %08x, INSTDONE %08x %08x %08x, RING_HEAD %x TAIL %x, EIR %x\n",
         c->pid, T.seq, T.status[FENCE_SLOT], acthd, rd(RING_IPEHR), rd(RING_IPEIR), rd(RING_INSTDONE), rd(0x7100), rd(0xE160), rd(RING_HEAD), rd(RING_TAIL), rd(RING_EIR));
    if (fault & 1) {
        T.faults++;
        u32 d0 = rd(GEN8_FAULT_DATA0), d1 = rd(GEN8_FAULT_DATA1);
        klog("gpu", "Gen9 3D: page fault %08x at %llx (%s)\n", fault, (u64)d0 << 12 | (u64)(d1 & 15) << 44, (d1 >> 4 & 1) ? "global GTT" : "the process's page tables");
        wr(GEN8_FAULT, 0);
    }
}
static void give_up(const char *why)
{
    T.up = -1;
    fmt_snprintf(T.why, sizeof T.why, "%s", why);
    for (gctx_t *c = T.ctx; c; c = c->next) c->lost = 1;
    T.running = NULL; T.done = T.seq;
    wr(GT_IMR(0), ~0u); wr(GT_IER(0), 0);
    engine_reset();                                             /* whatever ran must not touch memory any more */
    clr_bits(RING_MODE, RING_MODE_EXECLISTS);
    forcewake(0);
    klog("gpu", "Gen9 3D: off: %s; programs draw in software\n", why);
}

static void bos_reap(gctx_t *c);
/* look at the engine: finished, still busy, or hung? Returns 1 when it is idle */
static int poll(void)
{
    if (T.up != 1) return 1;
    gctx_t *c = T.running;
    if (!c) return 1;
    T.polls++;
    int fin = T.status[FENCE_SLOT] == (u32)T.seq;
    if (fin && csb_idle()) {
        T.done = T.seq; T.busy_us += (tick_ms() - T.started) * 1000; T.running = NULL;
        bos_reap(c);
        return 1;
    }
    if (tick_ms() < T.deadline) return 0;
    T.hangs++; T.hangs_now++;
    hang_report(c);
    c->lost = 1; T.running = NULL;
    int ok = engine_reset();
    T.done = T.seq;                                            /* nothing runs any more */
    bos_reap(c);
    if (!ok) { give_up("the engine does not come out of reset"); return 1; }
    if (T.hangs_now >= GT_MAX_HANGS) { give_up("too many hangs"); return 1; }
    T.status[FENCE_SLOT] = (u32)T.seq;
    engine_init();
    klog("gpu", "Gen9 3D: the render engine was reset; pid %u draws in software from now on\n", c->pid);
    return 1;
}
static void wait_idle(void) { while (!poll()) nap(&T.irq_ev, 2); }

/* intel_irq (intel_display.c), interrupts off: the GT part of a display 9 interrupt */
int intel_gt_irq(igpu *g, u32 master)
{
    if (!(master & 1) || T.g != g) return 0;
    u32 iir = ig_rd(g, GT_IIR(0));
    if (!iir) return 0;
    ig_wr(g, GT_IIR(0), iir);
    T.irqs++;
    kevent_set(&T.irq_ev);
    return 1;
}

/* ---- start ------------------------------------------------------------------------------------ */
static int start(void)
{
    if (T.up) return T.up > 0;
    igpu *g = T.g = intel_first();
    const char *why = NULL;
    if (!g) why = "no Intel GPU is driven (see the boot log)";
    else if (g->plat->gfx_ver != 9 || g->dver != 9) why = "only Gen9 graphics (Skylake to Comet Lake) are supported";
    if (why) { fmt_snprintf(T.why, sizeof T.why, "%s", why); T.g = NULL; return 0; }      /* no hardware access; ask again next time */
    if (!forcewake(1)) { T.up = -1; fmt_snprintf(T.why, sizeof T.why, "the GPU does not wake up (forcewake)"); goto bad; }
    if (rd(RING_CTL) == ~0u) { fmt_snprintf(T.why, sizeof T.why, "registers read as ones"); goto bad; }
    if (!T.status_phys) {
        T.status_phys = page_alloc(1); T.ring_scratch = page_alloc(1);
        if (!T.status_phys || !T.ring_scratch) { fmt_snprintf(T.why, sizeof T.why, "out of memory"); goto bad; }
        T.status = phys_to_virt(T.status_phys);
        if (!ggtt_range() || !(T.status_gtt = ggtt_map(T.status_phys, 1))) { fmt_snprintf(T.why, sizeof T.why, "no free global GTT range"); goto bad; }
    }
    if (!engine_reset()) { fmt_snprintf(T.why, sizeof T.why, "the render engine cannot be reset"); goto bad; }
    engine_init();
    T.up = 1; T.hangs_now = 0; T.running = NULL;
    /* self test: a request without a batch must finish */
    if (!T.kctx.pml4 && !ctx_make(&T.kctx)) { fmt_snprintf(T.why, sizeof T.why, "out of memory"); goto bad; }
    image_init(&T.kctx); T.kctx.lost = 0;
    submit(&T.kctx, 0, ++T.seq);
    wait_idle();
    if (T.up == 1 && T.kctx.lost) { fmt_snprintf(T.why, sizeof T.why, "the render engine does not run commands"); goto bad; }
    if (T.up != 1) return 0;
    T.hangs_now = 0;
    klog("gpu", "Gen9 3D: %s GT%d ready: execlists, per-process page tables, %s (experimental: never run on real hardware by its authors)\n", g->plat->name, gt_level(g->pci->device_id), T.irqs ? "interrupts" : "polled");
    return 1;
bad:
    T.up = -1;
    if (T.fw) { wr(GT_IMR(0), ~0u); clr_bits(RING_MODE, RING_MODE_EXECLISTS); forcewake(0); }
    klog("gpu", "Gen9 3D: not used: %s; programs draw in software\n", T.why);
    return 0;
}
static void read_setting(void)
{
    if (T.asked) return;
    T.asked = 1;
    u32 v = 0, sz = 4, t = 0;
    if (!cm_kget(REG_PATH, "Gpu3D", &t, &v, &sz) && t == 4 && v == 1) T.on = 1;
}

/* ---- buffers ---------------------------------------------------------------------------------- */
static void bo_release(gctx_t *c, bo_t *b)
{
    for (u32 i = 0; i < b->pages; i++) ppgtt_set(c, b->gpu + i * (u32)PAGE_SIZE, 0);
    if (b->phys) { for (u32 i = 0; i < b->pages; i++) if (b->phys[i]) page_free(b->phys[i], 1); c->pages -= b->pages; kfree(b->phys); }
    kfree(b);
}
static void bos_reap(gctx_t *c)
{
    for (bo_t **pp = &c->dying; *pp; ) { bo_t *b = *pp; if (b->seq > T.done) { pp = &b->next; continue; } *pp = b->next; bo_release(c, b); }
}
static int va_free(gctx_t *c, u32 a, u32 bytes, u32 *next)
{
    for (int l = 0; l < 2; l++) for (bo_t *b = l ? c->dying : c->bos; b; b = b->next) if (a < b->gpu + b->pages * PAGE_SIZE + PAGE_SIZE && b->gpu < (u64)a + bytes + PAGE_SIZE) { *next = b->gpu + (b->pages + 1) * (u32)PAGE_SIZE; return 0; }
    return 1;
}
static u32 va_alloc(gctx_t *c, u32 bytes)                    /* next fit in 1 MB .. 3.75 GB, a scratch page between buffers */
{
    u32 a = c->next_va, nx;
    for (int wrap = 0; wrap < 2; wrap++) {
        while ((u64)a + bytes + PAGE_SIZE <= 0xF0000000u) {
            if (va_free(c, a, bytes, &nx)) { c->next_va = a + bytes + (u32)PAGE_SIZE; return a; }
            if (nx <= a) return 0;
            a = nx;
        }
        a = 0x100000;
    }
    return 0;
}
#define MEM_MAPPED_ 0x40000u
#define FREE_VIEW_ 0x80000000u
static long long bo_make(gctx_t *c, u64 bytes, u64 wrap, gpu3d_bo *out)
{
    if (!bytes || bytes > 512u << 20) return GPU3D_E_PARAM;
    u32 pages = (u32)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!wrap && c->pages + pages > mm_total_pages() / 2) return GPU3D_E_NOMEM;
    bo_t *b = kzalloc(sizeof *b);
    if (!b) return GPU3D_E_NOMEM;
    long long err = GPU3D_E_NOMEM;
    if (wrap) { if (!share_find(current_pid(), wrap, bytes, &b->ext)) { kfree(b); return GPU3D_E_PARAM; } }
    else {
        b->phys = kzalloc((u64)pages * 8);
        if (!b->phys) goto fail;
        for (u32 i = 0; i < pages; i++) { if (!(b->phys[i] = page_alloc_any(1))) goto fail; b->pages = i + 1; }
        c->pages += pages;
        b->uva = uvm_alloc(current_process(), 0, (u64)pages * PAGE_SIZE, 0x3000 /* reserve + commit */, 0x04 /* read-write */, MEM_MAPPED_);
        if (!b->uva) { c->pages -= pages; goto fail; }
        for (u32 i = 0; i < pages; i++) if (uvm_view_set(current_process(), b->uva + (u64)i * PAGE_SIZE, b->phys[i], 1)) { c->pages -= pages; goto fail; }
    }
    b->pages = pages;
    b->gpu = va_alloc(c, pages * (u32)PAGE_SIZE);
    if (!b->gpu) { if (!wrap) c->pages -= pages; goto fail; }
    for (u32 i = 0; i < pages; i++) if (!ppgtt_set(c, b->gpu + i * (u32)PAGE_SIZE, wrap ? b->ext + (u64)i * PAGE_SIZE : b->phys[i])) {
        for (u32 k = 0; k < i; k++) ppgtt_set(c, b->gpu + k * (u32)PAGE_SIZE, 0);
        if (!wrap) c->pages -= pages;
        goto fail;
    }
    b->handle = c->next_handle++;
    b->next = c->bos; c->bos = b;
    memset(out, 0, sizeof *out);
    out->handle = b->handle; out->gpu = b->gpu; out->cpu = wrap ? wrap : b->uva; out->size = pages * (u32)PAGE_SIZE;
    return 0;
fail:
    if (b->uva) uvm_free(current_process(), b->uva, 0, 0x8000u | FREE_VIEW_);
    if (b->phys) { for (u32 i = 0; i < b->pages; i++) if (b->phys[i]) page_free(b->phys[i], 1); kfree(b->phys); }
    kfree(b);
    return err;
}
/* take a buffer out of the process at once; its pages stay until the GPU cannot use them any more */
static void bo_drop(gctx_t *c, bo_t *b, int unmap)
{
    if (unmap && b->uva) uvm_free(current_process(), b->uva, 0, 0x8000u | FREE_VIEW_);
    b->uva = 0;
    b->seq = T.running == c ? T.seq : 0;
    if (b->seq <= T.done) bo_release(c, b); else { b->next = c->dying; c->dying = b; }
}

/* ---- processes -------------------------------------------------------------------------------- */
static gctx_t *ctx_of(u32 pid) { for (gctx_t *c = T.ctx; c; c = c->next) if (c->pid == pid) return c; return NULL; }
static void ctx_close(gctx_t *c, int unmap)
{
    if (T.running == c) wait_idle();
    while (c->bos) { bo_t *b = c->bos; c->bos = b->next; bo_drop(c, b, unmap); }
    T.done = T.running ? T.done : T.seq;
    while (c->dying) { bo_t *b = c->dying; c->dying = b->next; bo_release(c, b); }
    ppgtt_free(c);
    c->pid = 0; c->opens = 0; c->pages = 0;                     /* the image, the ring and their GGTT range wait for the next process */
    int busy = 0;
    for (gctx_t *k = T.ctx; k; k = k->next) if (k->pid) busy = 1;
    if (!busy && T.up == 1) { wait_idle(); if (T.up == 1) forcewake(0); }     /* nobody left: the GPU may sleep */
}
static long long ctx_open(u32 pid)
{
    gctx_t *c = ctx_of(pid);
    if (c) { if (c->lost) return GPU3D_E_LOST; c->opens++; return 0; }
    if (T.up == 1 && !forcewake(1)) { give_up("the GPU does not wake up"); return GPU3D_E_OFF; }
    if (!start()) return GPU3D_E_OFF;
    for (c = T.ctx; c && c->pid; c = c->next) {}
    if (!c) { c = kzalloc(sizeof *c); if (!c) return GPU3D_E_NOMEM; c->next = T.ctx; T.ctx = c; }
    c->pid = pid;
    if (!ctx_make(c)) { ppgtt_free(c); c->pid = 0; return GPU3D_E_NOMEM; }
    c->opens = 1;
    return 0;
}
static void thread_gone(u32 tid, u32 pid, int last)
{
    (void)tid;
    if (!last || !T.ctx) return;
    gt_lock();
    gctx_t *c = ctx_of(pid);
    if (c) ctx_close(c, 0);                                    /* its address space goes with the process; the views do not own the pages */
    gt_unlock();
}
/* win32/gui/kernel/share.c: a shared surface's pages are about to be freed */
void intel_gt_forget(u64 phys)
{
    if (!T.ctx) return;
    gt_lock();
    for (gctx_t *c = T.ctx; c; c = c->next) for (int l = 0; l < 2; l++) for (bo_t **pp = l ? &c->dying : &c->bos; *pp; ) {
        bo_t *b = *pp;
        if (b->phys || b->ext != phys) { pp = &b->next; continue; }
        if (T.running == c) wait_idle();
        /* (wait_idle may have reaped `dying`: start that list again) */
        if (l) { bo_t *k = c->dying; while (k && k != b) k = k->next; if (!k) { pp = &c->dying; continue; } for (pp = &c->dying; *pp != b; ) pp = &(*pp)->next; }
        *pp = b->next;
        bo_release(c, b);
    }
    gt_unlock();
}

static void fill_info(gpu3d_info *i)
{
    igpu *g = intel_first();
    memset(i, 0, sizeof *i);
    i->version = GPU3D_VERSION; i->on = (u32)T.on;
    if (!g) { fmt_snprintf(i->why, sizeof i->why, "no Intel GPU"); return; }
    int gl = gt_level(g->pci->device_id);
    i->gfx_ver = g->plat->gfx_ver; i->device_id = g->pci->device_id; i->gt = (u32)gl;
    i->vs_threads = 336; i->ps_threads = 64; i->urb_kb = gl == 1 ? 192 : 384;
    fmt_snprintf(i->name, sizeof i->name, "Intel %s GT%d", g->plat->name, gl);
    i->usable = T.up >= 0 && g->plat->gfx_ver == 9 && g->dver == 9;
    if (!i->usable) fmt_snprintf(i->why, sizeof i->why, "%s", T.up < 0 ? T.why : "not Gen9 graphics");
}

static u64 gpu3d_call(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)d; (void)e;
    long long r = GPU3D_E_PARAM;
    u32 pid = current_pid();
    read_setting();
    if (op == GPU3D_INFO) {
        gpu3d_info i;
        gt_lock(); fill_info(&i); gt_unlock();
        return copy_to_user((void *)(uintptr_t)a, &i, sizeof i) ? (u64)GPU3D_E_PARAM : 0;
    }
    if (op == GPU3D_WAIT) {
        u64 end = tick_ms() + (b > 10000 ? 10000 : b);
        for (;;) {
            gt_lock();
            gctx_t *x = ctx_of(pid);
            poll();
            r = !x || x->lost ? GPU3D_E_LOST : a <= T.done ? 1 : 0;
            gt_unlock();
            if (r || tick_ms() >= end) return (u64)r;
            if (kevent_wait(&T.irq_ev, 2) < 0) return (u64)r;       /* 2 ms: works without interrupts too */
        }
    }
    gt_lock();
    if (!T.on && op != GPU3D_CLOSE && op != GPU3D_BO_FREE) { gt_unlock(); return (u64)(long long)(ctx_of(pid) ? GPU3D_E_LOST : GPU3D_E_OFF); }
    gctx_t *x = ctx_of(pid);
    if (op == GPU3D_OPEN) r = ctx_open(pid);
    else if (!x) r = GPU3D_E_OFF;
    else if (op == GPU3D_CLOSE) { if (--x->opens <= 0) ctx_close(x, 1); r = 0; }
    else if (op == GPU3D_BO_FREE) {
        for (bo_t **pp = &x->bos; *pp; pp = &(*pp)->next) if ((*pp)->handle == a) { bo_t *k = *pp; *pp = k->next; bo_drop(x, k, 1); r = 0; break; }
    } else if (x->lost || T.up != 1) r = GPU3D_E_LOST;
    else if (op == GPU3D_BO_CREATE || op == GPU3D_BO_WRAP) {
        gpu3d_bo o; void *u = (void *)(uintptr_t)(op == GPU3D_BO_CREATE ? b : c);
        if (user_ok(u, sizeof o, 1)) {
            r = op == GPU3D_BO_CREATE ? bo_make(x, a, 0, &o) : bo_make(x, b, a, &o);
            if (!r && copy_to_user(u, &o, sizeof o)) r = GPU3D_E_PARAM;
        }
    } else if (op == GPU3D_SUBMIT) {
        int in = 0;
        for (bo_t *k = x->bos; k; k = k->next) if (a >= k->gpu && b >= 8 && a + b <= k->gpu + (u64)k->pages * PAGE_SIZE && a + b > a) in = 1;
        if (in && !(a & 7) && user_ok((void *)(uintptr_t)c, 8, 1)) {
            wait_idle();
            if (x->lost || T.up != 1) r = GPU3D_E_LOST;
            else {
                submit(x, (u32)a, ++T.seq);
                u64 s = T.seq;
                r = copy_to_user((void *)(uintptr_t)c, &s, 8) ? GPU3D_E_PARAM : 0;
            }
        }
    }
    gt_unlock();
    return (u64)r;
}

/* ---- shell ------------------------------------------------------------------------------------ */
#ifdef KAPI_SHELL_COMMANDS
static void gpu3d_cmd(const char *s)
{
    while (s && *s == ' ') s++;
    read_setting();
    u32 v = 0;
    if (s && !strncmp(s, "on", 2)) {
        gt_lock();
        T.on = 1;
        if (T.up < 0) { T.up = 0; T.hangs_now = 0; }             /* try again */
        int ok = start();
        if (ok) { int busy = 0; for (gctx_t *k = T.ctx; k; k = k->next) if (k->pid) busy = 1; if (!busy) forcewake(0); }
        gt_unlock();
        v = 1;
        kprintf(ok ? "gpu3d: on: programs started from now on draw with the graphics card (experimental)\n" : "gpu3d: switched on, but it is not used: %s\n", T.why);
        cm_kset(REG_PATH, "Gpu3D", 4, &v, 4);
    } else if (s && !strncmp(s, "off", 3)) {
        gt_lock();
        wait_idle();
        T.on = 0;
        for (gctx_t *k = T.ctx; k; k = k->next) k->lost = 1;
        gt_unlock();
        cm_kset(REG_PATH, "Gpu3D", 4, &v, 4);
        kprintf("gpu3d: off: programs draw in software\n");
    }
    gpu3d_info i;
    gt_lock(); fill_info(&i); gt_unlock();
    kprintf("gpu3d: %s, %s; %s%s\n", i.name[0] ? i.name : "no Intel graphics", i.on ? "switched on" : "switched off (the default)", i.usable ? (T.up == 1 ? "running" : "not started yet") : "not usable: ", i.usable ? "" : i.why);
    if (T.up) kprintf("  %llu requests (%llu finished), %llu hangs, %llu resets, %llu page faults, %llu interrupts, %llu polls, busy %llu ms\n", T.submits, T.done, T.hangs, T.resets, T.faults, T.irqs, T.polls, T.busy_us / 1000);
    for (gctx_t *k = T.ctx; k; k = k->next) if (k->pid) kprintf("  pid %u: %llu KB in buffers, %llu requests%s\n", k->pid, k->pages * 4, k->submits, k->lost ? ", lost (draws in software)" : "");
    if (s && !strncmp(s, "regs", 4) && T.g && T.up) {
        static const struct { const char *n; u32 r; } R[] = { { "RING_MODE", RING_MODE }, { "RING_MI_MODE", RING_MI_MODE }, { "RING_HEAD", RING_HEAD }, { "RING_TAIL", RING_TAIL }, { "RING_START", RING_START }, { "RING_CTL", RING_CTL },
            { "RING_ACTHD", RING_ACTHD }, { "RING_IPEHR", RING_IPEHR }, { "RING_INSTDONE", RING_INSTDONE }, { "RING_EIR", RING_EIR }, { "EXECLIST_LO", RING_EXECLIST_LO }, { "CSB_PTR", RING_CSB_PTR }, { "HWS_PGA", RING_HWS_PGA },
            { "GT_IIR0", GT_IIR(0) }, { "GT_IMR0", GT_IMR(0) }, { "FAULT", GEN8_FAULT }, { "L3CNTLREG", 0x7034 }, { "RP_STATE_CAP", 0x145998 }, { "RPSTAT", 0xA01C } };
        gt_lock();
        int was = T.fw;
        forcewake(1);
        for (unsigned k = 0; k < sizeof R / sizeof R[0]; k++) kprintf("  %-14s %06x = %08x\n", R[k].n, R[k].r, rd(R[k].r));
        for (u32 k = 0; k < 6; k++) kprintf("  CSB[%u] = %08x %08x\n", k, rd(RING_CSB_LO(k)), rd(RING_CSB_LO(k) + 4));
        if (!was) forcewake(0);
        gt_unlock();
    }
    if (!s || !*s) kprintf("  (gpu3d on|off: for programs started afterwards, remembered in the registry; gpu3d regs: registers for a bug report)\n");
}
#endif

static int gt_init(void)
{
    kevent_init(&T.irq_ev, 0, 0); kevent_init(&T.lock_ev, 0, 0);
    ksyscall_register(GPU3D_SYS, gpu3d_call);
    kapi_on_thread_exit(thread_gone);
#ifdef KAPI_SHELL_COMMANDS
    kapi_shell_command("gpu3d", "3D on the graphics card (Intel Gen9, experimental): gpu3d [on|off|regs]", gpu3d_cmd);
#endif
    return 0;
}
static driver_t gt_driver = { "intel-gt", gt_init, NULL };
KAPI_DRIVER(gt_driver);
#ifdef INTEL_HOST_TEST
driver_t *intel_gt_host_driver(void) { return &gt_driver; }
void intel_gt_host_reset(void) { memset(&T, 0, sizeof T); }
void intel_gt_host_setting(int on) { T.on = on; T.asked = 1; }
#endif
