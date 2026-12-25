/*
 * intel_gpu.h - Intel integrated graphics (display engine), stages 1-2:
 * adopt the firmware's mode, own framebuffers in the GGTT with vblank-
 * synchronised page flips, the cursor plane, the eDP backlight and EDID
 * over GMBUS / DP AUX. See drivers/gpu/README.md "Intel".
 *
 * Register layouts implemented (display versions, i.e. the display engine,
 * not the render engine):
 *   9   Skylake, Kaby Lake, Coffee/Whiskey/Amber Lake, Comet Lake
 *   11  Ice Lake, Elkhart Lake, Jasper Lake
 *   12  Tiger Lake, Rocket Lake, Alder Lake-S, Raptor Lake-S
 *   13  Alder Lake-P/-N, Raptor Lake-P/-U (XE_LPD)
 * Everything else (Broadwell and older, the Atom "Gen9 LP" parts Broxton /
 * Apollo Lake / Gemini Lake, Meteor Lake and Arrow Lake (display 14),
 * Lunar Lake (display 20), discrete DG1 / Arc) is refused before any MMIO
 * access: the GOP framebuffer (gop0) stays in charge.
 *
 * Register offsets are from the Intel graphics PRMs (Vol 2c "Registers")
 * for the generations above and agree with Linux i915 (i915_reg.h).
 */
#ifndef PORTALS_INTEL_GPU_H
#define PORTALS_INTEL_GPU_H

#include "gpu.h"

/* ---- platforms --------------------------------------------------------------------------- */
typedef struct intel_platform {
    const char *name;
    u8  gfx_ver;            /* render engine generation (9, 11, 12) */
    u8  display_ver;        /* display engine version: 9, 11, 12, 13 supported; others refused */
    u8  supported;          /* 0: known but refused (why: note) */
    u8  npipes;
    const char *note;
} intel_platform_t;

/* device id -> platform, NULL if unknown */
const intel_platform_t *intel_lookup(u16 device_id);

/* PCH (south display: GMBUS, backlight PWM, panel power) */
enum { PCH_NONE, PCH_SPT, PCH_KBP, PCH_CNP, PCH_CMP, PCH_ICP, PCH_MCC, PCH_JSP, PCH_TGP, PCH_ADP, PCH_UNKNOWN };
int         intel_pch_type(u16 isa_bridge_device_id);
const char *intel_pch_name(int pch);

/* ---- registers --------------------------------------------------------------------------- */
#define PIPE_STRIDE        0x1000u                 /* pipes/transcoders/planes A, B, C, D */
/* transcoder (A-D) */
#define TRANS_HTOTAL(t)    (0x60000u + (t) * PIPE_STRIDE)
#define TRANS_VTOTAL(t)    (0x6000Cu + (t) * PIPE_STRIDE)
#define PIPESRC(p)         (0x6001Cu + (p) * PIPE_STRIDE)
#define TRANS_DDI_FUNC_CTL(t) (0x60400u + (t) * PIPE_STRIDE)
#define TRANS_CONF(t)      (0x70008u + (t) * PIPE_STRIDE)     /* PIPECONF on display 9-11 */
#define PIPE_FRMCOUNT(p)   (0x70040u + (p) * PIPE_STRIDE)
/* the eDP transcoder of display 9 and 11 */
#define TRANS_EDP          4
#define TRANS_HTOTAL_EDP   0x6F000u
#define TRANS_VTOTAL_EDP   0x6F00Cu
#define TRANS_DDI_FUNC_CTL_EDP 0x6F400u
#define TRANS_CONF_EDP     0x7F008u
#define   TRANS_ENABLE     (1u << 31)
#define   TRANS_STATE      (1u << 30)
#define   DDI_FUNC_ENABLE  (1u << 31)
#define   DDI_MODE(v)      (((v) >> 24) & 7)        /* 0 HDMI, 1 DVI, 2 DP SST, 3 DP MST, 4 FDI */
#define   DDI_EDP_INPUT(v) (((v) >> 12) & 7)        /* 0 A always on, 4 A, 5 B, 6 C */
#define DDI_BUF_CTL(port)  (0x64000u + (port) * 0x100u)
#define   DDI_BUF_ENABLE   (1u << 31)
/* universal plane 1 (the primary plane) */
#define PLANE_CTL(p)       (0x70180u + (p) * PIPE_STRIDE)
#define PLANE_STRIDE(p)    (0x70188u + (p) * PIPE_STRIDE)
#define PLANE_POS(p)       (0x7018Cu + (p) * PIPE_STRIDE)
#define PLANE_SIZE(p)      (0x70190u + (p) * PIPE_STRIDE)
#define PLANE_SURF(p)      (0x7019Cu + (p) * PIPE_STRIDE)
#define PLANE_OFFSET(p)    (0x701A4u + (p) * PIPE_STRIDE)
#define PLANE_SURFLIVE(p)  (0x701ACu + (p) * PIPE_STRIDE)
#define PLANE_WM(p, lvl)   (0x70240u + (p) * PIPE_STRIDE + (lvl) * 4u)
#define PLANE_WM_TRANS(p)  (0x70268u + (p) * PIPE_STRIDE)
#define PLANE_BUF_CFG(p)   (0x7027Cu + (p) * PIPE_STRIDE)
#define PLANE_WM_SAGV(p)   (0x70258u + (p) * PIPE_STRIDE)     /* display 13: SAGV watermark (= level 6's offset) */
#define PLANE_WM_SAGV_TRANS(p) (0x7025Cu + (p) * PIPE_STRIDE)
#define   PLANE_CTL_ENABLE (1u << 31)
#define   PLANE_CTL_ORDER_RGBX (1u << 20)
#define   PLANE_CTL_TILED(v) (((v) >> 10) & 7)      /* 0 linear */
#define   PLANE_CTL_ROTATE(v) ((v) & 3)
/* cursor plane */
#define CUR_CTL(p)         (0x70080u + (p) * PIPE_STRIDE)
#define CUR_BASE(p)        (0x70084u + (p) * PIPE_STRIDE)
#define CUR_POS(p)         (0x70088u + (p) * PIPE_STRIDE)
#define CUR_WM(p, lvl)     (0x70140u + (p) * PIPE_STRIDE + (lvl) * 4u)
#define CUR_WM_TRANS(p)    (0x70168u + (p) * PIPE_STRIDE)
#define CUR_BUF_CFG(p)     (0x7017Cu + (p) * PIPE_STRIDE)
#define CUR_WM_SAGV(p)     (0x70158u + (p) * PIPE_STRIDE)
#define CUR_WM_SAGV_TRANS(p) (0x7015Cu + (p) * PIPE_STRIDE)
#define   CUR_MODE_64_ARGB 0x27u                    /* MCURSOR_MODE_64_ARGB_AX */
#define   WM_ENABLE        (1u << 31)
/* display engine interrupts */
#define DE_MASTER_IRQ      0x44200u   /* display 9: GEN8_MASTER_IRQ; 11+: GEN11_DISPLAY_INT_CTL */
#define   MASTER_IRQ_EN    (1u << 31)
#define   DE_PIPE_IRQ(p)   (1u << (16 + (p)))
#define GFX_MSTR_IRQ       0x190010u  /* display 11+: GEN11_GFX_MSTR_IRQ */
#define   GFX_MSTR_DISPLAY (1u << 16)
#define DE_PIPE_ISR(p)     (0x44400u + (p) * 0x10u)
#define DE_PIPE_IMR(p)     (0x44404u + (p) * 0x10u)
#define DE_PIPE_IIR(p)     (0x44408u + (p) * 0x10u)
#define DE_PIPE_IER(p)     (0x4440Cu + (p) * 0x10u)
#define   PIPE_VBLANK      (1u << 0)
#define   PIPE_FLIP_DONE   (1u << 3)                /* plane 1 flip done */
/* GGTT */
#define GFX_FLSH_CNTL      0x101008u
#define GTT_PTE_PRESENT    1ull
#define GTT_PTE_ADDR       0x0000FFFFFFFFF000ull
/* south display (PCH) */
#define SOUTH_DSPCLK_GATE_D 0xC2020u
#define   GMBUS_CLOCK_GATE_DISABLE (1u << 31)
#define GMBUS0             0xC5100u
#define GMBUS1             0xC5104u
#define GMBUS2             0xC5108u
#define GMBUS3             0xC510Cu
#define GMBUS4             0xC5110u
#define GMBUS5             0xC5120u
#define   GMBUS_SW_CLR_INT (1u << 31)
#define   GMBUS_SW_RDY     (1u << 30)
#define   GMBUS_CYCLE_WAIT (1u << 25)
#define   GMBUS_CYCLE_INDEX (2u << 25)
#define   GMBUS_CYCLE_STOP (4u << 25)
#define   GMBUS_INUSE      (1u << 15)
#define   GMBUS_HW_WAIT    (1u << 14)
#define   GMBUS_HW_RDY     (1u << 11)
#define   GMBUS_SATOER     (1u << 10)
#define   GMBUS_ACTIVE     (1u << 9)
#define PP_STATUS          0xC7200u
#define PP_CONTROL         0xC7204u
#define BLC_PWM_PCH_CTL1   0xC8250u   /* SPT/KBP: enable, polarity */
#define BLC_PWM_PCH_CTL2   0xC8254u   /* SPT/KBP: period << 16 | duty */
#define BLC_PWM_CTL        0xC8250u   /* CNP and later: enable, polarity */
#define BLC_PWM_FREQ       0xC8254u   /* CNP and later: period */
#define BLC_PWM_DUTY       0xC8258u   /* CNP and later: duty cycle */
#define   BLC_PWM_ENABLE   (1u << 31)
#define   BLC_PWM_POLARITY (1u << 29)
/* DP AUX channel (one per DDI port / AUX CH) */
#define DP_AUX_CTL(ch)     (0x64010u + (ch) * 0x100u)
#define DP_AUX_DATA(ch, i) (0x64014u + (ch) * 0x100u + (i) * 4u)
#define   AUX_SEND_BUSY    (1u << 31)
#define   AUX_DONE         (1u << 30)
#define   AUX_IRQ          (1u << 29)
#define   AUX_TIMEOUT      (1u << 28)
#define   AUX_TIMEOUT_MAX  (3u << 26)              /* 1600 us */
#define   AUX_RECV_ERROR   (1u << 25)
#define   AUX_SIZE(v)      (((v) >> 20) & 0x1F)
#define   AUX_FW_SYNC(n)   ((u32)((n) - 1) << 5)
#define   AUX_SYNC(n)      ((u32)((n) - 1))

/* ---- driver state ------------------------------------------------------------------------ */
enum { OUT_NONE, OUT_HDMI, OUT_DVI, OUT_DP, OUT_EDP };
enum { BL_NONE, BL_LPT, BL_CNP };
#define IG_NBUF 2
#define IG_MAXMISS 8

typedef struct igpu {
    display_t d;
    pci_dev_t *pci;
    const intel_platform_t *plat;
    int dver;                       /* display version */
    int pch;
    volatile u8 *mmio;              /* BAR0 (GTTMMADR): registers, GGTT in the upper half */
    u64 mmio_size;
    u64 gsm_off;                    /* offset of the GGTT in BAR0 */
    u32 gtt_entries;
    u64 aperture_phys, aperture_size;
    u64 stolen_base;
    u32 stolen_mb;
    /* what the firmware left */
    int pipe, trans, port, out;     /* port: 0 = A ...; out: OUT_* */
    u32 w, h, stride;               /* stride in bytes */
    u32 plane_ctl, gop_surf, refresh;
    u32 htotal, vtotal;
    u64 gop_page;                   /* physical address of the GOP surface's first page */
    int clones;                     /* other active pipes showing the same surface */
    const char *stage2_off;         /* why flips are not used (NULL: they are) */
    int off;                        /* "intelgpu off": presents copied into the GOP framebuffer, no flips */
    u8 *gop_fb;                     /* the GOP framebuffer (kernel mapping) */
    /* stage 2: own framebuffers */
    u32 *draw;                      /* d->fb.base: the compositor draws here (RAM) */
    u64 draw_phys;
    u64 buf_phys[IG_NBUF];
    u8 *buf_wc[IG_NBUF];
    u32 buf_gtt[IG_NBUF];           /* GGTT offsets */
    u64 scratch_phys;
    int back;                       /* the buffer the next present goes to */
    int ours;                       /* our buffers are (being) scanned out */
    u32 armed;                      /* PLANE_SURF written, not latched yet when flip_pending */
    volatile int flip_pending;
    display_rect_t miss[IG_NBUF][IG_MAXMISS];  /* what each buffer lacks */
    int nmiss[IG_NBUF];
    int miss_all[IG_NBUF];
    u64 flips, flip_timeouts, flip_waits_us;
    /* cursor */
    int cursor_ok;                  /* the plane can be used */
    const char *cursor_off;
    int cursor_ddb;                 /* DDB + watermarks set up */
    int cursor_on, cur_idx, hotx, hoty, cx, cy;
    u64 cur_phys[2];
    u8 *cur_wc[2];
    u32 cur_gtt[2];
    /* interrupts */
    int vector;
    int irq_ok;                     /* vblank interrupts seen */
    volatile u64 vblanks, irqs, foreign_irqs;
    int vblank_on, vblank_keep;
    spinlock_t lock;
    /* backlight */
    int bl;                         /* BL_* */
    const char *bl_off;
    u32 bl_period, bl_invert, bl_min;
    /* EDID / DPCD */
    u8 edid[256];
    int edid_len;
    const char *edid_src;
    u8 dpcd[16];
    int dpcd_ok;
    int gmbus_pin;
} igpu;

/* register access: the hardware, or the register-level fake of the host tests */
#ifdef INTEL_HOST_TEST
u32  fake_mmio_rd(u32 reg);
void fake_mmio_wr(u32 reg, u32 v);
u64  fake_gtt_rd(u32 index);
void fake_gtt_wr(u32 index, u64 pte);
static inline u32  ig_rd(igpu *g, u32 r) { (void)g; return fake_mmio_rd(r); }
static inline void ig_wr(igpu *g, u32 r, u32 v) { (void)g; fake_mmio_wr(r, v); }
static inline u64  ig_gtt_rd(igpu *g, u32 i) { (void)g; return fake_gtt_rd(i); }
static inline void ig_gtt_wr(igpu *g, u32 i, u64 v) { (void)g; fake_gtt_wr(i, v); }
#else
static inline u32  ig_rd(igpu *g, u32 r) { return mmio_read32(g->mmio + r); }
static inline void ig_wr(igpu *g, u32 r, u32 v) { mmio_write32(g->mmio + r, v); }
static inline u64  ig_gtt_rd(igpu *g, u32 i) { return mmio_read64(g->mmio + g->gsm_off + (u64)i * 8); }
static inline void ig_gtt_wr(igpu *g, u32 i, u64 v) { mmio_write64(g->mmio + g->gsm_off + (u64)i * 8, v); }
#endif

/* intel_ddc.c */
int  intel_gmbus_pin(igpu *g, int port);        /* 0: none */
int  intel_gmbus_read(igpu *g, int pin, u8 addr, u8 index, u8 *buf, int len);   /* 0 ok */
int  intel_aux_read_dpcd(igpu *g, int ch, u32 addr, u8 *buf, int len);         /* bytes read or -1 */
int  intel_aux_i2c_read(igpu *g, int ch, u8 addr, u8 offset, u8 *buf, int len); /* 0 ok */
int  intel_read_edid(igpu *g);                  /* fills g->edid, returns its length */
/* intel_backlight.c */
void intel_backlight_init(igpu *g);
int  intel_set_backlight(display_t *d, int level);
u32  intel_bl_duty_for(u32 period, u32 min, int level);
int  intel_bl_level_for(u32 period, u32 min, u32 duty);
void intel_backlight_report(igpu *g);
/* intel_display.c (for the tests) */
void intel_watchdog_step(igpu *g);
void intel_irq(int vector, void *ctx);
igpu *intel_first(void);
/* intel_gt.c: 3D on the render engine of Gen9 */
int  intel_gt_irq(igpu *g, u32 master);         /* DE_MASTER_IRQ as read; 1 = it was the engine */

#endif
