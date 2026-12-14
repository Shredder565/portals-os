/*
 * test_intel.c - host tests of the Intel display driver (drivers/gpu/intel)
 * against the register-level fake (fake_hw.c): detection per device id,
 * adoption of the firmware's mode per display version, EDID over GMBUS and
 * DP AUX, page flips (PLANE_SURF only after the vblank that latched the
 * previous flip, never drawing into the scanned-out buffer, GGTT flushed),
 * vblank interrupts per generation, the cursor plane (DDB, watermark,
 * position, premultiplied ARGB), the eDP backlight PWM math, and that
 * refused hardware is not touched at all.
 * Prints PASS/FAIL lines; exit code 1 on any failure.
 */
#include "fake_hw.h"
#include "intel_gpu.h"

driver_t *intel_host_driver(void);
void intel_host_reset(void);

static int fails, checks;
static const fake_scenario *cur;
static int scen_fail;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; scen_fail++; \
    printf("FAIL %s: ", cur ? cur->name : "-"); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the scenarios: what the firmware left, per generation ----------------------------- */
static const fake_scenario scen[] = {
    /* name, devid, pch, dver, pipe, edp_trans, port, ddi_mode, panel_on, gmbus_pin, aux_ch, edid, htotal, vtotal,
       bl, period, duty, invert, expect_bl, variations..., expect, refresh */
    { .name = "Skylake-U eDP (SPT-LP, LPT-style PWM)", .devid = 0x1916, .pch_devid = 0x9D48, .dver = 9, .pipe = 0, .edp_trans = 1,
      .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111,
      .bl = F_BL_LPT, .bl_period = 7500, .bl_duty = 3750, .expect_bl = 1, .expect = 0, .expect_refresh = 60 },
    { .name = "Kaby Lake desktop HDMI on DDI B (KBP, GMBUS pin 5)", .devid = 0x5912, .pch_devid = 0xA2C8, .dver = 9, .pipe = 0,
      .port = 1, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 5, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Coffee Lake DP on DDI C (CNP), 1440p monitor at the GOP's 1080p", .devid = 0x3E92, .pch_devid = 0xA305, .dver = 9,
      .pipe = 1, .port = 2, .ddi_mode = F_OUT_DP, .aux_ch = 2, .edid = "qhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Comet Lake-U eDP (CMP, CNP-style PWM, inverted)", .devid = 0x9B41, .pch_devid = 0x0284, .dver = 9, .pipe = 0,
      .edp_trans = 1, .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080,
      .vtotal = 1111, .bl = F_BL_CNP, .bl_period = 96000, .bl_duty = 30000, .bl_invert = 1, .expect_bl = 1, .fb_dsm_phys = 1,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Comet Lake-S desktop HDMI on DDI C (CMP-H, GMBUS pin 2)", .devid = 0x9BC5, .pch_devid = 0x0685, .dver = 9, .pipe = 0,
      .port = 2, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 2, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Ice Lake eDP (ICP, gen11 interrupts)", .devid = 0x8A52, .pch_devid = 0x3482, .dver = 11, .pipe = 0, .edp_trans = 1,
      .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111,
      .bl = F_BL_CNP, .bl_period = 37500, .bl_duty = 30000, .expect_bl = 1, .expect = 0, .expect_refresh = 60 },
    { .name = "Jasper Lake HDMI on DDI C (JSP, GMBUS pin 9)", .devid = 0x4E55, .pch_devid = 0x4D87, .dver = 11, .pipe = 0,
      .port = 2, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 9, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Tiger Lake eDP on transcoder A (TGP, display 12)", .devid = 0x9A49, .pch_devid = 0xA082, .dver = 12, .pipe = 0,
      .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111,
      .bl = F_BL_CNP, .bl_period = 120000, .bl_duty = 60000, .expect_bl = 1, .expect = 0, .expect_refresh = 60 },
    { .name = "Rocket Lake HDMI on TC1/DDI D (TGP-H, GMBUS pin 9)", .devid = 0x4C8A, .pch_devid = 0x4388, .dver = 12, .pipe = 0,
      .port = 3, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 9, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Alder Lake-S DP on TC1 (ADP-S, AUX D)", .devid = 0x4680, .pch_devid = 0x7A84, .dver = 12, .pipe = 2, .port = 3,
      .ddi_mode = F_OUT_DP, .aux_ch = 3, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125, .expect = 0, .expect_refresh = 60 },
    { .name = "Alder Lake-P eDP on pipe B (display 13), stale GGTT aliases", .devid = 0x46A6, .pch_devid = 0x5182, .dver = 13,
      .pipe = 1, .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080,
      .vtotal = 1111, .bl = F_BL_CNP, .bl_period = 96000, .bl_duty = 9600, .expect_bl = 1, .gtt_alias = 1, .expect = 0,
      .expect_refresh = 60 },
    { .name = "Raptor Lake-P HDMI on DDI B (ADP, GMBUS pin 2)", .devid = 0xA7A0, .pch_devid = 0x5182, .dver = 13, .pipe = 0,
      .port = 1, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 2, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .expect = 0, .expect_refresh = 60 },
    /* variations */
    { .name = "Tiger Lake without MSI: flips polled", .devid = 0x9A49, .pch_devid = 0xA082, .dver = 12, .pipe = 0, .port = 0,
      .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex", .htotal = 2080, .vtotal = 1111,
      .bl = F_BL_CNP, .bl_period = 120000, .bl_duty = 60000, .expect_bl = 1, .no_msi = 1, .expect = 0, .expect_refresh = 60 },
    { .name = "Ice Lake with a foreign interrupt storm: falls back to polling", .devid = 0x8A52, .pch_devid = 0x3482, .dver = 11,
      .pipe = 0, .edp_trans = 1, .port = 0, .ddi_mode = F_OUT_DP, .panel_on = 1, .aux_ch = 0, .edid = "edp-panel.hex",
      .htotal = 2080, .vtotal = 1111, .bl = F_BL_CNP, .bl_period = 37500, .bl_duty = 30000, .expect_bl = 1, .foreign_storm = 1,
      .expect = 0, .expect_refresh = 60 },
    { .name = "Kaby Lake, DP without a sink answering: refresh measured", .devid = 0x5916, .pch_devid = 0x9D58, .dver = 9, .pipe = 0,
      .port = 2, .ddi_mode = F_OUT_DP, .aux_ch = 2, .edid = NULL, .htotal = 2200, .vtotal = 1125, .expect = 0, .expect_refresh = 60 },
    { .name = "Coffee Lake, X-tiled GOP plane: stage 1 only", .devid = 0x3E9B, .pch_devid = 0xA30D, .dver = 9, .pipe = 0, .port = 2,
      .ddi_mode = F_OUT_DP, .aux_ch = 2, .edid = "qhd-monitor.hex", .htotal = 2200, .vtotal = 1125, .tiled = 1, .expect = 1,
      .expect_refresh = 60 },
    { .name = "Ice Lake clone mode (two pipes, one surface): stage 1 only", .devid = 0x8A52, .pch_devid = 0x3482, .dver = 11,
      .pipe = 0, .port = 1, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 2, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .clone = 1, .expect = 1, .expect_refresh = 60 },
    /* refused */
    { .name = "Skylake with no pipe lit: refused, reads only", .devid = 0x1912, .pch_devid = 0xA143, .dver = 9, .no_pipe = 1, .expect = 2 },
    { .name = "Kaby Lake, GOP framebuffer not on any plane: refused, reads only", .devid = 0x5912, .pch_devid = 0xA2C8, .dver = 9,
      .pipe = 0, .port = 1, .ddi_mode = F_OUT_HDMI, .gmbus_pin = 5, .edid = "fhd-monitor.hex", .htotal = 2200, .vtotal = 1125,
      .fb_mismatch = 1, .expect = 2 },
    { .name = "Meteor Lake (display 14): refused before any MMIO", .devid = 0x7D55, .pch_devid = 0x7E01, .dver = 14, .expect = 3 },
    { .name = "Arrow Lake (display 14): refused before any MMIO", .devid = 0x7D51, .dver = 14, .expect = 3 },
    { .name = "Apollo Lake (Gen9 LP): refused before any MMIO", .devid = 0x5A85, .dver = 9, .expect = 3 },
    { .name = "Gemini Lake (display 10): refused before any MMIO", .devid = 0x3185, .dver = 10, .expect = 3 },
    { .name = "DG1 discrete: refused before any MMIO", .devid = 0x4905, .dver = 12, .expect = 3 },
    { .name = "Broadwell: refused before any MMIO", .devid = 0x1616, .dver = 8, .expect = 3 },
    { .name = "unknown 8086:FFFF display device: refused before any MMIO", .devid = 0xFFFF, .dver = 12, .expect = 3 },
    { .name = "Tiger Lake id not at 00:02.0: refused before any MMIO", .devid = 0x9A49, .dver = 12, .not_igpu = 1, .expect = 3 },
};

/* ---- helpers ----------------------------------------------------------------------------- */
static int screen_matches(display_t *d)
{
    for (int y = 0; y < (int)d->fb.height; y++) {
        const u8 *row = fake_scanout_pixel_row(y);
        if (memcmp(row, (u8 *)d->fb.base + (u64)y * d->fb.stride * 4, d->fb.width * 4)) return 0;
    }
    return 1;
}

static u32 rng = 12345;
static u32 rnd(u32 n) { rng = rng * 1103515245u + 12345u; return (rng >> 8) % n; }

static void fill(display_t *d, display_rect_t r, u32 c)
{
    u32 *px = d->fb.base;
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++) px[(u64)y * d->fb.stride + x] = c ^ (u32)(x * 7 + y * 13);
}

static int has_log(const char *s) { return strstr(fake_log, s) != NULL; }

static u32 expect_duty(u32 period, int level)
{
    u32 min = period / 100 ? period / 100 : 1;
    return min + (u32)(((u64)(period - min) * (u32)level + 50) / 100);
}

static u32 duty_reg(const fake_scenario *s)
{
    return s->bl == F_BL_LPT ? (fake_regs_raw(0xC8254) & 0xFFFF) : fake_regs_raw(0xC8258);
}

/* ---- one scenario ----------------------------------------------------------------------- */
static void run(const fake_scenario *s)
{
    cur = s;
    scen_fail = 0;
    int checks0 = checks;
    intel_host_reset();
    fake_forget_displays();
    fake_setup(s);
    driver_t *drv = intel_host_driver();
    drv->init();
    int r = drv->probe(fake_gpu_pci());
    display_t *d = fake_registered_display();
    igpu *g = intel_first();

    if (s->expect >= 2) {
        CHECK(r == -1, "probe should refuse (returned %d)", r);
        CHECK(!d, "no display may be registered");
        CHECK(fake_mmio_writes == 0 && fake_gtt_writes == 0, "%llu MMIO and %llu GGTT writes on refused hardware",
              (unsigned long long)fake_mmio_writes, (unsigned long long)fake_gtt_writes);
        if (s->expect == 3) CHECK(fake_mmio_reads == 0, "%llu MMIO reads on hardware refused by id/location", (unsigned long long)fake_mmio_reads);
        CHECK(has_log("GOP framebuffer stays"), "the log says why (log: %.200s)", fake_log);
        void (*bc)(const char *) = fake_shell_command("brightness");
        fake_log_len = 0;
        if (bc) bc("50");
        CHECK(has_log("no display with a backlight"), "brightness without a backlight answers so");
        goto out;
    }
    CHECK(r == 0, "probe returned %d (log: %.400s)", r, fake_log);
    if (r || !d || !g) goto out;
    CHECK(!strcmp(d->name, "intel0"), "name %s", d->name);
    CHECK(d->mode.width == 1920 && d->mode.height == 1080 && d->mode.refresh == s->expect_refresh, "mode %ux%u@%u",
          d->mode.width, d->mode.height, d->mode.refresh);
    CHECK(d->boot_display == 1 && d->connected == 1, "boot display, connected");
    CHECK(g->pipe == s->pipe, "pipe %d, expected %d", g->pipe, s->pipe);
    CHECK(g->port == s->port, "port %d, expected %d", g->port, s->port);
    CHECK(has_log("firmware mode adopted"), "adoption logged");
    /* EDID */
    if (s->edid) {
        u8 fx[256], e[256];
        int fl = fake_load_hex(s->edid, fx, 256);
        int el = d->read_edid ? d->read_edid(d, e, 256) : 0;
        CHECK((d->caps & DCAP_EDID) && el == fl && !memcmp(e, fx, (size_t)fl), "EDID read back (%d of %d bytes)", el, fl);
        if (s->gmbus_pin) CHECK(fake_gmbus_transactions() >= 1 && !strcmp(g->edid_src, "GMBUS"), "EDID over GMBUS pin %d", s->gmbus_pin);
        else {
            CHECK(!strcmp(g->edid_src, "DP AUX") && fake_aux_defers() == 1, "EDID over DP AUX channel %d (with one DEFER retried)", s->aux_ch);
            CHECK(g->dpcd_ok && g->dpcd[0] == 0x12 && g->dpcd[1] == 0x14 && (g->dpcd[2] & 0x1F) == 4, "DPCD receiver caps read");
        }
        display_mode_t m[4];
        int n = d->get_modes(d, m, 4);
        CHECK(n == 1 && m[0].width == 1920 && m[0].height == 1080 && (m[0].flags & DMODE_CURRENT), "one mode, the current one");
        CHECK(has_log("EDID modes:"), "EDID modes reported");
    } else CHECK(!(d->caps & DCAP_EDID) && g->edid_len == 0, "no EDID without a sink");
    if (s->expect == 0) CHECK(has_log("page flipping on"), "flips logged");
    CHECK(d->set_mode(d, 1920, 1080, 60) == 0 && d->set_mode(d, 1280, 720, 60) == -1, "set_mode: current only");
    /* backlight */
    if (s->expect_bl) {
        CHECK(d->set_backlight != NULL, "backlight offered");
        if (d->set_backlight) {
            u32 period = s->bl_period;
            int lvl0 = d->set_backlight(d, -1);
            u32 duty0 = s->bl_invert ? period - s->bl_duty : s->bl_duty;
            int want0 = intel_bl_level_for(period, period / 100, duty0);
            CHECK(lvl0 == want0, "initial level %d, expected %d", lvl0, want0);
            for (int lv = 0; lv <= 100; lv += 25) {
                int got = d->set_backlight(d, lv);
                u32 duty = expect_duty(period, lv), reg = s->bl_invert ? period - duty : duty;
                CHECK(got == lv && duty_reg(s) == reg, "brightness %d: level back %d, duty register %u, expected %u", lv, got, duty_reg(s), reg);
                if (s->bl == F_BL_LPT) CHECK((fake_regs_raw(0xC8254) >> 16) == period, "LPT: period kept in CTL2[31:16]");
                else CHECK(fake_regs_raw(0xC8254) == period, "CNP: BLC_PWM_FREQ unchanged");
            }
            CHECK(fake_regs_raw(0xC8250) & 0x80000000u, "PWM enable untouched");
            void (*bc)(const char *) = fake_shell_command("brightness");
            fake_log_len = 0;
            bc("30");
            CHECK(d->set_backlight(d, -1) == 30 && has_log("brightness: 30%"), "shell: brightness 30");
            bc("");
            CHECK(has_log("brightness: 30%"), "shell: brightness (query)");
            fake_log_len = 0; fake_log[0] = 0;
            bc("130");
            CHECK(has_log("usage") && d->set_backlight(d, -1) == 30, "shell: brightness 130 refused");
        }
    } else CHECK(d->set_backlight == NULL, "no backlight on %s", s->edp_trans || s->panel_on ? "this panel" : "an external monitor");

    if (s->expect == 1) {
        CHECK(d->present == NULL && d->fb.phys == fb_get()->phys && d->fb.base == fb_get()->base, "stage 1: the GOP framebuffer, scanned out directly");
        CHECK(!(d->caps & (DCAP_PRESENT | DCAP_CURSOR | DCAP_VSYNC)), "stage 1: no present, cursor or vsync");
        CHECK(has_log("page flipping off"), "why no flips is logged");
        CHECK(fake_live_surf() == 0 && fake_surf_writes == 0, "plane untouched");
        goto out;
    }

    /* ---- stage 2 ---- */
    int irq = !s->no_msi && !s->foreign_storm;
    CHECK((d->caps & (DCAP_PRESENT | DCAP_FB_RAM | DCAP_CURSOR)) == (DCAP_PRESENT | DCAP_FB_RAM | DCAP_CURSOR), "caps %x", d->caps);
    CHECK(!!(d->caps & DCAP_VSYNC) == irq, "DCAP_VSYNC %s", irq ? "set" : "clear");
    CHECK(fake_threads() >= 1, "watchdog thread started");
    CHECK(d->fb.width == 1920 && d->fb.height == 1080 && d->fb.stride == 1920 && d->fb.rshift == 16, "fb geometry");
    CHECK(fake_live_surf() == 0, "the GOP framebuffer stays on screen until the first present");
    CHECK(g->buf_gtt[0] >= 0x10000000u && (g->buf_gtt[0] & 0x3FFFF) == 0 && (g->buf_gtt[1] & 0x3FFFF) == 0,
          "framebuffers above the aperture, 256 KB aligned (%x %x)", g->buf_gtt[0], g->buf_gtt[1]);
    if (s->gtt_alias) CHECK(g->buf_gtt[0] >= 0x14000000u, "range with stale aliases of the GOP pages skipped (%x)", g->buf_gtt[0]);
    if (s->foreign_storm) CHECK(!g->irq_ok && fake_regs_raw(0x44200) == 0, "storm: interrupts off again");
    u64 irq0 = fake_irqs_delivered;
    fake_advance_us(200000);
    CHECK(fake_irqs_delivered == irq0, "idle: no interrupts (%llu)", (unsigned long long)(fake_irqs_delivered - irq0));

    fake_console_owns_screen = 0;                     /* the desktop takes the screen */
    display_rect_t full = { 0, 0, 1920, 1080 };
    fill(d, full, 0x00336699);
    d->frame_done.signaled = 0;
    d->present(d, &full, 1);
    fake_advance_us(20000);
    CHECK(d->frame_done.signaled, "frame_done after the first flip");
    CHECK(fake_live_surf() == g->buf_gtt[0] || fake_live_surf() == g->buf_gtt[1], "plane on our framebuffer (%x)", fake_live_surf());
    CHECK(screen_matches(d), "screen == what was drawn (first frame)");
    int ok = 1;
    for (int i = 0; i < 14; i++) {
        display_rect_t rr = { (int)rnd(1800), (int)rnd(1000), 16 + (int)rnd(100), 16 + (int)rnd(70) };
        fill(d, rr, 0x00FF0000u + (u32)i * 0x1020);
        u64 w0 = fake_surf_writes;
        d->present(d, &rr, 1);
        fake_advance_us(i % 3 ? 17000 : 3000);
        if (fake_surf_writes != w0 + 1) ok = 0;
        fake_advance_us(17000);
        if (!screen_matches(d)) { ok = 0; CHECK(0, "screen differs after damage present %d", i); break; }
    }
    CHECK(ok, "14 damage presents: one PLANE_SURF write each, the screen always equals the drawing");
    /* back-to-back presents: the driver must wait for each latch */
    u64 lat0 = fake_latches, w0 = fake_surf_writes;
    for (int i = 0; i < 4; i++) {
        display_rect_t rr = { 100 * i, 50, 64, 64 };
        fill(d, rr, 0x0000FF00u + (u32)i);
        d->present(d, &rr, 1);
    }
    fake_advance_us(20000);
    CHECK(fake_surf_writes == w0 + 4 && fake_latches >= lat0 + 4, "4 back-to-back flips: %llu writes, %llu latches",
          (unsigned long long)(fake_surf_writes - w0), (unsigned long long)(fake_latches - lat0));
    CHECK(screen_matches(d), "screen == drawing after back-to-back flips");
    if (irq) CHECK(fake_irqs_delivered > irq0, "vblank interrupts delivered (%llu)", (unsigned long long)(fake_irqs_delivered - irq0));
    irq0 = fake_irqs_delivered;
    fake_advance_us(200000);
    CHECK(fake_irqs_delivered == irq0, "vblank interrupts off again when idle");

    /* cursor */
    static u32 argb[32 * 32];
    memset(argb, 0, sizeof argb);
    argb[0] = 0x80FF0000u;                            /* half transparent red */
    argb[1 * 32 + 1] = 0xFF00FF00u;
    argb[31 * 32 + 31] = 0x40FFFFFFu;
    u32 pbuf0 = fake_regs_raw(0x7027C + 0x1000u * (u32)s->pipe), pend = (pbuf0 >> 16) & 0xFFF;
    d->cursor_move(d, 100, 50);
    CHECK(d->cursor_image(d, argb, 32, 32, 2, 3) == 0, "cursor_image accepted");
    fake_advance_us(20000);
    const u32 *ci = fake_cursor_image();
    CHECK(fake_live_cur_ctl() == 0x27, "CUR_CTL 64x64 ARGB (%x)", fake_live_cur_ctl());
    CHECK(fake_live_cur_pos() == ((50u - 3) << 16 | (100 - 2)), "CUR_POS %x", fake_live_cur_pos());
    CHECK(ci && ci[0] == 0x80800000u && ci[65] == 0xFF00FF00u && ci[31 * 64 + 31] == 0x40404040u && ci[40] == 0 && ci[63 * 64 + 63] == 0,
          "cursor image premultiplied, 64x64 padded (%x %x %x)", ci ? ci[0] : 0, ci ? ci[65] : 0, ci ? ci[31 * 64 + 31] : 0);
    u32 cb = fake_live_cur_buf_cfg(), pb = fake_live_plane_buf_cfg();
    CHECK(((pb >> 16) & 0xFFF) == pend - 32 && (cb & 0xFFF) == pend - 31 && ((cb >> 16) & 0xFFF) == pend,
          "DDB: plane 1 gave its top 32 blocks to the cursor (plane %x, cursor %x)", pb, cb);
    CHECK(!(fake_regs_raw(0x70240 + 0x1000u * (u32)s->pipe + 7 * 4) & 0x80000000u) && (fake_regs_raw(0x70240 + 0x1000u * (u32)s->pipe) & 0x80000000u),
          "plane WM level 7 (too big now) off, level 0 kept");
    CHECK(fake_regs_raw(0x70140 + 0x1000u * (u32)s->pipe) & 0x80000000u, "cursor WM level 0 on");
    d->cursor_move(d, 1, 1);
    fake_advance_us(20000);
    CHECK(fake_live_cur_pos() == (0x80000000u | 2u << 16 | 0x8000u | 1u), "negative position sign bits (%x)", fake_live_cur_pos());
    d->cursor_move(d, 1919, 1079);
    fake_advance_us(20000);
    CHECK(fake_live_cur_pos() == ((1079u - 3) << 16 | (1919 - 2)), "position at the corner");
    argb[0] = 0xFFFFFFFFu;
    CHECK(d->cursor_image(d, argb, 32, 32, 0, 0) == 0, "new cursor shape");
    fake_advance_us(20000);
    ci = fake_cursor_image();
    CHECK(ci && ci[0] == 0xFFFFFFFFu && fake_live_cur_pos() == (1079u << 16 | 1919), "new shape + hot spot");
    CHECK(d->cursor_image(d, NULL, 0, 0, 0, 0) == 0, "hide");
    fake_advance_us(20000);
    CHECK(fake_live_cur_ctl() == 0, "cursor off");
    CHECK(d->cursor_image(d, argb, 65, 10, 0, 0) == -1, "a 65 pixel wide cursor is refused");

    /* the text console takes the screen back, then the desktop again */
    fake_console_owns_screen = 1;
    intel_watchdog_step(g);
    fake_advance_us(20000);
    CHECK(fake_live_surf() == 0 && !g->ours, "console: plane back on the GOP framebuffer");
    fake_console_owns_screen = 0;
    display_rect_t small = { 10, 10, 20, 20 };
    fill(d, small, 0x00ABCDEF);
    d->present(d, &small, 1);
    fake_advance_us(20000);
    CHECK(fake_live_surf() != 0 && screen_matches(d), "desktop again: whole frame restored from one small present");

    /* shell status */
    void (*ic)(const char *) = fake_shell_command("intelgpu");
    fake_log_len = 0;
    if (ic) ic("regs");
    CHECK(has_log("PLANE_SURFLIVE") && has_log("page flipping:"), "intelgpu regs");
    /* the safety switch: flips off, damage copied into the GOP framebuffer */
    u64 sw0 = fake_surf_writes;
    ic("off");
    fake_live_writes_ok = 1;
    fake_advance_us(40000);
    CHECK(fake_live_surf() == 0 && !(d->caps & (DCAP_CURSOR | DCAP_VSYNC)), "intelgpu off: GOP framebuffer on screen, no cursor plane/vsync");
    display_rect_t offr = { 300, 200, 40, 30 };
    fill(d, offr, 0x00C0FFEE);
    sw0 = fake_surf_writes;
    d->present(d, &offr, 1);
    fake_advance_us(20000);
    CHECK(fake_surf_writes == sw0 && !memcmp(fake_stolen() + 210 * 7680 + 310 * 4, (u8 *)d->fb.base + 210 * 7680 + 310 * 4, 30 * 4),
          "intelgpu off: present copies into the GOP framebuffer, no flip");
    CHECK(d->cursor_image(d, argb, 32, 32, 0, 0) == -1, "intelgpu off: cursor plane refused");
    ic("on");
    fake_live_writes_ok = 0;
    fake_advance_us(20000);
    d->present(d, &offr, 1);
    fake_advance_us(20000);
    CHECK(fake_live_surf() != 0 && screen_matches(d) && (d->caps & DCAP_CURSOR), "intelgpu on: flipping again, whole frame");
    CHECK(fake_violations == 0, "%d rule violations: %s", fake_violations, fake_violation_text);
out:
    if (s->expect >= 2) CHECK(fake_violations == 0, "%d rule violations: %s", fake_violations, fake_violation_text);
    else if (s->expect == 1) CHECK(fake_violations == 0, "%d rule violations: %s", fake_violations, fake_violation_text);
    if (!scen_fail) printf("PASS %s (%d checks)\n", s->name, checks - checks0);
    fake_teardown();
}

/* ---- the EDID fixtures ------------------------------------------------------------------- */
static void edid_fixtures(void)
{
    static const fake_scenario dummy = { .name = "EDID fixtures" };
    cur = &dummy;
    scen_fail = 0;
    int c0 = checks;
    struct { const char *f; int len; u16 pw, ph, phz; const char *name; u16 need[6][2]; } fx[] = {
        { "fhd-monitor.hex", 256, 1920, 1080, 60, "PORTALS FHD", { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 1024 }, { 1440, 900 }, { 1680, 1050 } } },
        { "edp-panel.hex", 128, 1920, 1080, 60, "PORTALS EDP", { { 1920, 1080 } } },
        { "qhd-monitor.hex", 128, 2560, 1440, 59, "PORTALS QHD", { { 1920, 1080 }, { 1680, 1050 }, { 1280, 1024 }, { 1024, 768 }, { 640, 480 } } },
    };
    for (unsigned i = 0; i < sizeof fx / sizeof fx[0]; i++) {
        u8 e[256];
        int n = fake_load_hex(fx[i].f, e, 256);
        CHECK(n == fx[i].len, "%s: %d bytes", fx[i].f, n);
        for (int b = 0; b < n; b += 128) {
            u8 sum = 0;
            for (int k = 0; k < 128; k++) sum += e[b + k];
            CHECK(sum == 0, "%s block %d checksum", fx[i].f, b / 128);
        }
        display_mode_t m[GPU_MAX_MODES];
        int nm = gpu_edid_modes(e, n, m, GPU_MAX_MODES);
        int pref = -1;
        for (int k = 0; k < nm; k++) if (m[k].flags & DMODE_PREFERRED) { pref = k; break; }
        CHECK(pref >= 0 && m[pref].width == fx[i].pw && m[pref].height == fx[i].ph && m[pref].refresh == fx[i].phz,
              "%s: preferred %ux%u@%u", fx[i].f, pref >= 0 ? m[pref].width : 0, pref >= 0 ? m[pref].height : 0, pref >= 0 ? m[pref].refresh : 0);
        for (int k = 0; k < 6 && fx[i].need[k][0]; k++) CHECK(gpu_mode_listed(m, nm, fx[i].need[k][0], fx[i].need[k][1], 0), "%s lists %ux%u", fx[i].f, fx[i].need[k][0], fx[i].need[k][1]);
        char nm_[16];
        gpu_edid_name(e, n, nm_, sizeof nm_);
        CHECK(!strcmp(nm_, fx[i].name), "%s: monitor name \"%s\"", fx[i].f, nm_);
    }
    if (!scen_fail) printf("PASS EDID fixtures: 3 blobs, checksums, preferred modes, mode lists, names (%d checks)\n", checks - c0);
}

static void detection_table(void)
{
    static const fake_scenario dummy = { .name = "device id table" };
    cur = &dummy;
    scen_fail = 0;
    int c0 = checks;
    struct { u16 id; int dver; int sup; } t[] = {
        { 0x1916, 9, 1 }, { 0x5917, 9, 1 }, { 0x3E9B, 9, 1 }, { 0x87CA, 9, 1 }, { 0x9BC4, 9, 1 }, { 0x8A52, 11, 1 }, { 0x4E61, 11, 1 },
        { 0x4571, 11, 1 }, { 0x9A49, 12, 1 }, { 0x9A78, 12, 1 }, { 0x4C8A, 12, 1 }, { 0x4692, 12, 1 }, { 0xA780, 12, 1 },
        { 0x46A6, 13, 1 }, { 0x46D1, 13, 1 }, { 0xA7A0, 13, 1 }, { 0xA721, 13, 1 },
        { 0x7D55, 14, 0 }, { 0x7DD5, 14, 0 }, { 0x64A0, 20, 0 }, { 0x5A85, 9, 0 }, { 0x3185, 10, 0 }, { 0x4905, 12, 0 }, { 0x56A0, 13, 0 },
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        const intel_platform_t *p = intel_lookup(t[i].id);
        CHECK(p && p->display_ver == t[i].dver && p->supported == t[i].sup, "8086:%04x -> display %d %s", t[i].id,
              p ? p->display_ver : -1, p && p->supported ? "supported" : "refused");
    }
    CHECK(!intel_lookup(0x0042) && !intel_lookup(0xFFFF), "unknown ids are unknown");
    struct { u16 id; int pch; } pt[] = { { 0x9D48, PCH_SPT }, { 0xA2C8, PCH_KBP }, { 0xA305, PCH_CNP }, { 0x0284, PCH_CMP },
                                         { 0x3482, PCH_ICP }, { 0x4D87, PCH_JSP }, { 0xA082, PCH_TGP }, { 0x7A84, PCH_ADP },
                                         { 0x5182, PCH_ADP }, { 0x1234, PCH_UNKNOWN } };
    for (unsigned i = 0; i < sizeof pt / sizeof pt[0]; i++) CHECK(intel_pch_type(pt[i].id) == pt[i].pch, "PCH %04x", pt[i].id);
    if (!scen_fail) printf("PASS device id and PCH tables (%d checks)\n", checks - c0);
}

static void backlight_math(void)
{
    static const fake_scenario dummy = { .name = "backlight math" };
    cur = &dummy;
    scen_fail = 0;
    int c0 = checks;
    u32 periods[] = { 256, 300, 7500, 0xFFFF, 37500, 96000, 120000, 24000000 };
    for (unsigned i = 0; i < sizeof periods / sizeof periods[0]; i++) {
        u32 p = periods[i], min = p / 100 ? p / 100 : 1;
        int bad = 0;
        for (int l = 0; l <= 100; l++) {
            u32 duty = intel_bl_duty_for(p, min, l);
            if (duty < min || duty > p || intel_bl_level_for(p, min, duty) != l) bad++;
            if (l && duty < intel_bl_duty_for(p, min, l - 1)) bad++;
        }
        CHECK(!bad, "period %u: %d levels do not round-trip / are not monotonic", p, bad);
        CHECK(intel_bl_duty_for(p, min, 0) == min && intel_bl_duty_for(p, min, 100) == p, "period %u: ends", p);
        CHECK(intel_bl_duty_for(p, min, -5) == min && intel_bl_duty_for(p, min, 500) == p, "period %u: clamped", p);
    }
    CHECK(intel_bl_duty_for(7500, 75, 50) == 75 + 3713, "7500 @ 50%%: %u", intel_bl_duty_for(7500, 75, 50));
    if (!scen_fail) printf("PASS backlight duty-cycle math: 8 periods x 101 levels round-trip (%d checks)\n", checks - c0);
}

int main(int argc, char **argv)
{
    if (argc > 1) fake_fixture_dir = argv[1];
    detection_table();
    backlight_math();
    edid_fixtures();
    for (unsigned i = 0; i < sizeof scen / sizeof scen[0]; i++) run(&scen[i]);
    printf("== %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
