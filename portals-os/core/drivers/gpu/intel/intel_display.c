/*
 * intel_display.c - Intel integrated graphics: the display engine of
 * display versions 9, 11, 12 and 13 (Skylake .. Raptor Lake), stages 1-2 of
 * the plan in drivers/gpu/README.md.
 *
 * Stage 1, adopt the firmware's mode. The GOP lit one pipe; we read (and
 * do not change) what it left: which transcoder drives which pipe
 * (TRANS_CONF, TRANS_DDI_FUNC_CTL, the eDP transcoder of display 9/11),
 * the DDI port and its mode (HDMI/DVI/DP/eDP), the timings, plane 1
 * (PLANE_CTL/SURF/STRIDE/SIZE/OFFSET) and the GGTT entry of its surface,
 * which must be the GOP framebuffer the kernel booted with. The display
 * registers with that one mode. EDID comes over DP AUX or GMBUS.
 *
 * Stage 2, own framebuffers. The compositor draws into a RAM buffer
 * (d->fb, DCAP_FB_RAM); present() copies the damage into one of two
 * framebuffers in system memory that we map into the GGTT (PTEs written,
 * GGTT flushed), and flips plane 1 to it with one PLANE_SURF write.
 * PLANE_SURF is double-buffered by the hardware: the write is latched at
 * the next vblank (PLANE_SURFLIVE then shows it), so a flip never tears.
 * A new PLANE_SURF is written only after the vblank that latched the
 * previous one, and a buffer is drawn into only while it is not scanned
 * out (each buffer remembers which rectangles it missed). Vblank
 * interrupts (DE pipe IIR/IMR/IER, MSI) are switched on while a flip is
 * in flight and give frame_done (DCAP_VSYNC). The cursor plane
 * (CUR_CTL/CUR_BASE/CUR_POS, 64x64 ARGB) gets its own DDB blocks and
 * watermark. When the text console takes the screen back, plane 1 returns
 * to the GOP framebuffer.
 *
 * Not here (stage 3): other modes (DPLL/clock programming, pipe timings,
 * DDI buffer translations, DP link training, HDMI, panel power sequencing,
 * watermark/DDB computation for arbitrary modes), hot-plug, more than one
 * pipe, power wells, DMC firmware, PSR, FBC.
 */
#include "intel_gpu.h"

static igpu *g_first;
static int n_intel;
static spinlock_t oplock = SPINLOCK_INIT;     /* present / cursor / give-back */

igpu *intel_first(void) { return g_first; }

static const char *pipe_name(int p) { static const char *n[] = { "A", "B", "C", "D", "EDP" }; return p >= 0 && p <= 4 ? n[p] : "?"; }
static const char *port_name(int p) { static const char *n[] = { "A", "B", "C", "D", "E", "F", "G", "H", "I" }; return p >= 0 && p <= 8 ? n[p] : "?"; }
static const char *out_name(int o) { static const char *n[] = { "none", "HDMI", "DVI", "DP", "eDP" }; return o >= 0 && o <= 4 ? n[o] : "?"; }

/* DDB (display buffer) field masks: start bits n:0, end bits 16+n:16 */
static u32 ddb_mask(igpu *g) { return g->dver >= 12 ? 0xFFF : g->dver == 11 ? 0x7FF : 0x3FF; }
static u32 wm_blocks(igpu *g, u32 wm) { return wm & (g->dver >= 12 ? 0xFFF : 0x7FF); }

/* ---- interrupts -------------------------------------------------------------------------- */
static void master_enable(igpu *g, int on)
{
    ig_wr(g, DE_MASTER_IRQ, on ? MASTER_IRQ_EN : 0);
    if (g->dver >= 11) ig_wr(g, GFX_MSTR_IRQ, on ? MASTER_IRQ_EN : 0);
}

/* call with g->lock held */
static void vblank_irq(igpu *g, int on)
{
    if (!g->irq_ok && on && g->vector < 0) return;
    if (on == g->vblank_on) return;
    if (on) {
        ig_wr(g, DE_PIPE_IIR(g->pipe), PIPE_VBLANK);
        ig_wr(g, DE_PIPE_IMR(g->pipe), ~PIPE_VBLANK);
    } else ig_wr(g, DE_PIPE_IMR(g->pipe), ~0u);
    g->vblank_on = on;
}

/* the flip in flight reached the screen? call with g->lock held */
static int flip_check(igpu *g)
{
    if (!g->flip_pending) return 1;
    if ((ig_rd(g, PLANE_SURFLIVE(g->pipe)) & ~0xFFFu) != g->armed) return 0;
    g->flip_pending = 0;
    kevent_set(&g->d.frame_done);
    return 1;
}

void intel_irq(int vector, void *ctx)
{
    (void)vector;
    igpu *g = ctx;
    u32 top = 0;
    if (g->dver >= 11) {
        top = ig_rd(g, GFX_MSTR_IRQ);
        if (!(top & ~MASTER_IRQ_EN)) return;                  /* not ours (shared line) */
        ig_wr(g, GFX_MSTR_IRQ, 0);
    }
    u32 de = ig_rd(g, DE_MASTER_IRQ);
    if (g->dver < 11 && !(de & ~MASTER_IRQ_EN)) return;
    ig_wr(g, DE_MASTER_IRQ, 0);
    g->irqs++;
    int ours = g->dver < 11 && intel_gt_irq(g, de);           /* the render engine (intel_gt.c) */
    if (de & DE_PIPE_IRQ(g->pipe)) {
        u32 iir = ig_rd(g, DE_PIPE_IIR(g->pipe));
        if (iir) ig_wr(g, DE_PIPE_IIR(g->pipe), iir);
        if (iir & PIPE_VBLANK) {
            ours = 1;
            g->vblanks++;
            spin_lock(&g->lock);
            if (flip_check(g) && !g->vblank_keep) vblank_irq(g, 0);   /* nothing in flight: no more vblank interrupts */
            spin_unlock(&g->lock);
        }
    }
    if (!ours && ++g->foreign_irqs > 1000 && g->foreign_irqs > g->vblanks) {
        /* something else keeps interrupting (an interrupt source we do not
         * know left enabled by the firmware): stop, and poll instead */
        g->irq_ok = 0;
        g->d.caps &= ~DCAP_VSYNC;
        return;                                               /* masters stay off */
    }
    ig_wr(g, DE_MASTER_IRQ, MASTER_IRQ_EN);
    if (g->dver >= 11) ig_wr(g, GFX_MSTR_IRQ, MASTER_IRQ_EN);
    (void)top;
}

static void irq_setup(igpu *g)
{
    int p = g->pipe;
    ig_wr(g, DE_PIPE_IMR(p), ~0u);
    ig_wr(g, DE_PIPE_IIR(p), ~0u);
    ig_wr(g, DE_PIPE_IIR(p), ~0u);                            /* the IIR can hold one more event */
    ig_wr(g, DE_PIPE_IER(p), PIPE_VBLANK);
    g->vector = irq_register_pci(g->pci, intel_irq, g);
    if (g->vector < 0) return;
    master_enable(g, 1);
    u64 f = spin_lock_irqsave(&g->lock);
    g->vblank_keep = 1;
    vblank_irq(g, 1);
    spin_unlock_irqrestore(&g->lock, f);
    sleep_ms(70);                                             /* at least 3 vblanks at 50-60 Hz */
    f = spin_lock_irqsave(&g->lock);
    g->vblank_keep = 0;
    vblank_irq(g, 0);
    spin_unlock_irqrestore(&g->lock, f);
    if (g->vblanks >= 2) g->irq_ok = 1;
    else { master_enable(g, 0); ig_wr(g, DE_PIPE_IER(p), 0); }
}

/* wait until the hardware latched the flip in flight (<= one frame) */
static void wait_flip(igpu *g)
{
    u64 t0 = tick_ms();
    for (;;) {
        u64 f = spin_lock_irqsave(&g->lock);
        int done = flip_check(g);
        spin_unlock_irqrestore(&g->lock, f);
        if (done) return;
        if (tick_ms() - t0 > 60) {
            if (!g->flip_timeouts++) klog("gpu", "%s: a flip did not latch within 60 ms (PLANE_SURFLIVE %x, armed %x)\n", g->d.name,
                                          ig_rd(g, PLANE_SURFLIVE(g->pipe)), g->armed);
            g->flip_pending = 0;
            return;
        }
        udelay(50);
        g->flip_waits_us += 50;
    }
}

/* write PLANE_SURF: latched by the hardware at the next vblank */
static void arm_flip(igpu *g, u32 surf)
{
    u64 f = spin_lock_irqsave(&g->lock);
    ig_wr(g, PLANE_SURF(g->pipe), surf);
    g->armed = surf;
    g->flip_pending = 1;
    g->flips++;
    if (g->irq_ok) vblank_irq(g, 1);
    spin_unlock_irqrestore(&g->lock, f);
}

static void wait_vblanks(igpu *g, int n)
{
    u32 f0 = ig_rd(g, PIPE_FRMCOUNT(g->pipe));
    u64 t0 = tick_ms();
    while (ig_rd(g, PIPE_FRMCOUNT(g->pipe)) - f0 < (u32)n && tick_ms() - t0 < 100) udelay(100);
}

/* ---- stage 2: framebuffers --------------------------------------------------------------- */
static void clflush_range(void *p, u64 n)
{
#ifndef INTEL_HOST_TEST
    for (u64 i = 0; i < n; i += 64) __asm__ volatile("clflush (%0)" : : "r"((u8 *)p + i) : "memory");
#else
    (void)p; (void)n;
#endif
    mb();
}

#define GUARD_PAGES 64            /* scratch PTEs after each buffer (like i915's VT-d guard) */

/* Nothing but the display planes uses the GGTT before a GPU driver ran (no
 * GuC, no rendering), and the GSM may hold stale entries after a cold boot,
 * so a range is free when it does not overlap the firmware's surface and
 * none of its entries points into the firmware framebuffer's pages. */
static int gtt_range_free(igpu *g, u32 first, u32 n)
{
    u64 fb_bytes = (u64)g->stride * g->h;
    u64 lo = (u64)first * PAGE_SIZE, hi = lo + (u64)n * PAGE_SIZE;
    if (lo < g->gop_surf + fb_bytes && g->gop_surf < hi) return 0;
    for (u32 i = 0; i < n; i++) {
        u64 v = ig_gtt_rd(g, first + i);
        if ((v & GTT_PTE_PRESENT) && (v & GTT_PTE_ADDR) >= g->gop_page && (v & GTT_PTE_ADDR) < g->gop_page + fb_bytes) return 0;
    }
    return 1;
}

static void gtt_map(igpu *g, u32 first, u64 phys, u32 pages)
{
    for (u32 i = 0; i < pages; i++) ig_gtt_wr(g, first + i, (phys + (u64)i * PAGE_SIZE) | GTT_PTE_PRESENT);
    for (u32 i = 0; i < GUARD_PAGES; i++) ig_gtt_wr(g, first + pages + i, g->scratch_phys | GTT_PTE_PRESENT);
}

static const char *stage2_setup(igpu *g)
{
    u32 ctl = g->plane_ctl;
    if (PLANE_CTL_TILED(ctl)) return "the firmware's plane is tiled";
    if (PLANE_CTL_ROTATE(ctl)) return "the firmware's plane is rotated";
    if (ig_rd(g, PLANE_OFFSET(g->pipe))) return "the firmware's plane has an x/y offset";
    if (g->clones) return "the firmware shows the framebuffer on more than one pipe (clone mode)";
    u64 size = (u64)g->stride * g->h, pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 draw = page_alloc(pages), b0 = page_alloc(pages), b1 = page_alloc(pages), sc = page_alloc(1);
    u64 c0 = page_alloc(4), c1 = page_alloc(4);
    if (!draw || !b0 || !b1 || !sc || !c0 || !c1) {
    nomem:
        if (draw) page_free(draw, pages);
        if (b0) page_free(b0, pages);
        if (b1) page_free(b1, pages);
        if (sc) page_free(sc, 1);
        if (c0) page_free(c0, 4);
        if (c1) page_free(c1, 4);
        return "not enough memory for two framebuffers";
    }
    g->draw_phys = draw; g->buf_phys[0] = b0; g->buf_phys[1] = b1; g->scratch_phys = sc;
    g->cur_phys[0] = c0; g->cur_phys[1] = c1;
    /* GGTT room: 256 KB aligned (linear surfaces on display 9+), above the
     * mappable aperture and the firmware's surface */
    u32 span = (u32)(((pages + GUARD_PAGES + 63) & ~63ull) * 2 + (4 + GUARD_PAGES + 63) / 64 * 64 * 2);
    u64 start = g->aperture_size > 0x10000000ull ? g->aperture_size : 0x10000000ull;
    u32 first = 0;
    for (u64 off = start; off + (u64)span * PAGE_SIZE <= (u64)g->gtt_entries * PAGE_SIZE; off += 0x4000000) {
        if (gtt_range_free(g, (u32)(off / PAGE_SIZE), span)) { first = (u32)(off / PAGE_SIZE); break; }
    }
    if (!first) { page_free(draw, pages); page_free(b0, pages); page_free(b1, pages); page_free(sc, 1); page_free(c0, 4); page_free(c1, 4);
                  return "no free GGTT range"; }
    u32 at = first;
    for (int i = 0; i < IG_NBUF; i++) {
        gtt_map(g, at, g->buf_phys[i], (u32)pages);
        g->buf_gtt[i] = at * (u32)PAGE_SIZE;
        at += (u32)((pages + GUARD_PAGES + 63) & ~63ull);
    }
    for (int i = 0; i < 2; i++) {
        gtt_map(g, at, g->cur_phys[i], 4);
        g->cur_gtt[i] = at * (u32)PAGE_SIZE;
        at += (4 + GUARD_PAGES + 63) / 64 * 64;
    }
    (void)ig_gtt_rd(g, at - 1);                              /* posting read */
    ig_wr(g, GFX_FLSH_CNTL, 1);                               /* flush the GGTT (GFX_FLSH_CNTL_EN) */
    (void)ig_rd(g, GFX_FLSH_CNTL);
    /* the CPU writes the scanout buffers through write-combining mappings;
     * page_alloc zeroed them through the cached map: flush those lines */
    for (int i = 0; i < IG_NBUF; i++) {
        clflush_range(phys_to_virt(g->buf_phys[i]), pages * PAGE_SIZE);
        g->buf_wc[i] = map_mmio_wc(g->buf_phys[i], pages * PAGE_SIZE);
        if (!g->buf_wc[i]) goto nomem;
        g->miss_all[i] = 1;
    }
    for (int i = 0; i < 2; i++) {
        clflush_range(phys_to_virt(g->cur_phys[i]), 4 * PAGE_SIZE);
        g->cur_wc[i] = map_mmio_wc(g->cur_phys[i], 4 * PAGE_SIZE);
        if (!g->cur_wc[i]) goto nomem;
    }
    g->draw = phys_to_virt(draw);
    g->back = 0;
    return NULL;
}

static void add_miss(igpu *g, int k, const display_rect_t *r, int n)
{
    if (g->miss_all[k]) return;
    for (int i = 0; i < n; i++) {
        if (g->nmiss[k] < IG_MAXMISS) { g->miss[k][g->nmiss[k]++] = r[i]; continue; }
        /* full: one bounding rectangle */
        int x0 = r[i].x, y0 = r[i].y, x1 = r[i].x + r[i].w, y1 = r[i].y + r[i].h;
        for (int j = 0; j < g->nmiss[k]; j++) {
            display_rect_t *m = &g->miss[k][j];
            if (m->x < x0) x0 = m->x;
            if (m->y < y0) y0 = m->y;
            if (m->x + m->w > x1) x1 = m->x + m->w;
            if (m->y + m->h > y1) y1 = m->y + m->h;
        }
        g->miss[k][0] = (display_rect_t){ x0, y0, x1 - x0, y1 - y0 };
        g->nmiss[k] = 1;
    }
}

static u64 copy_rect(igpu *g, int k, display_rect_t r)
{
    int x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w, y1 = r.y + r.h;
    if (x1 > (int)g->w) x1 = (int)g->w;
    if (y1 > (int)g->h) y1 = (int)g->h;
    if (x1 <= x0 || y1 <= y0) return 0;
    for (int y = y0; y < y1; y++) {
        u64 o = (u64)y * g->stride + (u64)x0 * 4;
        memcpy(g->buf_wc[k] + o, (u8 *)g->draw + o, (size_t)(x1 - x0) * 4);
    }
    return (u64)(x1 - x0) * (u64)(y1 - y0);
}

/* "intelgpu off": like a plain GOP display, the damage is copied into the
 * firmware framebuffer, which plane 1 shows */
static u64 copy_to_gop(igpu *g, const display_rect_t *r, int n)
{
    u64 px = 0;
    for (int i = 0; i < n; i++) {
        int x0 = r[i].x < 0 ? 0 : r[i].x, y0 = r[i].y < 0 ? 0 : r[i].y, x1 = r[i].x + r[i].w, y1 = r[i].y + r[i].h;
        if (x1 > (int)g->w) x1 = (int)g->w;
        if (y1 > (int)g->h) y1 = (int)g->h;
        if (x1 <= x0 || y1 <= y0) continue;
        for (int y = y0; y < y1; y++) {
            u64 o = (u64)y * g->stride + (u64)x0 * 4;
            memcpy(g->gop_fb + o, (u8 *)g->draw + o, (size_t)(x1 - x0) * 4);
        }
        px += (u64)(x1 - x0) * (u64)(y1 - y0);
    }
    return px;
}

static void ig_present(display_t *d, const display_rect_t *r, int n)
{
    igpu *g = d->priv;
    spin_lock(&oplock);
    if (g->off) {
        u64 px = copy_to_gop(g, r, n);
        spin_unlock(&oplock);
        d->frames++;
        d->present_pixels += px;
        kevent_set(&d->frame_done);
        return;
    }
    if (!g->ours) g->miss_all[0] = g->miss_all[1] = 1;      /* (re)taking the screen: whole frames */
    wait_flip(g);                                             /* the previous flip is on the screen ... */
    int b = g->back;                                          /* ... so buffer b is not scanned out */
    u64 px = 0;
    if (g->miss_all[b]) {
        memcpy(g->buf_wc[b], g->draw, (size_t)g->stride * g->h);
        px = (u64)g->w * g->h;
        g->miss_all[b] = 0;
    } else {
        for (int i = 0; i < g->nmiss[b]; i++) px += copy_rect(g, b, g->miss[b][i]);
        for (int i = 0; i < n; i++) px += copy_rect(g, b, r[i]);
    }
    g->nmiss[b] = 0;
    add_miss(g, 1 - b, r, n);
    mb();                                                     /* WC writes done before the flip */
    arm_flip(g, g->buf_gtt[b]);
    g->back = 1 - b;
    g->ours = 1;
    if (!g->irq_ok) wait_flip(g);                             /* no interrupts: frame_done when latched */
    spin_unlock(&oplock);
    d->frames++;
    d->present_pixels += px;
}

/* ---- cursor ------------------------------------------------------------------------------ */
#define CUR_BLOCKS 32

static u32 cur_wm0(igpu *g) { (void)g; return WM_ENABLE | 4u << 14 | 16u; }   /* 4 lines, 16 blocks */

/* Give the cursor DDB blocks (the top 32 of plane 1's allocation) and a
 * level 0 watermark. Plane 1's watermark levels that no longer fit are
 * switched off (only deeper package C-states lose). */
static int cursor_ddb_setup(igpu *g)
{
    int p = g->pipe;
    u32 m = ddb_mask(g);
    u32 cur = ig_rd(g, CUR_BUF_CFG(p));
    if ((cur & m) || ((cur >> 16) & m)) {                     /* the firmware gave the cursor blocks */
        if (!(ig_rd(g, CUR_WM(p, 0)) & WM_ENABLE)) ig_wr(g, CUR_WM(p, 0), cur_wm0(g));
        g->cursor_ddb = 1;
        return 0;
    }
    u32 pc = ig_rd(g, PLANE_BUF_CFG(p)), start = pc & m, end = (pc >> 16) & m;
    if (end <= start || end - start + 1 < CUR_BLOCKS + 64) { g->cursor_off = "plane 1's DDB allocation is too small to share"; return -1; }
    u32 new_end = end - CUR_BLOCKS, nsize = new_end - start + 1;
    u32 wm0 = ig_rd(g, PLANE_WM(p, 0));
    if ((wm0 & WM_ENABLE) && wm_blocks(g, wm0) >= nsize) { g->cursor_off = "plane 1's level 0 watermark needs the whole DDB"; return -1; }
    for (int l = 1; l < 8; l++) {
        u32 w = ig_rd(g, PLANE_WM(p, l));
        if ((w & WM_ENABLE) && wm_blocks(g, w) >= nsize) ig_wr(g, PLANE_WM(p, l), w & ~WM_ENABLE);
    }
    /* (display 13: PLANE_WM_SAGV / _SAGV_TRANS sit where levels 6 and 7 are, so
     * the loop above covers them too) */
    u32 wt = ig_rd(g, PLANE_WM_TRANS(p));
    if ((wt & WM_ENABLE) && wm_blocks(g, wt) >= nsize) ig_wr(g, PLANE_WM_TRANS(p), wt & ~WM_ENABLE);
    ig_wr(g, PLANE_BUF_CFG(p), new_end << 16 | start);
    /* plane 1's registers latch together, armed by a PLANE_SURF write: rewrite
     * the current surface and let two vblanks pass before the cursor uses the
     * freed blocks */
    wait_flip(g);
    arm_flip(g, ig_rd(g, PLANE_SURF(p)) & ~0xFFFu);
    wait_flip(g);
    wait_vblanks(g, 2);
    ig_wr(g, CUR_BUF_CFG(p), end << 16 | (new_end + 1));
    ig_wr(g, CUR_WM(p, 0), cur_wm0(g));
    for (int l = 1; l < 8; l++) ig_wr(g, CUR_WM(p, l), 0);
    ig_wr(g, CUR_WM_TRANS(p), 0);
    if (g->dver >= 13) { ig_wr(g, CUR_WM_SAGV(p), cur_wm0(g)); ig_wr(g, CUR_WM_SAGV_TRANS(p), 0); }   /* HW SAGV watermarks (= levels 6/7 offsets) */
    g->cursor_ddb = 1;
    return 0;
}

static u32 cur_pos(int x, int y)
{
    u32 v = 0;
    if (x < 0) { v |= 1u << 15; x = -x; }
    if (y < 0) { v |= 1u << 31; y = -y; }
    return v | ((u32)x & 0xFFF) | ((u32)y & 0xFFF) << 16;
}

static void cursor_hide(igpu *g)
{
    if (!g->cursor_on) return;
    g->cursor_on = 0;
    ig_wr(g, CUR_CTL(g->pipe), 0);
    ig_wr(g, CUR_BASE(g->pipe), g->cur_gtt[g->cur_idx]);    /* arms the cursor registers */
}

static int ig_cursor_image(display_t *d, const u32 *argb, int w, int h, int hotx, int hoty)
{
    igpu *g = d->priv;
    if (!g->cursor_ok) return -1;
    spin_lock(&oplock);
    if (!argb) { cursor_hide(g); spin_unlock(&oplock); return 0; }
    if (w <= 0 || h <= 0 || w > 64 || h > 64) { spin_unlock(&oplock); return -1; }
    if (!g->cursor_ddb && cursor_ddb_setup(g) != 0) {
        g->cursor_ok = 0;
        d->caps &= ~DCAP_CURSOR;
        klog("gpu", "%s: hardware cursor off: %s\n", d->name, g->cursor_off);
        spin_unlock(&oplock);
        return -1;
    }
    int k = 1 - g->cur_idx;
    u32 img[64];
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            u32 px = (x < w && y < h) ? argb[y * w + x] : 0, a = px >> 24;
            /* the cursor plane blends premultiplied alpha */
            u32 r = (((px >> 16) & 255) * a + 127) / 255, gr = (((px >> 8) & 255) * a + 127) / 255, b = ((px & 255) * a + 127) / 255;
            img[x] = a << 24 | r << 16 | gr << 8 | b;
        }
        memcpy(g->cur_wc[k] + y * 256, img, sizeof img);
    }
    mb();
    g->cur_idx = k;
    g->hotx = hotx; g->hoty = hoty;
    g->cursor_on = 1;
    int p = g->pipe;
    ig_wr(g, CUR_CTL(p), CUR_MODE_64_ARGB);
    ig_wr(g, CUR_POS(p), cur_pos(g->cx - hotx, g->cy - hoty));
    ig_wr(g, CUR_BASE(p), g->cur_gtt[k]);                     /* written last: arms CTL/POS/BASE for the next vblank */
    spin_unlock(&oplock);
    return 0;
}

static void ig_cursor_move(display_t *d, int x, int y)
{
    igpu *g = d->priv;
    g->cx = x; g->cy = y;
    if (!g->cursor_on) return;
    ig_wr(g, CUR_POS(g->pipe), cur_pos(x - g->hotx, y - g->hoty));
    ig_wr(g, CUR_BASE(g->pipe), g->cur_gtt[g->cur_idx]);    /* the position latches with the base */
}

/* ---- giving the screen back to the text console ------------------------------------------ */
static void give_back(igpu *g)
{
    spin_lock(&oplock);
    if (g->ours) {
        cursor_hide(g);
        wait_flip(g);
        arm_flip(g, g->gop_surf);
        wait_flip(g);
        g->ours = 0;
        g->miss_all[0] = g->miss_all[1] = 1;
    }
    spin_unlock(&oplock);
}

void intel_watchdog_step(igpu *g)
{
    if (g->ours && !con_screen_released()) {
        give_back(g);
        klog("gpu", "%s: the text console has the screen again: plane 1 back on the GOP framebuffer\n", g->d.name);
    }
}

static void watchdog(void *arg)
{
    igpu *g = arg;
    for (;;) {
        sleep_ms(250);
        intel_watchdog_step(g);
    }
}

/* ---- display_t operations ---------------------------------------------------------------- */
static int ig_get_modes(display_t *d, display_mode_t *out, int max)
{
    if (max < 1) return 0;
    out[0] = d->mode;
    out[0].flags = DMODE_CURRENT | DMODE_PREFERRED;
    igpu *g = d->priv;
    display_mode_t e[GPU_MAX_MODES];
    int ne = gpu_edid_modes(g->edid, g->edid_len, e, GPU_MAX_MODES);
    out[0].flags = DMODE_CURRENT;
    for (int i = 0; i < ne; i++)
        if (e[i].width == d->mode.width && e[i].height == d->mode.height) out[0].flags |= (u16)(e[i].flags & (DMODE_EDID | DMODE_PREFERRED));
    if (!ne) out[0].flags |= DMODE_PREFERRED;
    return 1;                                                 /* other modes need stage 3 (modesetting) */
}

static int ig_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    (void)refresh;
    return (w == d->mode.width && h == d->mode.height) ? 0 : -1;
}

static int ig_read_edid(display_t *d, u8 *buf, int len)
{
    igpu *g = d->priv;
    int n = g->edid_len < len ? g->edid_len : len;
    memcpy(buf, g->edid, (size_t)n);
    return n;
}

/* ---- stage 1: adopt the firmware's mode -------------------------------------------------- */
static u32 refresh_from_edid(igpu *g)
{
    if (g->edid_len < 128) return 0;
    for (int k = 0; k < 4; k++) {
        const u8 *t = g->edid + 0x36 + 18 * k;
        u32 clk = t[0] | t[1] << 8;
        if (!clk) continue;
        u32 ha = t[2] | (t[4] & 0xF0) << 4, hb = t[3] | (t[4] & 0x0F) << 8;
        u32 va = t[5] | (t[7] & 0xF0) << 4, vb = t[6] | (t[7] & 0x0F) << 8;
        if (ha == g->w && va == g->h && ha + hb == g->htotal && va + vb == g->vtotal)
            return (u32)(((u64)clk * 10000 + (u64)g->htotal * g->vtotal / 2) / ((u64)g->htotal * g->vtotal));
    }
    return 0;
}

/* no EDID timing matches: count frames (PIPE_FRMCOUNT) for about 250 ms */
static u32 refresh_measure(igpu *g)
{
    u32 f0 = ig_rd(g, PIPE_FRMCOUNT(g->pipe));
    u64 t = tick_ms();
    while (ig_rd(g, PIPE_FRMCOUNT(g->pipe)) == f0 && tick_ms() - t < 100) sleep_ms(1);   /* start at a frame edge */
    f0 = ig_rd(g, PIPE_FRMCOUNT(g->pipe));
    u64 t0 = tick_ms();
    u32 f = 0;
    while ((f = ig_rd(g, PIPE_FRMCOUNT(g->pipe)) - f0) < 15 && tick_ms() - t0 < 1000) sleep_ms(1);
    u64 ms = tick_ms() - t0;
    if (!ms || !f) return 60;
    u32 hz = (u32)(((u64)f * 1000 + ms / 2) / ms);
    static const u16 std[] = { 24, 25, 30, 48, 50, 60, 75, 90, 100, 120, 144, 165, 240 };
    for (unsigned i = 0; i < sizeof std / sizeof std[0]; i++)
        if (hz + 2 >= std[i] && hz <= std[i] + 2u) return std[i];
    return hz;
}

static int find_pch(void)
{
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *p = pci_get(i);
        if (p && p->vendor_id == 0x8086 && p->bus == 0 && p->dev == 0x1F && p->fn == 0 && p->class_code == 6 && p->subclass == 1)
            return intel_pch_type(p->device_id);
    }
    return PCH_NONE;
}

/* Reads only. Returns NULL if the state is usable, else why not. */
static const char *adopt(igpu *g, const fb_info_t *fb)
{
    pci_dev_t *pci = g->pci;
    u16 gmch = pci_read16(pci, 0x50);
    u32 ggms = (gmch >> 6) & 3;
    u64 gsm = g->mmio_size / 2;
    if (ggms && ((u64)1 << ggms) * 0x100000 < gsm) gsm = ((u64)1 << ggms) * 0x100000;
    g->gsm_off = g->mmio_size / 2;
    g->gtt_entries = (u32)(gsm / 8);
    u32 gms = (gmch >> 8) & 0xFF;
    g->stolen_mb = gms < 0xF0 ? gms * 32 : (gms - 0xF0 + 1) * 4;
    g->stolen_base = pci_read32(pci, 0x5C) & ~0xFFFFFull;
    if (pci->bar[2] && !(pci->bar_flags[2] & PCI_BAR_IO)) { g->aperture_phys = pci->bar[2]; g->aperture_size = pci->bar_size[2]; }
    g->pch = find_pch();

    /* which pipes are lit, and which shows the GOP framebuffer */
    int edp_pipe = -1;
    if (g->dver <= 11) {
        u32 e = ig_rd(g, TRANS_DDI_FUNC_CTL_EDP);
        if ((e & DDI_FUNC_ENABLE) && (ig_rd(g, TRANS_CONF_EDP) & TRANS_ENABLE)) {
            u32 in = DDI_EDP_INPUT(e);
            edp_pipe = (in == 0 || in == 4) ? 0 : in == 5 ? 1 : in == 6 ? 2 : -1;
        }
    }
    int found = -1, active = 0;
    u32 surfs[4] = { 0 };
    int lit[4] = { 0 };
    for (int p = 0; p < g->plat->npipes && p < 4; p++) {
        int t = p == edp_pipe ? TRANS_EDP : p;
        u32 conf = ig_rd(g, t == TRANS_EDP ? TRANS_CONF_EDP : TRANS_CONF(t));
        if (!(conf & TRANS_ENABLE)) continue;
        u32 ctl = ig_rd(g, PLANE_CTL(p));
        if (!(ctl & PLANE_CTL_ENABLE)) continue;
        active++;
        lit[p] = 1;
        surfs[p] = ig_rd(g, PLANE_SURF(p)) & ~0xFFFu;
        if (surfs[p] / PAGE_SIZE >= g->gtt_entries) continue;
        u64 pte = ig_gtt_rd(g, (u32)(surfs[p] / PAGE_SIZE));
        if (!(pte & GTT_PTE_PRESENT)) continue;
        u64 page = pte & GTT_PTE_ADDR;
        int match = fb->phys == page ||
                    (g->aperture_phys && surfs[p] < g->aperture_size && fb->phys == g->aperture_phys + surfs[p]);
        if (match && found < 0) { found = p; g->trans = t; g->gop_page = page; }
    }
    if (!active) return "no pipe is active (the firmware lit no display)";
    if (found < 0) return "no active plane scans out the firmware framebuffer";
    int p = g->pipe = found;
    for (int q = 0; q < 4; q++) if (q != p && lit[q] && surfs[q] == surfs[p]) g->clones++;

    /* plane 1 */
    g->plane_ctl = ig_rd(g, PLANE_CTL(p));
    g->gop_surf = surfs[p];
    u32 size = ig_rd(g, PLANE_SIZE(p));
    g->w = (size & 0x1FFF) + 1;
    g->h = ((size >> 16) & 0x1FFF) + 1;
    g->stride = (ig_rd(g, PLANE_STRIDE(p)) & 0xFFF) * 64;
    u32 fmt = g->dver >= 11 ? (g->plane_ctl >> 23) & 0x1F : ((g->plane_ctl >> 24) & 0xF) << 1;
    if (fmt != 8) return "plane 1 is not in a 32-bit RGB format";
    if (g->w != fb->width || g->h != fb->height || g->stride != fb->stride * 4)
        return "plane 1's size or stride differs from the firmware framebuffer";
    int bgr = (g->plane_ctl & PLANE_CTL_ORDER_RGBX) != 0;
    if ((bgr ? fb->rshift != 0 || fb->bshift != 16 : fb->rshift != 16 || fb->bshift != 0) || fb->gshift != 8)
        return "plane 1's pixel format differs from the firmware framebuffer's";

    /* transcoder, port, output type, timings */
    int t = g->trans;
    u32 ddi = ig_rd(g, t == TRANS_EDP ? TRANS_DDI_FUNC_CTL_EDP : TRANS_DDI_FUNC_CTL(t));
    if (t == TRANS_EDP) { g->port = 0; g->out = OUT_EDP; }
    else {
        g->port = g->dver >= 12 ? (int)((ddi >> 27) & 0xF) - 1 : (int)((ddi >> 28) & 7);
        u32 mode = DDI_MODE(ddi);
        g->out = !(ddi & DDI_FUNC_ENABLE) ? OUT_NONE : mode == 0 ? OUT_HDMI : mode == 1 ? OUT_DVI : (mode == 2 || mode == 3) ? OUT_DP : OUT_NONE;
        /* display 12+ has no eDP transcoder: a DP port A/B with the panel
         * power sequencer on is the laptop panel */
        if (g->out == OUT_DP && g->dver >= 12 && g->port <= 1 && (ig_rd(g, PP_STATUS) & (1u << 31))) g->out = OUT_EDP;
    }
    u32 ht = ig_rd(g, t == TRANS_EDP ? TRANS_HTOTAL_EDP : TRANS_HTOTAL(t));
    u32 vt = ig_rd(g, t == TRANS_EDP ? TRANS_VTOTAL_EDP : TRANS_VTOTAL(t));
    g->htotal = ((ht >> 16) & 0x3FFF) + 1;
    g->vtotal = ((vt >> 16) & 0x3FFF) + 1;
    return NULL;
}

static void log_edid_modes(igpu *g)
{
    display_mode_t e[GPU_MAX_MODES];
    int ne = gpu_edid_modes(g->edid, g->edid_len, e, GPU_MAX_MODES);
    char buf[400];
    int k = fmt_snprintf(buf, sizeof buf, "[gpu] %s EDID modes:", g->d.name);
    for (int i = 0; i < ne && k < (int)sizeof buf - 32; i++)
        k += fmt_snprintf(buf + k, sizeof buf - k, " %ux%u@%u%s", e[i].width, e[i].height, e[i].refresh,
                          (e[i].flags & DMODE_PREFERRED) ? "*" : "");
    kprintf("%s (* preferred; only the current mode can be used: other modes need modesetting, stage 3)\n", buf);
}

static int ig_probe(pci_dev_t *pci)
{
    if (pci->vendor_id != 0x8086 || pci->class_code != 0x03) return -1;
    const intel_platform_t *pl = intel_lookup(pci->device_id);
    if (!pl) {
        klog("gpu", "intel: PCI %02x:%02x.%x 8086:%04x is an Intel display device this driver does not know: not touched, the GOP framebuffer stays\n",
             pci->bus, pci->dev, pci->fn, pci->device_id);
        return -1;
    }
    if (!pl->supported) {
        klog("gpu", "intel: PCI %02x:%02x.%x 8086:%04x %s: %s; not touched, the GOP framebuffer stays\n",
             pci->bus, pci->dev, pci->fn, pci->device_id, pl->name, pl->note);
        return -1;
    }
    const fb_info_t *fb = fb_get();
    const char *why = NULL;
    if (pci->bus != 0 || pci->dev != 2 || pci->fn != 0) why = "not at 00:02.0 (not the integrated GPU)";
    else if (!pci->bar[0] || (pci->bar_flags[0] & PCI_BAR_IO) || pci->bar_size[0] < 0x1000000) why = "BAR0 (GTTMMADR) is not a 16 MB memory BAR";
    else if (!(pci_read16(pci, 4) & 2)) why = "memory decoding is off (the firmware did not use it)";
    else if (!fb) why = "no firmware framebuffer to adopt";
    if (why) {
        klog("gpu", "intel: %s 8086:%04x: %s; not touched, the GOP framebuffer stays\n", pl->name, pci->device_id, why);
        return -1;
    }
    igpu *g = kzalloc(sizeof *g);
    if (!g) return -1;
    g->pci = pci; g->plat = pl; g->dver = pl->display_ver; g->vector = -1;
    g->lock = (spinlock_t)SPINLOCK_INIT;
    g->mmio_size = pci->bar_size[0];
    g->mmio = pci_map_bar(pci, 0);
    if (!g->mmio) { kfree(g); return -1; }
    why = adopt(g, fb);
    if (why) {
        klog("gpu", "intel: %s 8086:%04x (display %d): %s; not driven, the GOP framebuffer stays\n", pl->name, pci->device_id, g->dver, why);
        kfree(g);
        return -1;
    }
    pci_enable(pci, 1);
    display_t *d = &g->d;
    fmt_snprintf(d->name, sizeof d->name, "intel%d", n_intel++);
    klog("gpu", "%s: Intel %s graphics (display version %d, PCH %s), PCI %02x:%02x.%x 8086:%04x, GGTT %u KB (%u MB of address space), stolen %u MB at %llx, aperture %llu MB\n",
         d->name, pl->name, g->dver, intel_pch_name(g->pch), pci->bus, pci->dev, pci->fn, pci->device_id, g->gtt_entries / 128,
         g->gtt_entries / 256, g->stolen_mb, g->stolen_base, g->aperture_size >> 20);
    intel_read_edid(g);
    g->refresh = refresh_from_edid(g);
    if (!g->refresh) g->refresh = refresh_measure(g);
    klog("gpu", "%s: firmware mode adopted: pipe %s, transcoder %s, DDI %s %s (buffer %s), %ux%u@%u (htotal %u vtotal %u), plane 1 linear %s stride %u at GGTT %x = the GOP framebuffer%s\n",
         d->name, pipe_name(g->pipe), pipe_name(g->trans), port_name(g->port), out_name(g->out),
         (ig_rd(g, DDI_BUF_CTL(g->port)) & DDI_BUF_ENABLE) ? "on" : "off", g->w, g->h, g->refresh, g->htotal, g->vtotal,
         (g->plane_ctl & PLANE_CTL_ORDER_RGBX) ? "XBGR8888" : "XRGB8888", g->stride, g->gop_surf,
         g->clones ? " (also on another pipe)" : "");
    char mon[16];
    gpu_edid_name(g->edid, g->edid_len, mon, sizeof mon);
    if (g->edid_len) klog("gpu", "%s: EDID %d bytes via %s, monitor \"%s\", version %u.%u\n", d->name, g->edid_len, g->edid_src, mon, g->edid[0x12], g->edid[0x13]);
    else klog("gpu", "%s: no EDID (%s output)\n", d->name, out_name(g->out));
    if (g->dpcd_ok) klog("gpu", "%s: DPCD %u.%u, max link rate %u Mbps/lane, %u lanes\n", d->name, g->dpcd[0] >> 4, g->dpcd[0] & 15,
                         g->dpcd[1] * 270, g->dpcd[2] & 0x1F);

    d->desc = "Intel integrated graphics (firmware mode)";
    d->connected = 1;
    d->mode.width = (u16)g->w; d->mode.height = (u16)g->h; d->mode.refresh = (u16)g->refresh; d->mode.flags = DMODE_CURRENT;
    d->max_width = g->w; d->max_height = g->h;
    d->boot_display = 1;
    d->priv = g;
    d->get_modes = ig_get_modes;
    d->set_mode = ig_set_mode;
    if (g->edid_len) { d->read_edid = ig_read_edid; d->caps |= DCAP_EDID; }
    kevent_init(&d->frame_done, 0, 0);
    intel_backlight_init(g);

    g->stage2_off = stage2_setup(g);
    if (!g->stage2_off) {
        d->desc = "Intel integrated graphics (firmware mode, page flipping)";
        d->fb.base = g->draw; d->fb.phys = g->draw_phys;
        d->fb.width = g->w; d->fb.height = g->h; d->fb.stride = g->stride / 4;
        d->fb.rshift = fb->rshift; d->fb.gshift = fb->gshift; d->fb.bshift = fb->bshift;
        memset(g->draw, 0, (size_t)g->stride * g->h);
        d->present = ig_present;
        g->gop_fb = fb->base;
        d->cursor_image = ig_cursor_image;
        d->cursor_move = ig_cursor_move;
        d->caps |= DCAP_PRESENT | DCAP_FB_RAM | DCAP_CURSOR;
        g->cursor_ok = 1;
        irq_setup(g);
        if (g->irq_ok) d->caps |= DCAP_VSYNC;
        klog("gpu", "%s: page flipping on: framebuffers at GGTT %x and %x (system RAM %llx, %llx), cursor plane 64x64 ARGB, %s\n",
             d->name, g->buf_gtt[0], g->buf_gtt[1], g->buf_phys[0], g->buf_phys[1],
             g->irq_ok ? "vblank interrupts" : g->vector < 0 ? "no interrupt vector: flips are polled" : "vblank interrupts did not arrive: flips are polled");
        kthread_create("intel-gpu", watchdog, g);
    } else {
        d->fb = *fb;                                          /* stage 1 only: the GOP framebuffer, scanned out directly */
        klog("gpu", "%s: page flipping off: %s; the firmware framebuffer is used directly\n", d->name, g->stage2_off);
    }
    if (g->bl != BL_NONE) klog("gpu", "%s: backlight %s PWM, period %u, now %d%%\n", d->name, g->bl == BL_LPT ? "BLC_PWM_PCH_CTL1/2" : "BLC_PWM_CTL/FREQ/DUTY",
                               g->bl_period, intel_set_backlight(d, -1));
    pci->driver_data = g;
    if (!g_first) g_first = g;
    display_register(d);
    if (g->edid_len) log_edid_modes(g);
    gpu_log_modes(d);
    return 0;
}

/* ---- shell commands ---------------------------------------------------------------------- */
#ifdef KAPI_SHELL_COMMANDS
static const char *skip_ws(const char *s) { while (s && (*s == ' ' || *s == '\t')) s++; return s; }

static void brightness_cmd(const char *args)
{
    display_t *d = NULL;
    for (int i = 0; i < display_count() && !d; i++) {
        display_t *x = display_get(i);
        if (x && x->set_backlight) d = x;
    }
    if (!d) { kprintf("brightness: no display with a backlight control (a laptop panel on a driver that has one)\n"); return; }
    const char *a = skip_ws(args);
    if (!a || !*a) { kprintf("brightness: %d%% (%s)\n", d->set_backlight(d, -1), d->name); return; }
    int n = 0, digits = 0;
    while (*a >= '0' && *a <= '9' && digits < 4) { n = n * 10 + (*a++ - '0'); digits++; }
    a = skip_ws(a);
    if (!digits || *a || n > 100) { kprintf("usage: brightness [0..100]\n"); return; }
    kprintf("brightness: %d%% (%s)\n", d->set_backlight(d, n), d->name);
}

static void regs_dump(igpu *g)
{
    int p = g->pipe, t = g->trans;
    struct { const char *n; u32 r; } r[] = {
        { "TRANS_CONF", t == TRANS_EDP ? TRANS_CONF_EDP : TRANS_CONF(t) },
        { "TRANS_DDI_FUNC_CTL", t == TRANS_EDP ? TRANS_DDI_FUNC_CTL_EDP : TRANS_DDI_FUNC_CTL(t) },
        { "TRANS_HTOTAL", t == TRANS_EDP ? TRANS_HTOTAL_EDP : TRANS_HTOTAL(t) },
        { "TRANS_VTOTAL", t == TRANS_EDP ? TRANS_VTOTAL_EDP : TRANS_VTOTAL(t) },
        { "PIPESRC", PIPESRC(p) }, { "PIPE_FRMCOUNT", PIPE_FRMCOUNT(p) }, { "DDI_BUF_CTL", DDI_BUF_CTL(g->port) },
        { "PLANE_CTL", PLANE_CTL(p) }, { "PLANE_STRIDE", PLANE_STRIDE(p) }, { "PLANE_SIZE", PLANE_SIZE(p) },
        { "PLANE_SURF", PLANE_SURF(p) }, { "PLANE_SURFLIVE", PLANE_SURFLIVE(p) }, { "PLANE_OFFSET", PLANE_OFFSET(p) },
        { "PLANE_BUF_CFG", PLANE_BUF_CFG(p) }, { "PLANE_WM_0", PLANE_WM(p, 0) }, { "PLANE_WM_1", PLANE_WM(p, 1) },
        { "CUR_CTL", CUR_CTL(p) }, { "CUR_BASE", CUR_BASE(p) }, { "CUR_POS", CUR_POS(p) }, { "CUR_BUF_CFG", CUR_BUF_CFG(p) },
        { "CUR_WM_0", CUR_WM(p, 0) }, { "DE_MASTER_IRQ", DE_MASTER_IRQ }, { "DE_PIPE_IMR", DE_PIPE_IMR(p) },
        { "DE_PIPE_IER", DE_PIPE_IER(p) }, { "DE_PIPE_IIR", DE_PIPE_IIR(p) }, { "PP_STATUS", PP_STATUS }, { "PP_CONTROL", PP_CONTROL },
        { "BLC_PWM_CTL1", BLC_PWM_PCH_CTL1 }, { "BLC_PWM_CTL2/FREQ", BLC_PWM_PCH_CTL2 }, { "BLC_PWM_DUTY", BLC_PWM_DUTY },
        { "GMBUS2", GMBUS2 }, { "DP_AUX_CTL", DP_AUX_CTL(g->port) },
    };
    for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++)
        kprintf("  %-20s %06x = %08x\n", r[i].n, r[i].r, ig_rd(g, r[i].r));
    if (g->dver >= 11) kprintf("  %-20s %06x = %08x\n", "GFX_MSTR_IRQ", GFX_MSTR_IRQ, ig_rd(g, GFX_MSTR_IRQ));
    kprintf("  GGTT[%x] = %llx (plane 1 surface)\n", g->gop_surf >> 12, ig_gtt_rd(g, g->gop_surf >> 12));
}

static void intelgpu_cmd(const char *args)
{
    igpu *g = g_first;
    if (!g) { kprintf("intelgpu: no Intel GPU driven (none found, or refused: see the [gpu] lines of the boot log)\n"); return; }
    const char *a = skip_ws(args);
    display_t *d = &g->d;
    kprintf("%s: Intel %s, display version %d, PCH %s, PCI 8086:%04x\n", d->name, g->plat->name, g->dver, intel_pch_name(g->pch), g->pci->device_id);
    kprintf("  pipe %s, transcoder %s, DDI %s %s, %ux%u@%u, htotal %u vtotal %u\n", pipe_name(g->pipe), pipe_name(g->trans),
            port_name(g->port), out_name(g->out), g->w, g->h, g->refresh, g->htotal, g->vtotal);
    kprintf("  GOP surface GGTT %x -> %llx; plane 1 now at %x (%s)\n", g->gop_surf, g->gop_page,
            ig_rd(g, PLANE_SURFLIVE(g->pipe)) & ~0xFFFu, g->ours ? "our framebuffers" : "the GOP framebuffer");
    if (g->stage2_off) kprintf("  page flipping: off (%s)\n", g->stage2_off);
    else if (g->off) kprintf("  page flipping: off (intelgpu off): presents copied into the GOP framebuffer\n");
    else kprintf("  page flipping: %llu flips, %llu timeouts, %llu us waited; vblank interrupts %s, %llu vblanks, %llu interrupts (%llu foreign)\n",
                 g->flips, g->flip_timeouts, g->flip_waits_us, g->irq_ok ? "on" : "off (polled)", g->vblanks, g->irqs, g->foreign_irqs);
    kprintf("  cursor plane: %s\n", g->cursor_ok ? (g->cursor_on ? "shown" : "ready") : g->cursor_off ? g->cursor_off : "off");
    intel_backlight_report(g);
    kprintf("  EDID: %s, %d bytes", g->edid_src ? g->edid_src : "none", g->edid_len);
    if (g->dpcd_ok) kprintf("; DPCD %u.%u, %u Mbps/lane x%u", g->dpcd[0] >> 4, g->dpcd[0] & 15, g->dpcd[1] * 270, g->dpcd[2] & 0x1F);
    kprintf("\n");
    if (g->edid_len) log_edid_modes(g);
    if (a && a[0] == 'r') regs_dump(g);
    else if (a && a[0] == 'o' && a[1] == 'f' && !g->stage2_off) {
        give_back(g);
        g->off = 1;
        g->cursor_ok = 0;
        d->caps &= ~(DCAP_CURSOR | DCAP_VSYNC);
        kprintf("  flips, cursor plane and vsync off: presents are copied into the GOP framebuffer (start the desktop again to use a software pointer)\n");
    } else if (a && a[0] == 'o' && a[1] == 'n' && !g->stage2_off && g->off) {
        g->off = 0;
        g->cursor_ok = !g->cursor_off;
        d->caps |= (g->cursor_ok ? DCAP_CURSOR : 0) | (g->irq_ok ? DCAP_VSYNC : 0);
        kprintf("  flips on again\n");
    } else kprintf("  (intelgpu regs: register dump for bug reports; intelgpu off|on: page flipping off/on)\n");
}
#endif

static int ig_init(void)
{
#ifdef KAPI_SHELL_COMMANDS
    kapi_shell_command("brightness", "laptop panel brightness: brightness [0..100]", brightness_cmd);
    kapi_shell_command("intelgpu", "Intel graphics driver: intelgpu [regs|off|on]", intelgpu_cmd);
#endif
    return 0;
}

static driver_t intel_driver = { "intel-gpu", ig_init, ig_probe };
KAPI_DRIVER(intel_driver);
#ifdef INTEL_HOST_TEST
driver_t *intel_host_driver(void) { return &intel_driver; }
void intel_host_reset(void) { g_first = NULL; n_intel = 0; }
#endif
