/*
 * fake_hw.c - register-level fake of Intel display hardware as the UEFI GOP
 * leaves it, and the kernel services the driver uses. See fake_hw.h.
 *
 * Register offsets here are written down independently of the driver's
 * header (from the PRMs / i915_reg.h), so a wrong offset in the driver
 * shows up as a violation ("write to a register it must not touch") or a
 * failed check, not as two copies of the same mistake agreeing.
 */
#include "fake_hw.h"

/* ---- register map (display versions 9-13) ---------------------------------------------- */
#define R_TRANS_CONF(t)   (0x70008u + (t) * 0x1000u)
#define R_TRANS_CONF_EDP  0x7F008u
#define R_DDI_FUNC(t)     (0x60400u + (t) * 0x1000u)
#define R_DDI_FUNC_EDP    0x6F400u
#define R_HTOTAL(t)       (0x60000u + (t) * 0x1000u)
#define R_VTOTAL(t)       (0x6000Cu + (t) * 0x1000u)
#define R_HTOTAL_EDP      0x6F000u
#define R_VTOTAL_EDP      0x6F00Cu
#define R_PIPESRC(p)      (0x6001Cu + (p) * 0x1000u)
#define R_FRMCOUNT(p)     (0x70040u + (p) * 0x1000u)
#define R_DDI_BUF(port)   (0x64000u + (port) * 0x100u)
#define R_PLANE_CTL(p)    (0x70180u + (p) * 0x1000u)
#define R_PLANE_STRIDE(p) (0x70188u + (p) * 0x1000u)
#define R_PLANE_SIZE(p)   (0x70190u + (p) * 0x1000u)
#define R_PLANE_SURF(p)   (0x7019Cu + (p) * 0x1000u)
#define R_PLANE_OFFSET(p) (0x701A4u + (p) * 0x1000u)
#define R_SURFLIVE(p)     (0x701ACu + (p) * 0x1000u)
#define R_PLANE_WM(p, l)  (0x70240u + (p) * 0x1000u + (l) * 4u)
#define R_PLANE_WMT(p)    (0x70268u + (p) * 0x1000u)
#define R_PLANE_BUF(p)    (0x7027Cu + (p) * 0x1000u)
#define R_PLANE_SAGV(p)   (0x70258u + (p) * 0x1000u)
#define R_PLANE_SAGVT(p)  (0x7025Cu + (p) * 0x1000u)
#define R_CUR_SAGV(p)     (0x70158u + (p) * 0x1000u)
#define R_CUR_SAGVT(p)    (0x7015Cu + (p) * 0x1000u)
#define R_CUR_CTL(p)      (0x70080u + (p) * 0x1000u)
#define R_CUR_BASE(p)     (0x70084u + (p) * 0x1000u)
#define R_CUR_POS(p)      (0x70088u + (p) * 0x1000u)
#define R_CUR_WM(p, l)    (0x70140u + (p) * 0x1000u + (l) * 4u)
#define R_CUR_WMT(p)      (0x70168u + (p) * 0x1000u)
#define R_CUR_BUF(p)      (0x7017Cu + (p) * 0x1000u)
#define R_DE_MASTER       0x44200u
#define R_GFX_MSTR        0x190010u
#define R_PIPE_IMR(p)     (0x44404u + (p) * 0x10u)
#define R_PIPE_IIR(p)     (0x44408u + (p) * 0x10u)
#define R_PIPE_IER(p)     (0x4440Cu + (p) * 0x10u)
#define R_FLSH            0x101008u
#define R_DSPCLK_GATE     0xC2020u
#define R_GMBUS0          0xC5100u
#define R_GMBUS1          0xC5104u
#define R_GMBUS2          0xC5108u
#define R_GMBUS3          0xC510Cu
#define R_PP_STATUS       0xC7200u
#define R_BLC1            0xC8250u
#define R_BLC2            0xC8254u
#define R_BLC_DUTY        0xC8258u
#define R_AUX_CTL(c)      (0x64010u + (c) * 0x100u)
#define R_AUX_DATA(c, i)  (0x64014u + (c) * 0x100u + (i) * 4u)

#define REGS_SIZE   0x200000u
#define GSM_ENTRIES (8u << 20) / 8u
#define APER_PHYS   0xC0000000ull
#define APER_SIZE   0x10000000ull
#define STOLEN_SIZE (32u << 20)
#define VBLANK_US   16667ull
#define FB_W 1920
#define FB_H 1080
#define FB_STRIDE (FB_W * 4)

static const fake_scenario *S;
static u32 *regs;
static u64 *gsm;
static u32 *gsm_seq, wseq, flush_seq;
static u8 *stolen;
static u64 now_us, next_vbl;
u64 fake_mmio_reads, fake_mmio_writes, fake_gtt_writes;
int fake_violations;
char fake_violation_text[4096];
static int vt_len;
u64 fake_vblanks, fake_irqs_delivered, fake_surf_writes, fake_cur_base_writes, fake_latches;
int fake_console_owns_screen;
int fake_live_writes_ok;                 /* direct scanout on purpose (stage 1, "intelgpu off") */
char fake_log[65536];
int fake_log_len;
const char *fake_fixture_dir = "edid";

static int plane_armed, cur_armed;
static u32 live_surf, live_buf, live_cur_ctl, live_cur_base, live_cur_pos, live_cur_buf;
static u64 live_sum;
static int live_sum_ok;
static irq_handler_t irq_fn;
static void *irq_ctx;
static int irq_off, in_irq;
static u8 edid[256];
static int edid_len;
static int gm_pin, gm_off, gm_left, gm_wait;
static u32 gm_status;
static int gm_txn, aux_txn, aux_defers, aux_off, deferred_once;
static u8 dpcd[32] = { 0x12, 0x14, 0x84, 0x01, 0x01, 0x00, 0x01, 0x80, 0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00 };

static void violation(const char *fmt, ...)
{
    fake_violations++;
    if (vt_len > (int)sizeof fake_violation_text - 200) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vt_len += vsnprintf(fake_violation_text + vt_len, sizeof fake_violation_text - vt_len, fmt, ap);
    __builtin_va_end(ap);
    vt_len += snprintf(fake_violation_text + vt_len, sizeof fake_violation_text - vt_len, "; ");
}

static void loga(const char *fmt, __builtin_va_list ap)
{
    if (fake_log_len > (int)sizeof fake_log - 1024) fake_log_len = 0;
    fake_log_len += vsnprintf(fake_log + fake_log_len, sizeof fake_log - fake_log_len, fmt, ap);
}

/* ---- the GGTT and what the plane shows ------------------------------------------------- */
static u8 *gtt_ptr(u64 gtt_addr)
{
    u32 i = (u32)(gtt_addr >> 12);
    if (i >= GSM_ENTRIES || !(gsm[i] & 1)) return NULL;
    return (u8 *)(uintptr_t)(gsm[i] & 0x0000FFFFFFFFF000ull) + (gtt_addr & 0xFFF);
}

static u8 rowbuf[FB_STRIDE];
const u8 *fake_scanout_pixel_row(int y)
{
    u64 a = live_surf + (u64)y * FB_STRIDE;
    for (int x = 0; x < FB_STRIDE; ) {
        u8 *p = gtt_ptr(a + x);
        int n = (int)(4096 - ((a + x) & 0xFFF));
        if (n > FB_STRIDE - x) n = FB_STRIDE - x;
        if (!p) { memset(rowbuf + x, 0xEE, (size_t)n); }
        else memcpy(rowbuf + x, p, (size_t)n);
        x += n;
    }
    return rowbuf;
}

static u64 checksum_live(void)
{
    u64 s = 0;
    for (int y = 0; y < FB_H; y += 1) {
        u64 a = live_surf + (u64)y * FB_STRIDE;
        for (int x = (y % 8) * 4; x < FB_STRIDE; x += 64) {
            u8 *p = gtt_ptr(a + x);
            s = s * 31 + (p ? *(u32 *)p : 0xDEAD);
        }
    }
    return s;
}

static u32 curimg[64 * 64];
const u32 *fake_cursor_image(void)
{
    if (!(live_cur_ctl & 0x27)) return NULL;
    for (int i = 0; i < 64 * 64; i++) {
        u8 *p = gtt_ptr(live_cur_base + (u64)i * 4);
        curimg[i] = p ? *(u32 *)p : 0xDEADBEEF;
    }
    return curimg;
}

/* ---- vblank, latching, interrupts ------------------------------------------------------ */
static int fpipe(void) { return S->pipe; }

static int foreign(void) { return S->foreign_storm; }

static u32 pipe_pending(void) { return regs[R_PIPE_IIR(fpipe()) / 4] & regs[R_PIPE_IER(fpipe()) / 4]; }

static void maybe_irq(void);
/* the render engine (fake_gt.c), linked only into the tests of intel_gt.c; without it any access to its registers is a violation */
int  fake_gt_owns(u32 reg) __attribute__((weak));
u32  fake_gt_rd(u32 reg) __attribute__((weak));
void fake_gt_wr(u32 reg, u32 v) __attribute__((weak));
int  fake_gt_irq(void) __attribute__((weak));
void fake_gt_tick(u64 now) __attribute__((weak));
static int gt_irq(void) { return fake_gt_irq && fake_gt_irq(); }
void fake_violation(const char *what, u32 v) { violation("%s %x", what, v); }
void fake_maybe_irq(void) { maybe_irq(); }
u8 *fake_gtt_ptr(u64 a) { return gtt_ptr(a); }

static int irq_condition(void)
{
    u32 pend = pipe_pending();
    if (S->dver < 11) return (regs[R_DE_MASTER / 4] & 0x80000000u) && (pend || foreign() || gt_irq());
    return (regs[R_GFX_MSTR / 4] & 0x80000000u) && (((regs[R_DE_MASTER / 4] & 0x80000000u) && pend) || foreign());
}

static void maybe_irq(void)
{
    if (!irq_fn || irq_off || in_irq) return;
    for (int k = 0; k < 6000 && irq_condition(); k++) {
        in_irq = 1;
        fake_irqs_delivered++;
        irq_fn(0x40, irq_ctx);
        in_irq = 0;
    }
}

static void ranges_check(void)
{
    if (!(live_cur_ctl & 0x27)) return;
    u32 m = S->dver >= 12 ? 0xFFF : S->dver == 11 ? 0x7FF : 0x3FF;
    u32 cs = live_cur_buf & m, ce = (live_cur_buf >> 16) & m, ps = live_buf & m, pe = (live_buf >> 16) & m;
    if (!live_cur_buf || ce < cs) violation("cursor plane on without DDB blocks (CUR_BUF_CFG %x)", live_cur_buf);
    else if (cs <= pe && ps <= ce) violation("cursor DDB %u-%u overlaps plane 1's %u-%u", cs, ce, ps, pe);
    if (!(regs[R_CUR_WM(fpipe(), 0) / 4] & 0x80000000u)) violation("cursor on without a level 0 watermark");
    u32 bm = S->dver >= 12 ? 0xFFF : 0x7FF, psize = pe - ps + 1;
    for (int l = 0; l < 9; l++) {                      /* (display 13: levels 6/7 offsets are the SAGV watermarks) */
        u32 r = l < 8 ? R_PLANE_WM(fpipe(), l) : R_PLANE_WMT(fpipe());
        u32 w = regs[r / 4];
        if ((w & 0x80000000u) && (w & bm) >= psize) violation("plane watermark %x (%u blocks) does not fit its %u-block DDB", r, w & bm, psize);
    }
    if (S->dver >= 13 && !(regs[R_CUR_SAGV(fpipe()) / 4] & 0x80000000u)) violation("display 13: cursor without a SAGV watermark");
}

static void vblank(void)
{
    fake_vblanks++;
    int p = fpipe();
    if (S->no_pipe) return;
    regs[R_FRMCOUNT(p) / 4]++;
    if (live_sum_ok && fake_live_writes_ok) live_sum = checksum_live();
    else if (live_sum_ok && checksum_live() != live_sum)
        violation("the scanned-out buffer (GGTT %x) changed while on screen", live_surf);
    if (plane_armed) {
        live_surf = regs[R_PLANE_SURF(p) / 4] & ~0xFFFu;
        live_buf = regs[R_PLANE_BUF(p) / 4];
        regs[R_SURFLIVE(p) / 4] = regs[R_PLANE_SURF(p) / 4];
        plane_armed = 0;
        fake_latches++;
        live_sum = checksum_live();
        live_sum_ok = 1;
    }
    if (cur_armed) {
        live_cur_ctl = regs[R_CUR_CTL(p) / 4];
        live_cur_base = regs[R_CUR_BASE(p) / 4];
        live_cur_pos = regs[R_CUR_POS(p) / 4];
        live_cur_buf = regs[R_CUR_BUF(p) / 4];
        cur_armed = 0;
    }
    ranges_check();
    if (!(regs[R_PIPE_IMR(p) / 4] & 1)) regs[R_PIPE_IIR(p) / 4] |= 1;
    maybe_irq();
}

void fake_advance_us(u64 us)
{
    u64 target = now_us + us;
    if (fake_gt_tick) fake_gt_tick(target);
    while (next_vbl <= target) {
        now_us = next_vbl;
        next_vbl += VBLANK_US;
        vblank();
    }
    if (target > now_us) now_us = target;
}
u64 fake_now_us(void) { return now_us; }

/* ---- GMBUS ------------------------------------------------------------------------------ */
static int pch_needs_gate(void)
{
    u16 t = S->pch_devid & 0xFF80;
    return t == 0xA100 || t == 0x9D00 || t == 0xA280 || t == 0xA380 || t == 0xA300 || t == 0x9D80 || t == 0x0280 || t == 0x0680;
}

static void gmbus1_write(u32 v)
{
    if (v & 0x80000000u) { gm_status = 0; gm_left = 0; return; }       /* SW_CLR_INT */
    if (!(v & 0x40000000u)) return;                                    /* SW_RDY */
    u32 cyc = (v >> 25) & 7;
    if (cyc & 4) { gm_status = 0; gm_txn++; return; }                   /* STOP */
    if (pch_needs_gate() && !(regs[R_DSPCLK_GATE / 4] & 0x80000000u)) violation("GMBUS used with the GMBUS unit clock-gated (SPT/KBP/CNP)");
    u32 addr = (v >> 1) & 0x7F, rd = v & 1, cnt = (v >> 16) & 0x1FF, idx = (v >> 8) & 0xFF;
    if (gm_pin == S->gmbus_pin && addr == 0x50 && rd && edid_len) {
        if (cyc & 2) gm_off = (int)idx;
        gm_left = (int)cnt;
        gm_wait = (cyc & 1) != 0;
        gm_status = (1u << 11) | (1u << 9) | (1u << 15);
    } else gm_status = (1u << 10) | (1u << 9);                          /* NAK */
}

static u32 gmbus3_read(void)
{
    if (!(gm_status & (1u << 11))) { violation("GMBUS3 read without HW_RDY"); return 0; }
    u32 v = 0;
    for (int k = 0; k < 4; k++) v |= (u32)(gm_off + k < 256 ? edid[gm_off + k] : 0) << (8 * k);
    gm_off += 4;
    gm_left -= 4;
    gm_status = gm_left > 0 ? (1u << 11) | (1u << 9) | (1u << 15) : (gm_wait ? (1u << 14) : 0) | (1u << 9) | (1u << 15);
    return v;
}

/* ---- DP AUX ----------------------------------------------------------------------------- */
static void aux_reply(int ch, const u8 *r, int n)
{
    for (int i = 0; i < 5; i++) {
        u32 v = 0;
        for (int k = 0; k < 4; k++) v |= (u32)(i * 4 + k < n ? r[i * 4 + k] : 0) << (24 - 8 * k);
        regs[R_AUX_DATA(ch, i) / 4] = v;
    }
    regs[R_AUX_CTL(ch) / 4] = (1u << 30) | (u32)n << 20;
}

static void aux_ctl_write(int ch, u32 v)
{
    u32 r = R_AUX_CTL(ch) / 4;
    if (!(v & 0x80000000u)) { regs[r] &= ~(v & ((1u << 30) | (1u << 28) | (1u << 25))); return; }
    if ((v & 0x1F) != 31 || ((v >> 5) & 0x1F) != 17) violation("AUX sync pulse fields %x (Skylake+ wants 32 and 18)", v & 0x3FF);
    int n = (int)((v >> 20) & 0x1F);
    u8 b[20];
    for (int i = 0; i < 20; i++) b[i] = (u8)(regs[R_AUX_DATA(ch, i / 4) / 4] >> (24 - 8 * (i % 4)));
    aux_txn++;
    if (ch != S->aux_ch || !edid_len) { regs[r] = (1u << 30) | (1u << 28); return; }    /* nobody answers: time-out */
    u8 rep[20] = { 0 };
    u8 cmd = b[0] >> 4;
    if (cmd == 9) {                                                     /* native read */
        u32 a = (u32)(b[0] & 15) << 16 | b[1] << 8 | b[2];
        int len = b[3] + 1;
        for (int i = 0; i < len; i++) rep[1 + i] = a + i < sizeof dpcd ? dpcd[a + i] : 0;
        aux_reply(ch, rep, 1 + len);
        return;
    }
    if (cmd & 8) { rep[0] = 0x10; aux_reply(ch, rep, 1); return; }    /* native write: NACK */
    if (b[2] != 0x50) { rep[0] = 0x40; aux_reply(ch, rep, 1); return; }   /* I2C NACK */
    if (n == 3) { aux_reply(ch, rep, 1); return; }                     /* address only (start/stop) */
    int len = b[3] + 1;
    if ((cmd & 3) == 0) {                                               /* I2C write: the offset */
        if (len != 1 || n != 5) violation("I2C-over-AUX offset write of %d bytes", len);
        aux_off = b[4];
        aux_reply(ch, rep, 1);
        return;
    }
    if (!deferred_once) { deferred_once = 1; aux_defers++; rep[0] = 0x80; aux_reply(ch, rep, 1); return; }  /* I2C DEFER once */
    if (len > 16) { violation("I2C-over-AUX read of %d bytes", len); len = 16; }
    for (int i = 0; i < len; i++) rep[1 + i] = aux_off + i < 256 ? edid[aux_off + i] : 0;
    aux_off += len;
    aux_reply(ch, rep, 1 + len);
}

/* ---- MMIO ------------------------------------------------------------------------------- */
static int write_allowed(u32 reg)
{
    int p = fpipe();
    if (reg == R_PLANE_SURF(p) || reg == R_PLANE_BUF(p) || reg == R_PLANE_WMT(p)) return 1;
    for (int l = 0; l < 8; l++) if (reg == R_PLANE_WM(p, l) || reg == R_CUR_WM(p, l)) return 1;
    if (reg == R_CUR_CTL(p) || reg == R_CUR_BASE(p) || reg == R_CUR_POS(p) || reg == R_CUR_WMT(p) || reg == R_CUR_BUF(p)) return 1;
    if (reg == R_DE_MASTER || reg == R_PIPE_IMR(p) || reg == R_PIPE_IIR(p) || reg == R_PIPE_IER(p) || reg == R_FLSH) return 1;
    if (S->dver >= 13 && (reg == R_PLANE_SAGV(p) || reg == R_PLANE_SAGVT(p) || reg == R_CUR_SAGV(p) || reg == R_CUR_SAGVT(p))) return 1;
    if (reg == R_GFX_MSTR && S->dver >= 11) return 1;
    if ((reg == R_GMBUS0 || reg == R_GMBUS1) && S->ddi_mode <= F_OUT_DVI && !S->edp_trans) return 1;
    if (reg == R_DSPCLK_GATE && pch_needs_gate() && S->ddi_mode <= F_OUT_DVI && !S->edp_trans) return 1;
    if (S->ddi_mode == F_OUT_DP || S->edp_trans)
        for (int i = 0; i < 6; i++) if (reg == R_AUX_CTL(S->aux_ch) + 4u * i) return 1;
    if (S->bl == F_BL_LPT && reg == R_BLC2) return 1;
    if (S->bl == F_BL_CNP && reg == R_BLC_DUTY) return 1;
    return 0;
}

u32 fake_mmio_rd(u32 reg)
{
    fake_mmio_reads++;
    if (S->expect == 3) violation("MMIO read %x on hardware the driver must refuse", reg);
    fake_advance_us(1);
    if (fake_gt_owns && fake_gt_owns(reg)) return fake_gt_rd(reg);
    if (reg >= REGS_SIZE || (reg & 3)) { violation("MMIO read of bad offset %x", reg); return 0; }
    int p = fpipe();
    if (reg == R_DE_MASTER) {
        u32 v = regs[reg / 4] & 0x80000000u;
        if (pipe_pending()) v |= 1u << (16 + p);
        if (S->dver < 11 && gt_irq()) v |= 1;
        if (S->dver < 11 && foreign()) v |= 1;                              /* a GT interrupt we do not handle */
        return v;
    }
    if (reg == R_GFX_MSTR && S->dver >= 11) {
        u32 v = regs[reg / 4] & 0x80000000u;
        if ((regs[R_DE_MASTER / 4] & 0x80000000u) && pipe_pending()) v |= 1u << 16;
        if (foreign()) v |= 1;
        return v;
    }
    if (reg == R_GMBUS2) return gm_status;
    if (reg == R_GMBUS3) return gmbus3_read();
    return regs[reg / 4];
}

static int surface_flushed(u32 surf, u64 bytes)
{
    for (u64 o = 0; o < bytes; o += 4096) {
        u32 i = (u32)((surf + o) >> 12);
        if (i < GSM_ENTRIES && gsm_seq[i] > flush_seq) return 0;
    }
    return 1;
}

void fake_mmio_wr(u32 reg, u32 v)
{
    fake_mmio_writes++;
    if (fake_gt_owns && fake_gt_owns(reg)) { fake_advance_us(1); fake_gt_wr(reg, v); return; }
    if (S->expect >= 2) violation("MMIO write %x = %x on hardware the driver must leave alone", reg, v);
    else if (S->expect == 1 && !(reg == R_GMBUS0 || reg == R_GMBUS1 || reg == R_DSPCLK_GATE || (reg >= R_AUX_CTL(0) && reg < R_AUX_CTL(9)) ||
                                 reg == R_BLC2 || reg == R_BLC_DUTY))
        violation("stage 1 only, yet MMIO write %x = %x", reg, v);
    if (!write_allowed(reg)) violation("write to register %x = %x that the driver must not touch", reg, v);
    fake_advance_us(1);
    if (reg >= REGS_SIZE || (reg & 3)) { violation("MMIO write to bad offset %x", reg); return; }
    int p = fpipe();
    if (reg == R_PIPE_IIR(p)) { regs[reg / 4] &= ~v; maybe_irq(); return; }
    if (reg == R_PLANE_SURF(p)) {
        if (plane_armed) violation("PLANE_SURF written (%x) while the previous write (%x) was not latched by a vblank yet", v, regs[reg / 4]);
        if (!surface_flushed(v & ~0xFFFu, (u64)FB_STRIDE * FB_H)) violation("PLANE_SURF %x points at GGTT entries written but not flushed", v);
        for (u64 o = 0; o < (u64)FB_STRIDE * FB_H; o += 4096)
            if (!gtt_ptr((v & ~0xFFFu) + o)) { violation("PLANE_SURF %x: GGTT page %llx not present", v, (unsigned long long)o); break; }
        regs[reg / 4] = v;
        plane_armed = 1;
        fake_surf_writes++;
        return;
    }
    if (reg == R_CUR_BASE(p)) {
        if (v & 0xFFF) violation("CUR_BASE %x not 4 KB aligned", v);
        if ((regs[R_CUR_CTL(p) / 4] & 0x27) && !surface_flushed(v, 16384)) violation("CUR_BASE %x: GGTT not flushed", v);
        regs[reg / 4] = v;
        cur_armed = 1;
        fake_cur_base_writes++;
        return;
    }
    if (reg == R_FLSH) { flush_seq = wseq; regs[reg / 4] = v; return; }
    if (reg == R_GMBUS0) { gm_pin = (int)(v & 0x1F); regs[reg / 4] = v; return; }
    if (reg == R_GMBUS1) { regs[reg / 4] = v; gmbus1_write(v); return; }
    for (int c = 0; c < 9; c++) if (reg == R_AUX_CTL(c)) { aux_ctl_write(c, v); return; }
    regs[reg / 4] = v;
    if (reg == R_DE_MASTER || reg == R_GFX_MSTR || reg == R_PIPE_IMR(p) || reg == R_PIPE_IER(p)) maybe_irq();
}

u64 fake_gtt_rd(u32 i)
{
    fake_mmio_reads++;
    if (S->expect == 3) violation("GGTT read on hardware the driver must refuse");
    if (i >= GSM_ENTRIES) { violation("GGTT read beyond the GSM (%x)", i); return 0; }
    return gsm[i];
}

void fake_gtt_wr(u32 i, u64 v)
{
    fake_gtt_writes++;
    if (S->expect >= 1) violation("GGTT write without page flipping");
    if (i >= GSM_ENTRIES) { violation("GGTT write beyond the GSM (%x)", i); return; }
    u64 gop_lo = (u64)(uintptr_t)stolen, gop_hi = gop_lo + (u64)FB_STRIDE * FB_H;
    if (i < (u32)((u64)FB_STRIDE * FB_H / 4096 + 1)) violation("GGTT entry %x of the firmware framebuffer overwritten", i);
    (void)gop_hi;
    gsm[i] = v;
    gsm_seq[i] = ++wseq;
}

u32 fake_regs_raw(u32 reg) { return regs[reg / 4]; }
void fake_set_reg(u32 reg, u32 v) { regs[reg / 4] = v; }
u32 fake_live_surf(void) { return live_surf; }
u32 fake_live_cur_ctl(void) { return live_cur_ctl; }
u32 fake_live_cur_pos(void) { return live_cur_pos; }
u32 fake_live_cur_buf_cfg(void) { return live_cur_buf; }
u32 fake_live_plane_buf_cfg(void) { return live_buf; }
u8 *fake_stolen(void) { return stolen; }
int fake_gmbus_transactions(void) { return gm_txn; }
int fake_aux_transactions(void) { return aux_txn; }
int fake_aux_defers(void) { return aux_defers; }

int fake_load_hex(const char *name, u8 *buf, int max)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", fake_fixture_dir, name);
    FILE *f = fopen(path, "r");
    if (!f) { printf("cannot open %s\n", path); exit(2); }
    int n = 0, c, hi = -1, comment = 0;
    while ((c = fgetc(f)) >= 0) {
        if (c == '\n') { comment = 0; continue; }
        if (comment) continue;
        if (c == '#') { comment = 1; continue; }
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) continue;
        if (hi < 0) hi = d;
        else { if (n < max) buf[n++] = (u8)(hi << 4 | d); hi = -1; }
    }
    fclose(f);
    return n;
}

/* ---- PCI -------------------------------------------------------------------------------- */
static pci_dev_t gpu_dev, pch_dev;
static u8 gpu_cfg[256], pch_cfg[256];
static int npci;

static u8 *cfg_of(pci_dev_t *d) { return d == &gpu_dev ? gpu_cfg : pch_cfg; }
pci_dev_t *fake_gpu_pci(void) { return &gpu_dev; }
int pci_count(void) { return npci; }
pci_dev_t *pci_get(int i) { return i == 0 ? &gpu_dev : i == 1 && npci > 1 ? &pch_dev : NULL; }
u8  pci_read8(pci_dev_t *d, u16 o) { return cfg_of(d)[o]; }
u16 pci_read16(pci_dev_t *d, u16 o) { u8 *c = cfg_of(d); return (u16)(c[o] | c[o + 1] << 8); }
u32 pci_read32(pci_dev_t *d, u16 o) { return (u32)pci_read16(d, o) | (u32)pci_read16(d, (u16)(o + 2)) << 16; }
void pci_write8(pci_dev_t *d, u16 o, u8 v) { cfg_of(d)[o] = v; }
void pci_write16(pci_dev_t *d, u16 o, u16 v) { cfg_of(d)[o] = (u8)v; cfg_of(d)[o + 1] = (u8)(v >> 8); }
void pci_write32(pci_dev_t *d, u16 o, u32 v) { pci_write16(d, o, (u16)v); pci_write16(d, (u16)(o + 2), (u16)(v >> 16)); }
void pci_enable(pci_dev_t *d, int bm)
{
    if (S->expect >= 2 && d == &gpu_dev) violation("pci_enable on refused hardware");
    pci_write16(d, 4, (u16)(pci_read16(d, 4) | 3 | (bm ? 4 : 0)));
}
int pci_find_cap(pci_dev_t *d, u8 id) { (void)d; return id == 5 ? 0xAC : 0; }
void *pci_map_bar(pci_dev_t *d, int bar)
{
    if (S->expect == 3) violation("BAR%d mapped on refused hardware", bar);
    return d->bar[bar] ? (void *)(uintptr_t)0x1000 : NULL;      /* never dereferenced: ig_rd/ig_wr go to the fake */
}
int irq_alloc_vector(void) { return 0x40; }
int irq_register(int v, irq_handler_t h, void *c) { (void)v; irq_fn = h; irq_ctx = c; return 0; }
int pci_enable_msi(pci_dev_t *d, int v) { (void)d; (void)v; return 0; }
int irq_register_pci(pci_dev_t *d, irq_handler_t h, void *ctx)
{
    (void)d;
    if (S->no_msi) return -1;
    irq_fn = h; irq_ctx = ctx;
    return 0x40;
}

/* ---- the firmware's state --------------------------------------------------------------- */
static fb_info_t fbi;
const fb_info_t *fb_get(void) { return &fbi; }

void fake_setup(const fake_scenario *s)
{
    S = s;
    if (!regs) {
        regs = calloc(REGS_SIZE / 4, 4);
        gsm = calloc(GSM_ENTRIES, 8);
        gsm_seq = calloc(GSM_ENTRIES, 4);
        stolen = aligned_alloc(4096, STOLEN_SIZE);
    }
    memset(regs, 0, REGS_SIZE);
    memset(gsm, 0, GSM_ENTRIES * 8ull);
    memset(gsm_seq, 0, GSM_ENTRIES * 4ull);
    wseq = flush_seq = 0;
    now_us = 1000000; next_vbl = now_us + 5000;
    fake_mmio_reads = fake_mmio_writes = fake_gtt_writes = 0;
    fake_violations = 0; vt_len = 0; fake_violation_text[0] = 0;
    fake_vblanks = fake_irqs_delivered = fake_surf_writes = fake_cur_base_writes = fake_latches = 0;
    plane_armed = cur_armed = 0;
    live_cur_ctl = live_cur_base = live_cur_pos = live_cur_buf = 0;
    irq_fn = NULL; irq_ctx = NULL; irq_off = in_irq = 0;
    gm_pin = gm_off = gm_left = gm_wait = 0; gm_status = 0; gm_txn = aux_txn = aux_defers = aux_off = deferred_once = 0;
    fake_console_owns_screen = 1;
    fake_live_writes_ok = 0;
    fake_log_len = 0; fake_log[0] = 0;
    edid_len = s->edid ? fake_load_hex(s->edid, edid, 256) : 0;

    /* stolen memory: the GOP framebuffer at GGTT 0, console text on it */
    for (u32 i = 0; i < STOLEN_SIZE / 4; i++) ((u32 *)stolen)[i] = 0x00102030u + (i % 1920) * 3;
    for (u32 i = 0; i < STOLEN_SIZE / 4096; i++) gsm[i] = ((u64)(uintptr_t)stolen + (u64)i * 4096) | 1;
    if (s->gtt_alias)                                               /* stale entries above the aperture alias the GOP pages */
        for (u32 i = 0; i < 16; i++) gsm[(u32)(APER_SIZE >> 12) + 100 + i] = ((u64)(uintptr_t)stolen + (u64)i * 4096) | 1;
    for (u32 i = 0; i < 64; i++) gsm[(u32)(0x30000000u >> 12) + i] = 0x123456000ull | 1;   /* unrelated stale entries */

    /* PCI */
    memset(&gpu_dev, 0, sizeof gpu_dev); memset(&pch_dev, 0, sizeof pch_dev);
    memset(gpu_cfg, 0, sizeof gpu_cfg); memset(pch_cfg, 0, sizeof pch_cfg);
    gpu_dev.vendor_id = 0x8086; gpu_dev.device_id = s->devid; gpu_dev.class_code = 3; gpu_dev.subclass = 0;
    gpu_dev.bus = s->not_igpu ? 3 : 0; gpu_dev.dev = s->not_igpu ? 0 : 2;
    gpu_dev.bar[0] = 0xF0000000ull; gpu_dev.bar_size[0] = 16u << 20; gpu_dev.bar_flags[0] = PCI_BAR_64;
    gpu_dev.bar[2] = APER_PHYS; gpu_dev.bar_size[2] = APER_SIZE; gpu_dev.bar_flags[2] = PCI_BAR_64 | PCI_BAR_PREFETCH;
    pci_write16(&gpu_dev, 4, 0x0007);
    pci_write16(&gpu_dev, 0x50, (u16)(3 << 6 | 0x02 << 8));      /* GGMS 8 MB, GMS 64 MB */
    pci_write32(&gpu_dev, 0x5C, 0x7B800001);
    npci = 1;
    if (s->pch_devid) {
        npci = 2;
        pch_dev.vendor_id = 0x8086; pch_dev.device_id = s->pch_devid; pch_dev.class_code = 6; pch_dev.subclass = 1;
        pch_dev.dev = 0x1F;
    }

    /* the lit pipe */
    int p = s->pipe;
    if (!s->no_pipe) {
        u32 ddi_mode = (u32)s->ddi_mode << 24;
        if (s->edp_trans) {
            regs[R_TRANS_CONF_EDP / 4] = 0xC0000000u;
            regs[R_DDI_FUNC_EDP / 4] = 0x80000000u | 2u << 24 | (p == 0 ? 0u : (u32)(4 + p)) << 12;
            regs[R_HTOTAL_EDP / 4] = (s->htotal - 1) << 16 | (FB_W - 1);
            regs[R_VTOTAL_EDP / 4] = (s->vtotal - 1) << 16 | (FB_H - 1);
        } else {
            regs[R_TRANS_CONF(p) / 4] = 0xC0000000u;
            regs[R_DDI_FUNC(p) / 4] = 0x80000000u | ddi_mode | (s->dver >= 12 ? (u32)(s->port + 1) << 27 : (u32)s->port << 28);
            regs[R_HTOTAL(p) / 4] = (s->htotal - 1) << 16 | (FB_W - 1);
            regs[R_VTOTAL(p) / 4] = (s->vtotal - 1) << 16 | (FB_H - 1);
        }
        regs[R_DDI_BUF(s->port) / 4] = 0x80000000u;
        regs[R_PIPESRC(p) / 4] = (FB_W - 1) << 16 | (FB_H - 1);
        regs[R_PLANE_CTL(p) / 4] = 0x80000000u | 4u << 24 | (s->tiled ? 1u << 10 : 0);
        regs[R_PLANE_STRIDE(p) / 4] = FB_STRIDE / 64;
        regs[R_PLANE_SIZE(p) / 4] = (FB_H - 1) << 16 | (FB_W - 1);
        regs[R_PLANE_SURF(p) / 4] = 0;
        regs[R_SURFLIVE(p) / 4] = 0;
        u32 end = s->dver == 9 ? 895 : 1023;
        regs[R_PLANE_BUF(p) / 4] = end << 16 | 0;
        static const u32 wmb[8] = { 30, 60, 100, 200, 300, 500, 870, 1000 };
        for (int l = 0; l < 8; l++) regs[R_PLANE_WM(p, l) / 4] = 0x80000000u | (u32)(l + 2) << 14 | wmb[l];
        regs[R_PLANE_WMT(p) / 4] = 0x80000000u | 40;
        if (s->clone) {
            int q = p + 1;
            regs[R_TRANS_CONF(q) / 4] = 0xC0000000u;
            regs[R_DDI_FUNC(q) / 4] = 0x80000000u | (s->dver >= 12 ? 3u << 27 : 2u << 28);
            regs[R_PLANE_CTL(q) / 4] = regs[R_PLANE_CTL(p) / 4];
            regs[R_PLANE_SURF(q) / 4] = 0;
        }
    }
    if (s->panel_on) regs[R_PP_STATUS / 4] = 0x80000008u;
    if (s->bl == F_BL_LPT) {
        regs[R_BLC1 / 4] = 0x80000000u | (s->bl_invert ? 1u << 29 : 0);
        regs[R_BLC2 / 4] = s->bl_period << 16 | s->bl_duty;
    } else if (s->bl == F_BL_CNP) {
        regs[R_BLC1 / 4] = 0x80000000u | (s->bl_invert ? 1u << 29 : 0);
        regs[R_BLC2 / 4] = s->bl_period;
        regs[R_BLC_DUTY / 4] = s->bl_duty;
    }
    live_surf = 0;
    live_buf = regs[R_PLANE_BUF(p) / 4];
    live_sum = checksum_live();
    live_sum_ok = !s->no_pipe;

    fbi.base = stolen;
    fbi.phys = s->fb_dsm_phys ? (u64)(uintptr_t)stolen : APER_PHYS;
    if (s->fb_mismatch) fbi.phys = APER_PHYS + 0x2000000;
    fbi.width = FB_W; fbi.height = FB_H; fbi.stride = FB_W;
    fbi.rshift = 16; fbi.gshift = 8; fbi.bshift = 0;
}

void fake_teardown(void) { S = NULL; }

/* ---- kernel services (kapi.h) ----------------------------------------------------------- */
int kprintf(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    loga(fmt, ap);
    __builtin_va_end(ap);
    return 0;
}
void klog(const char *sub, const char *fmt, ...)
{
    char b[32];
    snprintf(b, sizeof b, "[%s] ", sub);
    kprintf("%s", b);
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    loga(fmt, ap);
    __builtin_va_end(ap);
}
void panic(const char *fmt, ...) { printf("panic: %s\n", fmt); exit(3); for (;;) {} }
int fmt_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    __builtin_va_end(ap);
    return r < (int)n ? r : (int)n - 1;
}
u64 page_alloc(size_t pages)
{
    void *p = aligned_alloc(4096, pages * 4096);
    if (p) memset(p, 0, pages * 4096);
    return (u64)(uintptr_t)p;
}
int  vm_owns(unsigned long long a) __attribute__((weak));
void vm_page_free(unsigned long long a, unsigned long long n) __attribute__((weak));
void page_free(u64 phys, size_t pages) { if (vm_owns && vm_owns(phys)) vm_page_free(phys, pages); else free((void *)(uintptr_t)phys); }
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
void *phys_to_virt(u64 phys) { return (void *)(uintptr_t)phys; }
u64 virt_to_phys(const void *v) { return (u64)(uintptr_t)v; }
static void *map(u64 phys)
{
    if (phys >= APER_PHYS && phys < APER_PHYS + APER_SIZE) return gtt_ptr(phys - APER_PHYS);
    return (void *)(uintptr_t)phys;
}
void *map_mmio(u64 phys, size_t size) { (void)size; return map(phys); }
void *map_mmio_wc(u64 phys, size_t size) { (void)size; return map(phys); }
void spin_lock(spinlock_t *l) { (void)l; }
void spin_unlock(spinlock_t *l) { (void)l; }
u64 spin_lock_irqsave(spinlock_t *l) { (void)l; irq_off++; return 0; }
void spin_unlock_irqrestore(spinlock_t *l, u64 f) { (void)l; (void)f; irq_off--; maybe_irq(); }
u64 tick_ms(void) { return now_us / 1000; }
void sleep_ms(u64 ms) { for (u64 i = 0; i < ms * 10; i++) fake_advance_us(100); }
void udelay(u64 us) { fake_advance_us(us); }
void kevent_init(kevent_t *e, int manual, int sig) { memset(e, 0, sizeof *e); e->type = 1; e->manual_reset = manual; e->signaled = sig; }
void kevent_set(kevent_t *e) { e->signaled = 1; }
void kevent_reset(kevent_t *e) { e->signaled = 0; }
int kevent_wait(kevent_t *e, u64 t)
{
    for (u64 i = 0; i < t * 20 && !e->signaled && S; i++) fake_advance_us(50);
    if (e->signaled) { if (!e->manual_reset) e->signaled = 0; return 0; }
    return 1;
}
/* what intel_gt.c needs besides (the tests of the display part never open the GPU); fake_gt.c has the working ones */
__attribute__((weak)) int  ksyscall_register(u32 nr, ksyscall_fn fn) { (void)nr; (void)fn; return 0; }
__attribute__((weak)) int  kapi_on_thread_exit(kapi_thread_exit_fn fn) { (void)fn; return 0; }
__attribute__((weak)) void *current_process(void) { return NULL; }
__attribute__((weak)) u32  current_pid(void) { return 1; }
__attribute__((weak)) u64  page_alloc_any(size_t n) { return page_alloc(n); }
__attribute__((weak)) size_t mm_total_pages(void) { return 1u << 20; }
__attribute__((weak)) u64  uvm_alloc(void *p, u64 a, u64 s, u32 t, u32 pr, u32 m) { (void)p; (void)a; (void)s; (void)t; (void)pr; (void)m; return 0; }
__attribute__((weak)) int  uvm_free(void *p, u64 a, u64 s, u32 t) { (void)p; (void)a; (void)s; (void)t; return 0; }
__attribute__((weak)) int  uvm_view_set(void *p, u64 v, u64 f, int fl) { (void)p; (void)v; (void)f; (void)fl; return -1; }
__attribute__((weak)) int  cm_kget(const char *p, const char *v, u32 *t, void *b, u32 *s) { (void)p; (void)v; (void)t; (void)b; (void)s; return -1; }
__attribute__((weak)) int  cm_kset(const char *p, const char *v, u32 t, const void *d, u32 s) { (void)p; (void)v; (void)t; (void)d; (void)s; return 0; }
__attribute__((weak)) int  share_find(u32 pid, u64 uva, u64 bytes, u64 *phys) { (void)pid; (void)uva; (void)bytes; (void)phys; return 0; }
__attribute__((weak)) int  user_ok(const void *a, size_t n, int w) { (void)a; (void)n; (void)w; return 1; }
__attribute__((weak)) int  copy_to_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static int nthreads;
int kthread_create(const char *name, void (*fn)(void *), void *arg) { (void)name; (void)fn; (void)arg; return ++nthreads; }
int fake_threads(void) { return nthreads; }
void kthread_yield(void) {}
int con_screen_released(void) { return !fake_console_owns_screen; }

static struct { const char *name; void (*fn)(const char *); } cmds[16];
static int ncmds;
int kapi_shell_command(const char *name, const char *help, void (*fn)(const char *))
{
    (void)help;
    for (int i = 0; i < ncmds; i++) if (!strcmp(cmds[i].name, name)) { cmds[i].fn = fn; return 0; }
    if (ncmds >= 16) return -1;
    cmds[ncmds].name = name; cmds[ncmds].fn = fn; ncmds++;
    return 0;
}
void (*fake_shell_command(const char *name))(const char *)
{
    for (int i = 0; i < ncmds; i++) if (!strcmp(cmds[i].name, name)) return cmds[i].fn;
    return NULL;
}

static display_t *disp[8];
static int ndisp;
int display_register(display_t *d) { disp[ndisp] = d; return ndisp++; }
int display_count(void) { return ndisp; }
display_t *display_get(int i) { return i >= 0 && i < ndisp ? disp[i] : NULL; }
display_t *display_primary(void) { return ndisp ? disp[ndisp - 1] : NULL; }
void display_event(display_t *d, int ev) { (void)ev; kevent_set(&d->frame_done); }
display_t *fake_registered_display(void) { return ndisp ? disp[ndisp - 1] : NULL; }
void fake_forget_displays(void) { ndisp = 0; }
