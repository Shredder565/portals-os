/*
 * sleep.c - suspend to RAM (ACPI S3): when, with the firmware, and why we
 * woke up. The machine's side - threads, devices, CPUs - is src/suspend.c.
 *
 * power_os_sleep(why, seconds): S3 if everything in use can come back from
 * it, else a message that names what cannot, and the display-off standby of
 * power.c. A thread of its own does the work:
 *   WM_POWERBROADCAST(PBT_APMSUSPEND) to the programs, registry written,
 *   screen off, \_TTS(3)
 *   s3_run: drivers and threads stopped, then
 *     sleep_prepare  \_PTS(3), GPEs off, wake-up events on: power button,
 *                    RTC alarm, the GPEs of _PRW devices that are a lid, a
 *                    button or a keyboard (with their _PSW/_DSW)
 *     sleep_enter    the wake vector into the FACS, PM1 SLP_TYP + SLP_EN
 *                    (\_GTS and \_BFS were removed from ACPI in 5.0A; not run)
 *     sleep_woke     the wake reason from PM1 status and GPE status, before
 *                    anything clears it; ACPI mode on again if it was lost
 *     sleep_awake    \_WAK(3), before the devices are programmed
 *   events on, \_TTS(0), the screen, PBT_APMRESUMEAUTOMATIC, and
 *   PBT_APMRESUMESUSPEND if a person woke it.
 *
 * The AML interpreter's lock is held from before the threads stop until
 * after \_WAK: no other method can be in the middle of something.
 */
#include "../../src/core.h"
#include "aml_int.h"
#include "acpi.h"

void wm_power_broadcast(u32 wparam) __attribute__((weak));
void cm_shutdown(void);                                     /* writes the registry's changes */

#define PM1_PWRBTN (1u << 8)
#define PM1_SLPBTN (1u << 9)
#define PM1_RTC    (1u << 10)
#define PM1_WAK    (1u << 15)

static volatile int sleeping;                               /* the thread is at work */
static kevent_t done_ev;
static int done_ready;
static u16 typa, typb;
static u32 alarm_s;                                         /* RTC wake-up after that many seconds */
static volatile u32 wake_pm1;
static u32 count;                                           /* times slept */
static int dry;                                             /* power_os_sleep_dry: everything but falling asleep */

/* ---- wake-up devices (_PRW) ------------------------------------------------------------ */
#define MAX_WAKE 16
static struct { aml_node *dev; int gpe; u8 fired; } wk[MAX_WAKE];
static int n_wk;
static char wake_dev[80];

static int prw_cb(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    if (aml_type(n) != AML_DEVICE || !aml_exists(n, "_PRW")) return 0;
    char hid[24] = "";
    if (!aml_exists(n, "_HID") || aml_hid(n, hid, sizeof hid)) return 0;
    if (strcmp(hid, "PNP0C0D") && strcmp(hid, "PNP0C0C") && strcmp(hid, "PNP0C0E") && strncmp(hid, "PNP03", 5)) return 0;
    aml_obj *p = NULL;
    u64 gpe = 0, deepest = 0;
    if (aml_eval(n, "_PRW", NULL, 0, &p) == 0 && p && !aml_pkg_int(p, 0, &gpe) && !aml_pkg_int(p, 1, &deepest) && deepest >= 3 && gpe < 256 && n_wk < MAX_WAKE) {
        wk[n_wk].dev = n; wk[n_wk].gpe = (int)gpe; wk[n_wk].fired = 0;
        n_wk++;
    }
    aml_unref(p);
    return 0;
}

static void arm_devices(int on)
{
    for (int i = 0; i < n_wk; i++) {
        aml_obj *a[3] = { aml_new_int((u64)on), aml_new_int(on ? 3 : 0), aml_new_int(0) };
        if (aml_exists(wk[i].dev, "_DSW")) aml_eval(wk[i].dev, "_DSW", a, 3, NULL);
        else if (aml_exists(wk[i].dev, "_PSW")) aml_eval(wk[i].dev, "_PSW", a, 1, NULL);
        for (int k = 0; k < 3; k++) aml_unref(a[k]);
    }
}

static void eval1(const char *m, u64 v)
{
    if (!aml_exists(NULL, m)) return;
    aml_obj *a = aml_new_int(v);
    aml_eval(NULL, m, &a, 1, NULL);
    aml_unref(a);
}

/* ---- the RTC alarm --------------------------------------------------------------------- */
static void rtc_alarm(u32 seconds)
{
    u8 b = cmos_read(0x0B);
    cmos_write(0x0B, b & ~0x20);
    (void)cmos_read(0x0C);                                  /* acknowledge an old one */
    if (!seconds) return;
    if (seconds > 86399) seconds = 86399;                   /* the alarm has no date */
    u32 t = (u32)((rtc_seconds() + seconds) % 86400);
    u8 v[3] = { (u8)(t % 60), (u8)(t / 60 % 60), (u8)(t / 3600) }, pm = 0;
    if (!(b & 2)) { pm = v[2] >= 12 ? 0x80 : 0; v[2] = (u8)(v[2] % 12 ? v[2] % 12 : 12); }
    for (int i = 0; i < 3; i++) cmos_write((u8)(1 + 2 * i), (u8)(((b & 4) ? v[i] : (v[i] / 10) << 4 | v[i] % 10) | (i == 2 ? pm : 0)));
    cmos_write(0x0B, (u8)(b | 0x20));
}

/* ---- s3_run's four calls ------------------------------------------------------------------- */
static int sleep_prepare(void)
{
    n_wk = 0;
    aml_walk(NULL, prw_cb, NULL);
    if (acpi_sleep_prepare(3, &typa, &typb)) return -1;     /* \_S3_, \_PTS(3); every event off and acknowledged */
    arm_devices(1);
    for (int i = 0; i < n_wk; i++) acpi_gpe_wake(wk[i].gpe, 1);
    rtc_alarm(alarm_s);
    acpi_pm1_wake(PM1_PWRBTN | (alarm_s ? PM1_RTC : 0));
    return 0;
}

static void sleep_enter(void)                               /* interrupts off, nothing else runs */
{
    if (dry) return;
    acpi_set_wake_vector(s3_wake_vector());
    __asm__ volatile("wbinvd" ::: "memory");
    acpi_sleep_enter(typa, typb);
    for (int i = 0; i < 3000 && !(acpi_pm1_status() & PM1_WAK); i++) udelay(1000);   /* we should not get far here */
}

static void sleep_woke(int slept)                           /* interrupts off */
{
    (void)slept;
    acpi_set_wake_vector(0);
    wake_pm1 = acpi_pm1_status();
    wake_dev[0] = 0;
    for (int i = 0; i < n_wk; i++) wk[i].fired = (u8)acpi_gpe_status(wk[i].gpe);
    acpi_mode_on();
    acpi_pm1_wake(0);                                       /* (the button that woke us is not a request to shut down) */
}

static void sleep_awake(int slept)                          /* interrupts on, only this thread runs */
{
    for (int i = 0; i < n_wk; i++) acpi_gpe_wake(wk[i].gpe, 0);
    (void)slept;
    eval1("\\_WAK", 3);                                     /* also when it did not work out: \_PTS has run */
    arm_devices(0);
    eval1("\\_SI._SST", 1);
    rtc_alarm(0);
    acpi_ev_enable();
}

static const char *wake_reason(int *person)
{
    *person = 1;
    for (int i = 0; i < n_wk; i++) if (wk[i].fired) { aml_path(wk[i].dev, wake_dev, sizeof wake_dev); return wake_dev; }
    if (alarm_s && (wake_pm1 & PM1_RTC)) { *person = 0; return "the RTC alarm"; }
    if (wake_pm1 & PM1_PWRBTN) return "the power button (or the machine's own wake-up switch)";
    if (wake_pm1 & PM1_SLPBTN) return "the sleep button";
    *person = 0;
    return "an event the firmware does not name";
}

/* ---- the thread ------------------------------------------------------------------------------ */
/* Why S3 is not possible (1), or 0. */
int acpi_s3_blocked(char *buf, size_t size)
{
    aml_obj *p = NULL;
    u64 v;
    if (!acpi_ready() || !acpi_fadt.valid || (acpi_fadt.flags & FADT_HW_REDUCED) || !acpi_fadt.pm1a_cnt) { fmt_snprintf(buf, size, "no ACPI sleep registers"); return 1; }
    int has = aml_eval(NULL, "\\_S3_", NULL, 0, &p) == 0 && p && !aml_pkg_int(p, 0, &v);
    aml_unref(p);
    if (!has) { fmt_snprintf(buf, size, "the firmware does not offer it (no \\_S3)"); return 1; }
    if (acpi_set_wake_vector(0)) { fmt_snprintf(buf, size, "the firmware has no FACS table"); return 1; }
    return s3_blocked(buf, size);
}

static void sleep_thread(void *arg)
{
    (void)arg;
    char err[160] = "";
    if (wm_power_broadcast) { wm_power_broadcast(0x0004 /* PBT_APMSUSPEND */); sleep_ms(500); }   /* they may save something */
    cm_shutdown();
    power_os_display(0);
    aml_os_lock();
    eval1("\\_TTS", 3);
    klog("power", "S3: going to sleep%s\n", alarm_s ? " (the RTC alarm will wake it)" : "");
    u64 t0 = rtc_seconds();
    int r = s3_run(sleep_prepare, sleep_enter, sleep_woke, sleep_awake, err, sizeof err);
    u64 slept = rtc_seconds() - t0;
    eval1("\\_TTS", 0);
    aml_os_unlock();
    int person;
    const char *why = wake_reason(&person);
    power_os_display(1);
    if (dry) klog("power", "S3 dry run: every device and CPU was stopped and started again; the machine did not sleep\n");
    else if (r) klog("power", "S3 failed: %s; display-off standby instead\n", err);
    else { count++; klog("power", "S3: awake after %llu s, woken by %s (PM1 status 0x%x)\n", slept, why, wake_pm1); }
    if (wm_power_broadcast) {
        wm_power_broadcast(0x0012 /* PBT_APMRESUMEAUTOMATIC */);
        if (!r && person) wm_power_broadcast(0x0007 /* PBT_APMRESUMESUSPEND */);
    }
    power_want_refresh = 1;                                 /* battery, AC, lid: look now */
    power_kick();
    if (r && !dry) power_os_standby();
    dry = 0;
    sleeping = 0;
    kevent_set(&done_ev);
}

int power_os_sleep(const char *why, u32 seconds)
{
    char b[160];
    if (__sync_lock_test_and_set(&sleeping, 1)) return 1;    /* on its way already */
    if (!done_ready) { kevent_init(&done_ev, 1, 0); done_ready = 1; }
    if (acpi_s3_blocked(b, sizeof b)) {
        klog("power", "%s: S3 is not possible: %s; display-off standby instead\n", why, b);
        sleeping = 0;
        return 0;
    }
    klog("power", "%s: suspending to RAM\n", why);
    alarm_s = seconds;
    kevent_reset(&done_ev);
    if (kthread_create("suspend", sleep_thread, NULL) < 0) { sleeping = 0; return 0; }
    return 1;
}

/* All of it without falling asleep: do the drivers come back? (like Linux' pm_test) */
int power_os_sleep_dry(void)
{
    if (sleeping) return 0;
    dry = 1;
    if (power_os_sleep("dry run", 0)) return 1;
    dry = 0;
    return 0;
}

/* Wait until the machine is awake again (SetSuspendState returns then). */
void power_os_sleep_wait(void) { if (done_ready) while (sleeping && kevent_wait(&done_ev, 1000) >= 0) ; }
u32  power_os_sleep_count(void) { return count; }
