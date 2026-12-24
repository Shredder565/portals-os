/*
 * power.c - ACPI power devices and the power policy.
 *
 *   PNP0C0A  control method battery: _BIX (or _BIF) for the static data,
 *            _BST for state / rate / remaining capacity / voltage
 *   ACPI0003 AC adapter: _PSR
 *   PNP0C0D  lid: _LID (non-zero = open)
 *   PNP0C0C / PNP0C0E  power / sleep button devices (Notify 0x80), besides
 *            the fixed buttons of PM1 (acpi_ev.c)
 *   ThermalZone: _TMP, _CRT, _HOT, _PSV (tenths of a kelvin)
 *
 * State changes arrive as Notify (0x80 status, 0x81 information) from the
 * firmware's EC/GPE methods; power_refresh() also polls (firmware that
 * forgets to notify, and batteries simply draining). Every visible change
 * bumps `generation` and is reported through power_os_changed (kernel:
 * WM_POWERBROADCAST, tray icon).
 *
 * Policy: power button -> orderly shutdown (S5); sleep button -> suspend to
 * RAM (S3, sleep.c), or if something in the machine cannot come back from
 * it, standby (modern-standby-lite: display off, CPUs idle in hlt, slow
 * polling; a key, the mouse or a button wakes it); lid close -> nothing,
 * display off or sleep (configurable); critical battery or temperature ->
 * shutdown.
 */
#include "aml_int.h"
#include "acpi.h"

static acpi_power_state_t S;
static aml_node *ac_dev[2], *lid_dev[2], *btn_dev[4];
static int btn_kind[4];
static int scanned;

static void copy_str(aml_obj *pkg, u32 i, char *out, int size)
{
    aml_obj *e = aml_pkg_elem(pkg, i);
    out[0] = 0;
    if (!e) return;
    if (e->type == AML_STR) fmt_snprintf(out, (size_t)size, "%s", e->str.ptr);
    else if (e->type == AML_BUF) { u32 n = e->buf.len < (u32)size - 1 ? e->buf.len : (u32)size - 1; memcpy(out, e->buf.ptr, n); out[n] = 0; }
    else if (e->type == AML_INT) fmt_snprintf(out, (size_t)size, "%llu", e->ival);
    for (int k = (int)strlen(out) - 1; k >= 0 && out[k] == ' '; k--) out[k] = 0;
}

static u32 pkg_u32(aml_obj *pkg, u32 i)
{
    u64 v;
    if (aml_pkg_int(pkg, i, &v)) return 0xFFFFFFFF;
    return (u32)v;
}

static void battery_info(acpi_battery_t *b)
{
    aml_obj *p = NULL;
    b->present = (aml_sta(b->dev) & 0x10) != 0;
    if (!b->present) return;
    if (aml_find(b->dev, "_BIX") && aml_eval(b->dev, "_BIX", NULL, 0, &p) == 0 && p && p->type == AML_PKG && p->pkg.n >= 20) {
        b->extended = 1;
        b->power_unit_mw = pkg_u32(p, 1) == 0;
        b->design_capacity = pkg_u32(p, 2); b->full_capacity = pkg_u32(p, 3); b->design_voltage = pkg_u32(p, 5);
        b->warn = pkg_u32(p, 6); b->low = pkg_u32(p, 7); b->cycle_count = pkg_u32(p, 8);
        copy_str(p, 16, b->model, sizeof b->model); copy_str(p, 17, b->serial, sizeof b->serial);
        copy_str(p, 18, b->type, sizeof b->type); copy_str(p, 19, b->oem, sizeof b->oem);
    } else {
        aml_unref(p); p = NULL;
        if (aml_eval(b->dev, "_BIF", NULL, 0, &p) == 0 && p && p->type == AML_PKG && p->pkg.n >= 13) {
            b->extended = 0;
            b->power_unit_mw = pkg_u32(p, 0) == 0;
            b->design_capacity = pkg_u32(p, 1); b->full_capacity = pkg_u32(p, 2); b->design_voltage = pkg_u32(p, 4);
            b->warn = pkg_u32(p, 5); b->low = pkg_u32(p, 6); b->cycle_count = 0;
            copy_str(p, 9, b->model, sizeof b->model); copy_str(p, 10, b->serial, sizeof b->serial);
            copy_str(p, 11, b->type, sizeof b->type); copy_str(p, 12, b->oem, sizeof b->oem);
        }
    }
    aml_unref(p);
}

static void battery_state(acpi_battery_t *b)
{
    int was = b->present;
    b->present = (aml_sta(b->dev) & 0x10) != 0;
    if (b->present && !was) battery_info(b);
    b->percent = -1; b->minutes_left = -1;
    if (!b->present) { b->state = 0; b->rate = b->remaining = b->voltage = 0xFFFFFFFF; return; }
    aml_obj *p = NULL;
    if (aml_eval(b->dev, "_BST", NULL, 0, &p) == 0 && p && p->type == AML_PKG && p->pkg.n >= 4) {
        b->state = pkg_u32(p, 0); b->rate = pkg_u32(p, 1); b->remaining = pkg_u32(p, 2); b->voltage = pkg_u32(p, 3);
        if (b->state == 0xFFFFFFFF) b->state = 0;
        if (b->rate != 0xFFFFFFFF && b->rate > 0x7FFFFFFF) b->rate = (u32)-(s32)b->rate;      /* some firmware reports a negative rate */
    }
    aml_unref(p);
    u32 full = (b->full_capacity && b->full_capacity != 0xFFFFFFFF) ? b->full_capacity : b->design_capacity;
    if (full && full != 0xFFFFFFFF && b->remaining != 0xFFFFFFFF) {
        u64 pc = ((u64)b->remaining * 100 + full / 2) / full;
        b->percent = pc > 100 ? 100 : (int)pc;
        if (b->rate && b->rate != 0xFFFFFFFF) {
            if (b->state & 1) b->minutes_left = (int)((u64)b->remaining * 60 / b->rate);
            else if ((b->state & 2) && full > b->remaining) b->minutes_left = (int)((u64)(full - b->remaining) * 60 / b->rate);
        }
    }
}

static int scan_cb(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    int t = aml_type(n);
    if (t == AML_THERMAL) {
        if (S.n_thermal < 8) { acpi_thermal_t *z = &S.tz[S.n_thermal++]; memset(z, 0, sizeof *z); z->zone = n; memcpy(z->name, aml_name(n), 5); }
        return 1;
    }
    if (t != AML_DEVICE) return 0;
    if (!aml_find(n, "_HID")) return 0;
    char hid[24] = "";
    aml_hid(n, hid, sizeof hid);
    int bat = !strcmp(hid, "PNP0C0A"), ac = !strcmp(hid, "ACPI0003"), lid = !strcmp(hid, "PNP0C0D");
    int pb = !strcmp(hid, "PNP0C0C"), sb = !strcmp(hid, "PNP0C0E");
    if (!bat && !ac && !lid && !pb && !sb) return 0;
    u32 sta = aml_sta(n);
    if (!(sta & 1) && !bat) return 1;                        /* not there (a battery bay may be empty: keep it) */
    if (bat && S.n_batteries < 4) {
        acpi_battery_t *b = &S.bat[S.n_batteries++];
        memset(b, 0, sizeof *b);
        b->dev = n; memcpy(b->name, aml_name(n), 5);
        b->percent = -1; b->minutes_left = -1;
        battery_info(b);
    } else if (ac && S.n_ac < 2) ac_dev[S.n_ac++] = n;
    else if (lid && S.n_lids < 2) lid_dev[S.n_lids++] = n;
    else if ((pb || sb) && S.n_buttons < 4) { btn_kind[S.n_buttons] = pb ? ACPI_EV_POWER_BUTTON : ACPI_EV_SLEEP_BUTTON; btn_dev[S.n_buttons++] = n; }
    return 1;
}

static void thermal_read(acpi_thermal_t *z)
{
    u64 v;
    z->temp_dk = aml_eval_int(z->zone, "_TMP", &v) == 0 ? (int)v : 0;
    if (!z->crit_dk && aml_find(z->zone, "_CRT") && aml_eval_int(z->zone, "_CRT", &v) == 0) z->crit_dk = (int)v;
    if (!z->hot_dk && aml_find(z->zone, "_HOT") && aml_eval_int(z->zone, "_HOT", &v) == 0) z->hot_dk = (int)v;
    if (!z->psv_dk && aml_find(z->zone, "_PSV") && aml_eval_int(z->zone, "_PSV", &v) == 0) z->psv_dk = (int)v;
}

/* all batteries together, as Windows' composite battery does */
static void summarize(void)
{
    u64 rem = 0, full = 0, rate = 0;
    int have = 0, chg = 0, dis = 0, crit = 0, pc_sum = 0, pc_n = 0, same_unit = 1, unit = -1;
    for (int i = 0; i < S.n_batteries; i++) {
        acpi_battery_t *b = &S.bat[i];
        if (!b->present) continue;
        have = 1;
        if (b->state & 2) chg = 1;
        if (b->state & 1) dis = 1;
        if (b->state & 4) crit = 1;
        if (unit < 0) unit = b->power_unit_mw; else if (unit != b->power_unit_mw) same_unit = 0;
        u32 f = (b->full_capacity && b->full_capacity != 0xFFFFFFFF) ? b->full_capacity : b->design_capacity;
        if (f && f != 0xFFFFFFFF && b->remaining != 0xFFFFFFFF) { rem += b->remaining; full += f; }
        if (b->rate && b->rate != 0xFFFFFFFF) rate += b->rate;
        if (b->percent >= 0) { pc_sum += b->percent; pc_n++; }
    }
    S.percent = -1; S.minutes_left = -1;
    if (have) {
        if (same_unit && full) { u64 pc = (rem * 100 + full / 2) / full; S.percent = pc > 100 ? 100 : (int)pc; }
        else if (pc_n) S.percent = pc_sum / pc_n;
        if (same_unit && rate) {
            if (dis) S.minutes_left = (int)(rem * 60 / rate);
            else if (chg && full > rem) S.minutes_left = (int)((full - rem) * 60 / rate);
        }
    }
    S.charging = chg && !dis; S.discharging = dis; S.critical = crit;
}

static int read_ac(void)
{
    if (!S.n_ac) return -1;
    int on = 0;
    for (int i = 0; i < S.n_ac; i++) { u64 v; if (aml_eval_int(ac_dev[i], "_PSR", &v) == 0 && v) on = 1; }
    return on;
}

static int read_lid(void)
{
    if (!S.n_lids) return -1;
    u64 v;
    if (aml_eval_int(lid_dev[0], "_LID", &v) < 0) return -1;
    return v != 0;
}

static void apply_lid(int open)
{
    if (S.lid_action == POWER_LID_NOTHING || S.standby) return;
    if (S.lid_action == POWER_LID_SLEEP && !open && power_os_sleep("lid closed", 0)) return;
    if (!open && !S.display_off) { S.display_off = 1; power_os_display(0); }
    else if (open && S.display_off) { S.display_off = 0; power_os_display(1); }
}

void power_scan(void)
{
    memset(&S, 0, sizeof S);
    S.lid_action = POWER_LID_DISPLAY_OFF;
    aml_walk(NULL, scan_cb, NULL);
    for (int i = 0; i < S.n_batteries; i++) battery_state(&S.bat[i]);
    for (int i = 0; i < S.n_thermal; i++) thermal_read(&S.tz[i]);
    S.ac_online = read_ac();
    S.lid_open = read_lid();
    summarize();
    S.generation = 1;
    scanned = 1;
}

/* Re-read everything; report what changed. */
int power_refresh(void)
{
    if (!scanned) return 0;
    int what = 0;
    int ac = read_ac(), lid = read_lid();
    if (ac != S.ac_online) { S.ac_online = ac; what |= POWER_CH_STATUS; }
    if (lid != S.lid_open) { S.lid_open = lid; what |= POWER_CH_LID; }
    int old_pc = S.percent, old_chg = S.charging, old_dis = S.discharging, old_crit = S.critical;
    int low_before = 0, low_after = 0;
    for (int i = 0; i < S.n_batteries; i++) {
        acpi_battery_t *b = &S.bat[i];
        int was = b->present;
        if (b->present && b->remaining != 0xFFFFFFFF && b->low != 0xFFFFFFFF && b->remaining <= b->low) low_before = 1;
        battery_state(b);
        if (b->present != was) what |= POWER_CH_STATUS;
        if (b->present && (b->state & 1) && b->remaining != 0xFFFFFFFF && b->low != 0xFFFFFFFF && b->remaining <= b->low) low_after = 1;
    }
    summarize();
    if (S.percent != old_pc || S.charging != old_chg || S.discharging != old_dis || S.critical != old_crit) what |= POWER_CH_STATUS;
    if ((low_after && !low_before) || (S.critical && !old_crit)) what |= POWER_CH_LOW;
    for (int i = 0; i < S.n_thermal; i++) {
        int old = S.tz[i].temp_dk;
        thermal_read(&S.tz[i]);
        if (old / 10 != S.tz[i].temp_dk / 10) what |= POWER_CH_THERMAL;
    }
    if (what) {
        S.generation++;
        if (what & POWER_CH_LID) apply_lid(S.lid_open);
        power_os_changed(&S, what);
    }
    for (int i = 0; i < S.n_thermal; i++)
        if (S.tz[i].crit_dk && S.tz[i].temp_dk >= S.tz[i].crit_dk) { power_os_shutdown("critical temperature"); break; }
    if (S.critical && S.discharging && S.ac_online != 1) power_os_shutdown("battery critically low");
    return what;
}

void power_get(acpi_power_state_t *out) { *out = S; }

void power_set_lid_action(int action)
{
    S.lid_action = action;
    if (action == POWER_LID_NOTHING && S.display_off && !S.standby) { S.display_off = 0; power_os_display(1); }
    else if (S.lid_open == 0) apply_lid(0);
}

void power_standby(int enter)
{
    if (enter && !S.standby) {
        S.standby = 1;
        if (!S.display_off) { S.display_off = 1; power_os_display(0); }
        S.generation++;
    } else if (!enter && S.standby) {
        S.standby = 0;
        if (S.display_off && !(S.lid_open == 0 && S.lid_action != POWER_LID_NOTHING)) { S.display_off = 0; power_os_display(1); }
        S.generation++;
    }
}

void power_fixed_event(int event)
{
    if (event == ACPI_EV_POWER_BUTTON) {
        if (S.standby) power_standby(0);                     /* the button wakes a sleeping machine first */
        else power_os_shutdown("power button");
    } else if (event == ACPI_EV_SLEEP_BUTTON) {
        if (S.standby) power_standby(0);
        else if (!power_os_sleep("sleep button", 0)) power_standby(1);
    }
}

void power_notify(aml_node *dev, u32 value, void *ctx)
{
    (void)ctx;
    if (!scanned) return;
    for (int i = 0; i < S.n_buttons; i++)
        if (btn_dev[i] == dev) { if (value == 0x80) power_fixed_event(btn_kind[i]); return; }
    for (int i = 0; i < S.n_batteries; i++)
        if (S.bat[i].dev == dev) { if (value == 0x81 || value == 0x82) battery_info(&S.bat[i]); power_refresh(); return; }
    for (int i = 0; i < S.n_ac; i++) if (ac_dev[i] == dev) { power_refresh(); return; }
    for (int i = 0; i < S.n_lids; i++) if (lid_dev[i] == dev) { power_refresh(); return; }
    for (int i = 0; i < S.n_thermal; i++)
        if (S.tz[i].zone == dev) {
            if (value == 0x81) S.tz[i].crit_dk = S.tz[i].hot_dk = S.tz[i].psv_dk = 0;   /* trip points changed */
            power_refresh();
            return;
        }
}

int acpi_power_tray(int *percent, int *charging, int *ac_online)
{
    if (!scanned) return 0;
    int have = 0;
    for (int i = 0; i < S.n_batteries; i++) if (S.bat[i].present) have = 1;
    if (percent) *percent = S.percent;
    if (charging) *charging = S.charging;
    if (ac_online) *ac_online = S.ac_online;
    return have;
}
