/*
 * intel_backlight.c - the eDP panel's backlight PWM in the south display
 * engine (PCH):
 *   Sunrise/Union Point (Skylake, Kaby Lake):  BLC_PWM_PCH_CTL1 (enable,
 *       polarity) and BLC_PWM_PCH_CTL2 (period << 16 | duty), 16-bit values;
 *   Cannon Point and later (Coffee Lake with 300-series PCH, Comet, Ice,
 *       Tiger, Alder, Raptor Lake): BLC_PWM_CTL (enable, polarity),
 *       BLC_PWM_FREQ (period) and BLC_PWM_DUTY (duty), 32-bit values.
 * The CPU-side BLC_PWM_CPU_CTL registers belong to display versions <= 8
 * (Haswell/Broadwell), which this driver does not drive.
 *
 * We only change the duty cycle of a PWM the firmware has enabled: the
 * frequency, the enable bit and the panel power sequencer stay as they are.
 * Level 0..100 maps linearly onto [1% .. 100%] of the period, so level 0 is
 * the dimmest setting, never a black panel.
 */
#include "intel_gpu.h"

u32 intel_bl_duty_for(u32 period, u32 min, int level)
{
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    if (min > period) min = period;
    return min + (u32)(((u64)(period - min) * (u32)level + 50) / 100);
}

int intel_bl_level_for(u32 period, u32 min, u32 duty)
{
    if (duty > period) duty = period;
    if (duty <= min || period <= min) return 0;
    u64 r = period - min;
    int l = (int)(((u64)(duty - min) * 100 + r / 2) / r);
    return l > 100 ? 100 : l;
}

static u32 hw_duty(igpu *g)
{
    u32 v = g->bl == BL_LPT ? (ig_rd(g, BLC_PWM_PCH_CTL2) & 0xFFFF) : ig_rd(g, BLC_PWM_DUTY);
    if (v > g->bl_period) v = g->bl_period;
    return g->bl_invert ? g->bl_period - v : v;
}

static void hw_set_duty(igpu *g, u32 duty)
{
    if (g->bl_invert) duty = g->bl_period - duty;
    if (g->bl == BL_LPT) ig_wr(g, BLC_PWM_PCH_CTL2, g->bl_period << 16 | (duty & 0xFFFF));
    else ig_wr(g, BLC_PWM_DUTY, duty);
}

void intel_backlight_init(igpu *g)
{
    g->bl = BL_NONE;
    if (g->out != OUT_EDP) { g->bl_off = "the output is not an eDP panel"; return; }
    int kind;
    switch (g->pch) {
    case PCH_SPT: case PCH_KBP: kind = BL_LPT; break;
    case PCH_CNP: case PCH_CMP: case PCH_ICP: case PCH_MCC: case PCH_JSP: case PCH_TGP: case PCH_ADP: kind = BL_CNP; break;
    default:
        if (g->dver >= 11) { kind = BL_CNP; break; }      /* every display 11+ part has a CNP-style PCH PWM */
        g->bl_off = "unknown PCH: backlight registers not identified";
        return;
    }
    u32 ctl, period;
    if (kind == BL_LPT) { ctl = ig_rd(g, BLC_PWM_PCH_CTL1); period = ig_rd(g, BLC_PWM_PCH_CTL2) >> 16; }
    else { ctl = ig_rd(g, BLC_PWM_CTL); period = ig_rd(g, BLC_PWM_FREQ); }
    if (!(ctl & BLC_PWM_ENABLE)) { g->bl_off = "the PCH PWM is off (the panel may use DPCD/AUX backlight control)"; return; }
    if (period < 256) { g->bl_off = "PWM period too small"; return; }
    g->bl = kind;
    g->bl_period = period;
    g->bl_invert = (ctl & BLC_PWM_POLARITY) ? 1 : 0;
    g->bl_min = period / 100 ? period / 100 : 1;
    g->d.set_backlight = intel_set_backlight;
}

int intel_set_backlight(display_t *d, int level)
{
    igpu *g = d->priv;
    if (!g || g->bl == BL_NONE) return -1;
    if (level >= 0) hw_set_duty(g, intel_bl_duty_for(g->bl_period, g->bl_min, level));
    return intel_bl_level_for(g->bl_period, g->bl_min, hw_duty(g));
}

void intel_backlight_report(igpu *g)
{
    if (g->bl == BL_NONE) { kprintf("  backlight: none (%s)\n", g->bl_off ? g->bl_off : "?"); return; }
    u32 duty = hw_duty(g);
    kprintf("  backlight: %s PWM, period %u, duty %u%s = level %d%%\n", g->bl == BL_LPT ? "BLC_PWM_PCH_CTL1/2" : "BLC_PWM_CTL/FREQ/DUTY",
            g->bl_period, duty, g->bl_invert ? " (inverted polarity)" : "", intel_bl_level_for(g->bl_period, g->bl_min, duty));
}
