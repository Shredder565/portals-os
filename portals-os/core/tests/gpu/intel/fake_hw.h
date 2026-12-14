/*
 * fake_hw.h - a register-level fake of Intel display hardware (display
 * versions 9, 11, 12, 13) as the UEFI GOP leaves it, plus the kernel
 * services (kapi.h) the driver uses, for the host tests (gcc, Linux).
 *
 * The driver (drivers/gpu/intel/ *.c, built with -DINTEL_HOST_TEST) reaches
 * the registers through fake_mmio_rd/wr and the GGTT through fake_gtt_rd/wr.
 * The fake models: vblanks every 16.667 ms of virtual time (PIPE_FRMCOUNT,
 * DE pipe IIR/IMR/IER, master interrupt registers per generation, MSI
 * delivery), double-buffered plane 1 / cursor registers latched at vblank
 * (PLANE_SURFLIVE), the GGTT (scanout read through the PTEs), GMBUS with an
 * EDID at I2C 0x50, the DP AUX channel (DPCD, I2C-over-AUX EDID, one DEFER),
 * and the backlight PWM. It checks rules as it goes (violations).
 *
 * Only kapi.h is included: the C library is declared by hand (kapi.h's own
 * size_t would clash with glibc's headers).
 */
#ifndef FAKE_HW_H
#define FAKE_HW_H
#include "kapi.h"

/* the C library (glibc), declared by hand */
int   printf(const char *fmt, ...);
int   vsnprintf(char *buf, unsigned long n, const char *fmt, __builtin_va_list ap);
int   snprintf(char *buf, unsigned long n, const char *fmt, ...);
void *calloc(unsigned long n, unsigned long size);
void *malloc(unsigned long n);
void  free(void *p);
void *aligned_alloc(unsigned long align, unsigned long size);
void  exit(int code);
char *strstr(const char *h, const char *n);
typedef struct _IO_FILE FILE;
FILE *fopen(const char *path, const char *mode);
int   fgetc(FILE *f);
int   fclose(FILE *f);

enum { F_BL_NONE, F_BL_LPT, F_BL_CNP };
enum { F_OUT_HDMI = 0, F_OUT_DVI = 1, F_OUT_DP = 2 };

typedef struct fake_scenario {
    const char *name;
    u16 devid;                  /* GPU PCI device id */
    u16 pch_devid;              /* LPC bridge at 00:1f.0, 0 = none */
    int dver;                   /* display version the fake models (9, 11, 12, 13) */
    int pipe;                   /* the lit pipe */
    int edp_trans;              /* display 9/11: driven by the eDP transcoder (port A) */
    int port;                   /* DDI port (0 = A) */
    int ddi_mode;               /* F_OUT_* (TRANS_DDI_FUNC_CTL mode) */
    int panel_on;               /* PP_STATUS on (laptop panel) */
    int gmbus_pin;              /* the pin pair the monitor answers on (HDMI/DVI), from i915's tables */
    int aux_ch;                 /* the AUX channel the sink answers on (DP/eDP) */
    const char *edid;           /* fixture file name, NULL: no monitor answers */
    u32 htotal, vtotal;
    int bl;                     /* F_BL_* */
    u32 bl_period, bl_duty;
    int bl_invert;
    int expect_bl;              /* the driver should offer a backlight */
    /* variations */
    int tiled, clone, fb_mismatch, no_pipe, no_msi, fb_dsm_phys, gtt_alias, foreign_storm, not_igpu;
    int expect;                 /* 0 driven with flips, 1 driven without flips (stage 1), 2 refused (reads only), 3 refused before any MMIO */
    u32 expect_refresh;
} fake_scenario;

void fake_setup(const fake_scenario *s);     /* power on: the firmware's state */
void fake_teardown(void);
pci_dev_t *fake_gpu_pci(void);

/* virtual time */
void fake_advance_us(u64 us);
u64  fake_now_us(void);

/* inspection */
extern u64 fake_mmio_reads, fake_mmio_writes, fake_gtt_writes;
extern int fake_violations;
extern char fake_violation_text[4096];
extern u64 fake_vblanks, fake_irqs_delivered, fake_surf_writes, fake_cur_base_writes, fake_latches;
extern u32 fake_regs_raw(u32 reg);
void  fake_set_reg(u32 reg, u32 v);
u32   fake_live_surf(void);
const u8 *fake_scanout_pixel_row(int y);     /* through the GGTT: what the plane shows */
const u32 *fake_cursor_image(void);          /* the cursor plane's live image, NULL if off */
u32   fake_live_cur_ctl(void);
u32   fake_live_cur_pos(void);
u32   fake_live_cur_buf_cfg(void);
u32   fake_live_plane_buf_cfg(void);
u8   *fake_stolen(void);
int   fake_gmbus_transactions(void), fake_aux_transactions(void), fake_aux_defers(void);
extern int fake_console_owns_screen, fake_live_writes_ok;
extern char fake_log[65536];
extern int fake_log_len;
display_t *fake_registered_display(void);
void fake_forget_displays(void);
void (*fake_shell_command(const char *name))(const char *);
int   fake_threads(void);
int   fake_load_hex(const char *path, u8 *buf, int max);
extern const char *fake_fixture_dir;
#endif
