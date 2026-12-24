/*
 * power_sys.c - what power.c asks of the kernel (the power_os_* functions),
 * the system calls behind the Win32 power API, and the "power" shell command.
 *
 *   power_os_changed   log, WM_POWERBROADCAST(PBT_APMPOWERSTATUSCHANGE) to
 *                      every top-level window, the tray battery redrawn
 *   power_os_display   the screen off / on (lid, standby): the desktop blanks
 *                      itself (win32/gui wm_screen_power); the text console is
 *                      painted black and redrawn afterwards
 *   power_os_shutdown  an orderly shutdown: WM_POWERBROADCAST is not enough to
 *                      stop programs yet, so: registry and file systems are
 *                      flushed (sys_reset), then \_PTS(5) and S5 (acpi.c)
 *
 * System calls 0x1D00..0x1D0F (win32/power/user/power.c: kernel32
 * GetSystemPowerStatus, powrprof CallNtPowerInformation, SetSuspendState):
 *   0x1D00  NtPowerStatus(SYSTEM_POWER_STATUS *out)
 *   0x1D01  NtPowerBatteryState(SYSTEM_BATTERY_STATE *out)
 *   0x1D02  NtPowerAction(action)        1 sleep (S3; returns when awake again; or standby),
 *                                        2 shut down, 3 display off, 4 display on
 *   0x1D03  NtPowerCaps(SYSTEM_POWER_CAPABILITIES *out, size)
 *
 * Sleep is S3 (sleep.c) when every device in use can come back from it.
 * Otherwise standby ("modern standby lite"): the screen goes
 * off, the ACPI worker polls every 30 s instead of every 2 s, the CPUs sit in
 * hlt in the idle loop as always. Any key, mouse movement or the power
 * button ends it.
 */
#include "../../src/core.h"
#include "aml_int.h"
#include "acpi.h"

void wm_power_broadcast(u32 wparam) __attribute__((weak));
int  wm_screen_power(int on) __attribute__((weak));
extern void (*volatile input_activity_hook)(void) __attribute__((weak));

#define PBT_APMPOWERSTATUSCHANGE 0x000A
#define PBT_APMSUSPEND           0x0004
#define PBT_APMRESUMEAUTOMATIC   0x0012
#define PBT_APMBATTERYLOW        0x0009

static int console_blank;
static volatile int in_standby;
static volatile int shutting_down;

static void describe(const acpi_power_state_t *s, char *buf, int size)
{
    int k = 0;
    k += fmt_snprintf(buf + k, (size_t)(size - k), "AC %s", s->ac_online == 1 ? "online" : s->ac_online == 0 ? "offline" : "unknown");
    if (s->percent >= 0) {
        k += fmt_snprintf(buf + k, (size_t)(size - k), ", battery %d%% %s", s->percent, s->charging ? "charging" : s->discharging ? "discharging" : "idle");
        if (s->minutes_left >= 0) k += fmt_snprintf(buf + k, (size_t)(size - k), " (%d:%02d %s)", s->minutes_left / 60, s->minutes_left % 60, s->charging ? "to full" : "left");
        if (s->critical) k += fmt_snprintf(buf + k, (size_t)(size - k), " CRITICAL");
    } else k += fmt_snprintf(buf + k, (size_t)(size - k), ", no battery");
    if (s->lid_open >= 0) fmt_snprintf(buf + k, (size_t)(size - k), ", lid %s", s->lid_open ? "open" : "closed");
}

void power_os_changed(const acpi_power_state_t *s, int what)
{
    char b[160];
    describe(s, b, sizeof b);
    char w[40];
    fmt_snprintf(w, sizeof w, "%s%s%s%s", (what & POWER_CH_STATUS) ? "+status" : "", (what & POWER_CH_LID) ? "+lid" : "",
                 (what & POWER_CH_THERMAL) ? "+thermal" : "", (what & POWER_CH_LOW) ? "+LOW" : "");
    klog("power", "%s: %s\n", w + 1, b);
    if (!wm_power_broadcast) return;
    if (what & (POWER_CH_STATUS | POWER_CH_LOW)) wm_power_broadcast(PBT_APMPOWERSTATUSCHANGE);
    if (what & POWER_CH_LOW) wm_power_broadcast(PBT_APMBATTERYLOW);
}

void power_os_display(int on)
{
    klog("power", "display %s\n", on ? "on" : "off");
    if (wm_screen_power && wm_screen_power(on)) return;
    /* the text console owns the screen */
    const fb_info_t *fb = fb_get();
    if (!fb || !fb->base) return;
    if (!on) {
        con_release_screen(1);
        console_blank = 1;
        for (u32 y = 0; y < fb->height; y++) memset((u32 *)fb->base + (u64)y * fb->stride, 0, (size_t)fb->width * 4);
        display_t *d = display_primary();
        display_rect_t all = { 0, 0, (int)fb->width, (int)fb->height };
        if (d && d->present) d->present(d, &all, 1);
    } else if (console_blank) {
        console_blank = 0;
        con_release_screen(0);
    }
}

static void shutdown_thread(void *arg)
{
    (void)arg;
    if (wm_power_broadcast) { wm_power_broadcast(PBT_APMSUSPEND); sleep_ms(100); }
    kapi_power(1);
}

void power_os_shutdown(const char *why)
{
    if (__sync_lock_test_and_set(&shutting_down, 1)) return;
    klog("power", "%s: shutting down\n", why);
    /* not in the ACPI worker itself: sys_reset evaluates \_PTS and must find the worker free */
    kthread_create("shutdown", shutdown_thread, NULL);
}

/* any key or mouse movement ends standby (devices.c input_push calls this, also from interrupt handlers) */
static void input_activity(void)
{
    if (in_standby) { in_standby = 0; power_want_standby = 2; power_kick(); }
}

static void standby_request(int enter)
{
    in_standby = enter;
    power_want_standby = enter ? 1 : 2;
    power_kick();
}

void power_os_standby(void) { standby_request(1); }

/* ---- system calls -------------------------------------------------------------------------- */
typedef struct { u8 ac, flag, percent, saver; u32 life, full_life; } sys_power_status;
typedef struct {
    u8 ac, present, charging, discharging, spare[3], tag;
    u32 max_capacity, remaining, rate, est_time, alert1, alert2;
} sys_battery_state;

static u64 sc_status(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    acpi_power_state_t s;
    power_get(&s);
    sys_power_status o;
    memset(&o, 0, sizeof o);
    o.ac = s.ac_online == 1 ? 1 : s.ac_online == 0 ? 0 : (s.percent >= 0 && s.discharging ? 0 : s.n_ac || s.percent >= 0 ? 255 : 1);
    if (s.percent < 0) { o.flag = s.n_batteries ? 128 : 128; o.percent = 255; }       /* no system battery */
    else {
        o.percent = (u8)s.percent;
        o.flag = (u8)((s.percent > 66 ? 1 : 0) | (s.percent < 33 ? 2 : 0) | (s.percent < 5 || s.critical ? 4 : 0) | (s.charging ? 8 : 0));
    }
    o.life = (s.discharging && s.minutes_left >= 0) ? (u32)s.minutes_left * 60 : 0xFFFFFFFF;
    o.full_life = 0xFFFFFFFF;
    if (o.ac == 1) o.life = 0xFFFFFFFF;
    return copy_to_user((void *)a1, &o, sizeof o) ? 0 : 1;
}

static u64 sc_battery(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    acpi_power_state_t s;
    power_get(&s);
    sys_battery_state o;
    memset(&o, 0, sizeof o);
    o.ac = s.ac_online != 0;
    u64 full = 0, rem = 0, rate = 0, a1v = 0, a2v = 0;
    for (int i = 0; i < s.n_batteries; i++) {
        acpi_battery_t *b = &s.bat[i];
        if (!b->present) continue;
        o.present = 1;
        u32 f = (b->full_capacity && b->full_capacity != 0xFFFFFFFF) ? b->full_capacity : b->design_capacity;
        if (f != 0xFFFFFFFF) full += f;
        if (b->remaining != 0xFFFFFFFF) rem += b->remaining;
        if (b->rate != 0xFFFFFFFF) rate += b->rate;
        if (b->low != 0xFFFFFFFF) a1v += b->low;
        if (b->warn != 0xFFFFFFFF) a2v += b->warn;
    }
    o.charging = (u8)s.charging; o.discharging = (u8)s.discharging;
    o.max_capacity = (u32)full; o.remaining = (u32)rem;
    o.rate = s.discharging ? (u32)-(s32)rate : (u32)rate;         /* Windows: negative while discharging */
    o.est_time = (s.discharging && s.minutes_left >= 0) ? (u32)s.minutes_left * 60 : 0xFFFFFFFF;
    o.alert1 = (u32)a1v; o.alert2 = (u32)a2v;
    return copy_to_user((void *)a1, &o, sizeof o) ? 0xC0000005u : 0;
}

static u64 sc_action(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    switch (a1) {
    case 1: if (power_os_sleep("requested by a program", 0)) power_os_sleep_wait(); else standby_request(1); return 1;
    case 2: power_os_shutdown("requested by a program"); return 1;
    case 3: standby_request(1); return 1;
    case 4: standby_request(0); return 1;
    }
    return 0;
}

static u64 sc_caps(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    /* SYSTEM_POWER_CAPABILITIES (76 bytes): the BOOLEANs we can answer */
    u8 c[76];
    acpi_power_state_t s;
    power_get(&s);
    memset(c, 0, sizeof c);
    c[0] = !(acpi_fadt.flags & FADT_PWR_BUTTON) || s.n_buttons;   /* PowerButtonPresent */
    c[1] = !(acpi_fadt.flags & FADT_SLP_BUTTON);                  /* SleepButtonPresent */
    c[2] = s.n_lids > 0;                                          /* LidPresent */
    c[3] = 1;                                                     /* SystemS1 (our standby) */
    char why[160];
    c[5] = !acpi_s3_blocked(why, sizeof why);                     /* SystemS3 */
    c[7] = aml_exists(NULL, "\\_S5_");                            /* SystemS5 */
    c[13] = s.n_thermal > 0;                                      /* ThermalControl */
    c[18] = 1;                                                    /* AoAc-like standby */
    c[24] = s.n_batteries > 0;                                    /* SystemBatteriesPresent */
    if (a2 > sizeof c) a2 = sizeof c;
    return copy_to_user((void *)a1, c, a2) ? 0xC0000005u : 0;
}

/* ---- shell ---------------------------------------------------------------------------------- */
static void cmd_power(const char *args)
{
    while (*args == ' ') args++;
    acpi_power_state_t s;
    power_get(&s);
    if (!strncmp(args, "lid ", 4)) {
        int a = !strncmp(args + 4, "nothing", 7) ? POWER_LID_NOTHING : !strncmp(args + 4, "sleep", 5) ? POWER_LID_SLEEP : POWER_LID_DISPLAY_OFF;
        power_set_lid_action(a);
        kprintf("lid close: %s\n", a == POWER_LID_NOTHING ? "do nothing" : a == POWER_LID_SLEEP ? "sleep (S3)" : "turn the display off");
        return;
    }
    if (!strncmp(args, "sleep", 5)) {
        u32 sec = 0;
        for (const char *p = args + 5; *p == ' ' || (*p >= '0' && *p <= '9'); p++) if (*p != ' ') sec = sec * 10 + (u32)(*p - '0');
        if (power_os_sleep("power sleep", sec)) power_os_sleep_wait(); else standby_request(1);
        return;
    }
    if (!strncmp(args, "s3", 2)) {
        char why[160];
        if (!strncmp(args + 2, " dry", 4)) { if (power_os_sleep_dry()) power_os_sleep_wait(); return; }
        if (acpi_s3_blocked(why, sizeof why)) kprintf("S3 (suspend to RAM) is not possible: %s\n", why);
        else kprintf("S3 (suspend to RAM) is possible; slept %u time(s)\n", power_os_sleep_count());
        return;
    }
    if (!strncmp(args, "standby", 7)) { kprintf("standby: display off, slow polling; a key, the mouse or the power button wakes\n"); standby_request(1); return; }
    if (!strncmp(args, "wake", 4)) { standby_request(0); return; }
    if (!strncmp(args, "off", 3)) { power_os_shutdown("power off command"); sleep_ms(5000); return; }
    if (!strncmp(args, "refresh", 7)) { power_want_refresh = 1; power_kick(); sleep_ms(300); power_get(&s); }
    else if (!strncmp(args, "poll ", 5)) {
        u32 v = 0;
        for (const char *p = args + 5; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u32)(*p - '0');
        power_set_poll(v);
        kprintf("power devices are polled every %u ms\n", v < 100 ? 100 : v);
        return;
    } else if (*args) { kprintf("power [refresh] | sleep [SECONDS] | s3 [dry] | lid nothing|off|sleep | standby | wake | off | poll MS\n"); return; }

    char b[160];
    describe(&s, b, sizeof b);
    kprintf("Power: %s\n", b);
    for (int i = 0; i < s.n_batteries; i++) {
        acpi_battery_t *t = &s.bat[i];
        const char *u = t->power_unit_mw ? "mWh" : "mAh", *ur = t->power_unit_mw ? "mW" : "mA";
        if (!t->present) { kprintf("  battery %s: not present\n", t->name); continue; }
        kprintf("  battery %s: %d%%, %u of %u %s (design %u), %s", t->name, t->percent, t->remaining, t->full_capacity, u, t->design_capacity,
                (t->state & 4) ? "critical" : (t->state & 2) ? "charging" : (t->state & 1) ? "discharging" : "idle");
        if (t->rate != 0xFFFFFFFF) kprintf(" at %u %s", t->rate, ur);
        if (t->voltage != 0xFFFFFFFF) kprintf(", %u.%03u V", t->voltage / 1000, t->voltage % 1000);
        if (t->minutes_left >= 0) kprintf(", %d:%02d %s", t->minutes_left / 60, t->minutes_left % 60, (t->state & 2) ? "to full" : "left");
        kprintf("\n    %s \"%s\" serial %s, %s%s; warning at %u, low at %u %s", t->oem, t->model, t->serial, t->type, t->extended ? " (_BIX)" : " (_BIF)", t->warn, t->low, u);
        if (t->extended) kprintf(", %u cycles", t->cycle_count);
        kprintf("\n");
    }
    if (s.n_ac) kprintf("  AC adapter: %s\n", s.ac_online == 1 ? "online" : "offline");
    if (s.n_lids) kprintf("  lid: %s (close: %s)\n", s.lid_open ? "open" : "closed", s.lid_action == POWER_LID_NOTHING ? "do nothing" : s.lid_action == POWER_LID_SLEEP ? "sleep" : "display off");
    for (int i = 0; i < s.n_thermal; i++) {
        acpi_thermal_t *z = &s.tz[i];
        int c = z->temp_dk - 2732;
        kprintf("  thermal zone %s: %d.%d C", z->name, c / 10, c < 0 ? -c % 10 : c % 10);
        if (z->crit_dk) kprintf(", critical at %d C", (z->crit_dk - 2732) / 10);
        if (z->psv_dk) kprintf(", passive cooling at %d C", (z->psv_dk - 2732) / 10);
        kprintf("\n");
    }
    kprintf("  buttons: power %s%s, %d button device(s); display %s%s\n", (acpi_fadt.flags & FADT_PWR_BUTTON) ? "(control method)" : "fixed",
            (acpi_fadt.flags & FADT_SLP_BUTTON) ? "" : ", sleep fixed", s.n_buttons, s.display_off ? "off" : "on", s.standby ? ", standby" : "");
}

void power_sys_init(void)
{
    ksyscall_register(0x1D00, sc_status);
    ksyscall_register(0x1D01, sc_battery);
    ksyscall_register(0x1D02, sc_action);
    ksyscall_register(0x1D03, sc_caps);
    if (&input_activity_hook) input_activity_hook = input_activity;
    kapi_shell_command("power", "power [sleep [SECONDS] | s3 | lid nothing|off|sleep | standby | off | poll MS]  battery, AC, lid, sleep", cmd_power);
}
