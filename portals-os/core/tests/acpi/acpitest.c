/*
 * acpitest.c - host test of the ACPI drivers above the interpreter
 * (acpi_ev.c, ec.c, power.c, acpi_pci.c) with asl/laptop.asl and simulated
 * hardware: the PM1 event/control registers, one GPE block, an embedded
 * controller on ports 0x62/0x66 with its RAM and query queue, and PCI
 * configuration space. What the kernel's SCI handler and worker thread do is
 * done by sci() here: acpi_ev_sci() then acpi_ev_process().
 *
 *   acpitest laptop.aml
 */
#include "host.h"
#include "acpi.h"

static int fails, passes;
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- simulated chipset ---- */
#define PM1_EVT 0x400
#define PM1_CNT 0x404
#define GPE0    0x420           /* 4 status bytes, 4 enable bytes */
static u16 pm1_sts, pm1_en, pm1_cnt = 1;      /* SCI_EN */
static u8  gpe_sts[4], gpe_en[4];
static u16 pm1_cnt_writes[8]; static int n_cnt_writes;
/* the EC */
static u8  ec_ram[256], ec_status, ec_out, ec_cmd, ec_step, ec_addr;
static u8  ec_q[8]; static int ec_nq;
static int ec_dead;             /* stops answering (timeout test) */

static void ec_raise(u8 query)
{
    ec_q[ec_nq++] = query;
    ec_status |= 0x20;                           /* SCI_EVT */
    gpe_sts[0x17 / 8] |= 1 << (0x17 % 8);
}

static u64 io_read(u32 port, int width)
{
    (void)width;
    switch (port) {
    case PM1_EVT: return pm1_sts;
    case PM1_EVT + 2: return pm1_en;
    case PM1_CNT: return pm1_cnt;
    case 0x62: ec_status &= (u8)~1; return ec_out;
    case 0x66: return ec_dead ? 0x02 : ec_status;
    }
    if (port >= GPE0 && port < GPE0 + 4) return gpe_sts[port - GPE0];
    if (port >= GPE0 + 4 && port < GPE0 + 8) return gpe_en[port - GPE0 - 4];
    return 0xFF;
}

static void io_write(u32 port, int width, u64 v)
{
    (void)width;
    if (port == PM1_EVT) pm1_sts &= (u16)~v;                         /* write 1 to clear */
    else if (port == PM1_EVT + 2) pm1_en = (u16)v;
    else if (port == PM1_CNT) { pm1_cnt = (u16)v | 1; if (n_cnt_writes < 8) pm1_cnt_writes[n_cnt_writes++] = (u16)v; }
    else if (port >= GPE0 && port < GPE0 + 4) gpe_sts[port - GPE0] &= (u8)~v;
    else if (port >= GPE0 + 4 && port < GPE0 + 8) gpe_en[port - GPE0 - 4] = (u8)v;
    else if (port == 0x66) {                                         /* EC command */
        ec_cmd = (u8)v; ec_step = 0;
        if (ec_cmd == 0x84) {
            ec_out = ec_nq ? ec_q[0] : 0;
            if (ec_nq) { ec_nq--; for (int i = 0; i < ec_nq; i++) ec_q[i] = ec_q[i + 1]; }
            if (!ec_nq) ec_status &= (u8)~0x20;
            ec_status |= 1;
        }
    } else if (port == 0x62) {                                       /* EC data */
        if (ec_cmd == 0x80) { ec_out = ec_ram[(u8)v]; ec_status |= 1; }
        else if (ec_cmd == 0x81) { if (ec_step++ == 0) ec_addr = (u8)v; else ec_ram[ec_addr] = (u8)v; }
    }
}

/* ---- what power.c asks of its host: recorded ---- */
static int n_changed, last_what, n_display, last_display = -1, n_shutdown;
static char last_why[64];
static acpi_power_state_t last_state;
void power_os_changed(const acpi_power_state_t *s, int what) { n_changed++; last_what = what; last_state = *s; }
void power_os_display(int on) { n_display++; last_display = on; }
static int n_sleep, sleep_possible;
int power_os_sleep(const char *why, u32 seconds) { (void)why; (void)seconds; n_sleep++; return sleep_possible; }
void power_os_shutdown(const char *why) { n_shutdown++; snprintf(last_why, sizeof last_why, "%s", why); }

static void sci(void) { if (acpi_ev_sci()) acpi_ev_process(); }
static int gpe_enabled(int n) { return (gpe_en[n / 8] >> (n % 8)) & 1; }
static void set16(int off, u16 v) { ec_ram[off] = (u8)v; ec_ram[off + 1] = (u8)(v >> 8); }
static void put32(u8 *t, int o, u32 v) { memcpy(t + o, &v, 4); }
static void put64(u8 *t, int o, u64 v) { memcpy(t + o, &v, 8); }
static void gas_io(u8 *t, int o, u64 port, u8 bits) { t[o] = 1; t[o + 1] = bits; put64(t, o + 4, port); }

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: acpitest laptop.aml\n"); return 2; }
    u32 len;
    u8 *dsdt = host_load_file(argv[1], &len);
    if (!dsdt) { printf("FAIL cannot read %s\n", argv[1]); return 1; }
    host_io_read = io_read; host_io_write = io_write;
    host_quiet = 1;

    /* ---- FADT (revision 5, 268 bytes) ---- */
    u8 facp[268];
    memset(facp, 0, sizeof facp);
    memcpy(facp, "FACP", 4); put32(facp, 4, sizeof facp); facp[8] = 5;
    facp[46] = 9;                                        /* SCI_INT */
    put32(facp, 56, 0x1400);                             /* legacy PM1a_EVT: the X_ block must win */
    put32(facp, 64, PM1_CNT);
    put32(facp, 80, GPE0);
    facp[88] = 4; facp[89] = 2; facp[92] = 8;
    put32(facp, 112, 0);                                 /* fixed power and sleep buttons present */
    gas_io(facp, 148, PM1_EVT, 32);
    gas_io(facp, 172, PM1_CNT, 16);
    CHECK(acpi_parse_fadt(facp, &acpi_fadt) == 0 && acpi_fadt.sci_int == 9 && acpi_fadt.pm1a_evt == PM1_EVT && acpi_fadt.pm1a_cnt == PM1_CNT &&
          acpi_fadt.gpe0_blk == GPE0 && acpi_fadt.gpe0_len == 8 && acpi_fadt.pm1_evt_len == 4, "FADT parsed (PM1a_EVT 0x%x)", acpi_fadt.pm1a_evt);
    u8 bad[8] = "XXXX";
    acpi_fadt_t tmp;
    CHECK(acpi_parse_fadt(bad, &tmp) < 0, "a table that is not a FADT is refused");

    /* ---- PCI config space: 00:1f.0 PIRQ routing, 00:1c.0 a bridge to bus 2 ---- */
    host_pci[0][0x1F][0][0x60] = 0x0B; host_pci[0][0x1F][0][0x61] = 0x15;
    host_pci[0][0x1C][0][0x0E] = 1; host_pci[0][0x1C][0][0x19] = 2; host_pci[0][0x1C][0][0x1A] = 2;
    host_pci[0][0x1C][0][0] = 0x86; host_pci[0][0x1C][0][1] = 0x80;
    memset(host_pci[0][5], 0xFF, sizeof host_pci[0][5]);
    for (int d = 0; d < 32; d++) for (int f = 0; f < 8; f++)
        if (!host_pci[0][d][f][0] && !host_pci[0][d][f][0x60]) { host_pci[0][d][f][0] = 0xFF; host_pci[0][d][f][1] = 0xFF; }

    /* ---- EC RAM: on AC, lid open, battery present, 80 % ---- */
    ec_ram[0] = 0x07; ec_ram[1] = 0;
    set16(2, 0); set16(4, 4000); set16(6, 12000); set16(8, 5000); set16(10, 3132);
    pm1_sts = 0x8100; memset(gpe_sts, 0xFF, 4); memset(gpe_en, 0xFF, 4); pm1_en = 0xFFFF;   /* firmware left a mess */

    aml_init();
    CHECK(aml_load_table(dsdt, "DSDT") == 0, "laptop DSDT loads");
    CHECK(acpi_ev_init() == 0 && pm1_en == 0 && !(pm1_sts & 0x0100) && !gpe_en[0] && !gpe_en[2] && !gpe_sts[0] && !gpe_sts[2],
          "event registers quiet after init (PM1_EN 0x%x, PM1_STS 0x%x)", pm1_en, pm1_sts);
    acpi_ev_stats_t es;
    acpi_ev_get_stats(&es);
    CHECK(es.n_gpe == 2, "\\_GPE._L02 and _E03 found (%d)", es.n_gpe);
    aml_reg_defaults();

    /* ---- the EC from the ECDT (before _INI), then completed from the namespace ---- */
    u8 ecdt[90];
    memset(ecdt, 0, sizeof ecdt);
    memcpy(ecdt, "ECDT", 4); put32(ecdt, 4, sizeof ecdt);
    gas_io(ecdt, 36, 0x66, 8); gas_io(ecdt, 48, 0x62, 8);
    ecdt[64] = 0x17;
    strcpy((char *)ecdt + 65, "\\_SB.PCI0.LPCB.EC0");
    u64 v = 0;
    CHECK(!ec_present() && ec_init_ecdt(ecdt) == 0 && ec_present(), "EC started from the ECDT");
    CHECK(aml_eval_int(NULL, "\\_SB.PCI0.LPCB.EC0.ECAV", &v) == 0 && v == 1, "_REG(EmbeddedControl, 1) ran (ECAV %llu)", v);
    aml_obj *one = aml_new_int(1);
    aml_eval(NULL, "\\_PIC", &one, 1, NULL);
    aml_unref(one);
    int inis = aml_init_devices();
    CHECK(inis == 1 && aml_eval_int(NULL, "\\_SB.INIC", &v) == 0 && v == 1, "\\_SB._INI ran once (%d)", inis);
    CHECK(ec_init_namespace() == 0, "EC found in the namespace (PNP0C09)");
    ec_stats_t ecs;
    ec_get_stats(&ecs);
    CHECK(ecs.data_port == 0x62 && ecs.cmd_port == 0x66 && ecs.gpe == 0x17 && !strcmp(ecs.path, "\\_SB_.PCI0.LPCB.EC0_"), "EC ports and GPE (%s)", ecs.path);
    u8 b = 0;
    CHECK(ec_read(4, &b) == 0 && b == (4000 & 0xFF) && ec_write(0x40, 0x5A) == 0 && ec_ram[0x40] == 0x5A, "EC read/write transactions");
    CHECK(aml_eval_int(NULL, "\\_SB.PCI0.LPCB.EC0.BREM", &v) == 0 && v == 4000, "a 16-bit EmbeddedControl field reads two bytes (%llu)", v);
    CHECK(aml_eval_int(NULL, "\\_SB.PCI0.LPCB.EC0.LIDO", &v) == 0 && v == 1, "a 1-bit EmbeddedControl field");

    /* ---- _PRT ---- */
    acpi_pci_scan();
    u32 gsi = 0; int lvl = 0, low = 0;
    CHECK(acpi_prt_count() == 1, "one _PRT (%d)", acpi_prt_count());
    CHECK(acpi_prt_lookup(0, 0, 2, 1, &gsi, &lvl, &low) == 0 && gsi == 16 && lvl && low, "_PRT in APIC mode: 00:02 INTA -> GSI 16 (%u)", gsi);
    CHECK(acpi_prt_lookup(0, 0, 3, 1, &gsi, &lvl, &low) == 0 && gsi == 17, "00:03 INTA -> GSI 17");
    CHECK(acpi_prt_lookup(0, 0, 4, 1, &gsi, &lvl, &low) < 0, "a device without a _PRT entry is refused");
    /* 02:01 INTB behind 00:1c.0 (no _PRT of its own): swizzle (1 + 1) % 4 = INTC of the bridge -> GSI 18 */
    CHECK(acpi_prt_lookup(0, 2, 1, 2, &gsi, &lvl, &low) == 0 && gsi == 18, "behind a bridge: swizzled to the parent's _PRT (GSI %u)", gsi);
    aml_node *wl = acpi_pci_node(0, 2, 1, 0);
    CHECK(wl && !strcmp(aml_name(wl), "WLAN"), "namespace node of PCI 02:01.0 (%s)", wl ? aml_name(wl) : "none");
    /* PIC mode: through the link devices' _CRS */
    aml_obj *zero = aml_new_int(0);
    aml_eval(NULL, "\\_PIC", &zero, 1, NULL);
    aml_unref(zero);
    acpi_pci_scan();
    CHECK(acpi_prt_lookup(0, 0, 2, 1, &gsi, &lvl, &low) == 0 && gsi == 11 && lvl && low, "PIC mode: LNKA._CRS (IRQ descriptor) -> IRQ %u", gsi);
    CHECK(acpi_prt_lookup(0, 0, 3, 1, &gsi, &lvl, &low) == 0 && gsi == 0x15 && lvl && !low, "LNKB._CRS (extended interrupt, active high) -> %u", gsi);

    /* ---- power devices ---- */
    power_scan();
    acpi_notify_register(NULL, power_notify, NULL);
    acpi_set_fixed_handler(power_fixed_event);
    acpi_power_state_t ps;
    power_get(&ps);
    CHECK(ps.n_batteries == 1 && ps.n_ac == 1 && ps.n_lids == 1 && ps.n_buttons == 2 && ps.n_thermal == 1, "devices: %d battery, %d AC, %d lid (the absent one skipped), %d buttons, %d thermal",
          ps.n_batteries, ps.n_ac, ps.n_lids, ps.n_buttons, ps.n_thermal);
    CHECK(ps.bat[0].present && !ps.bat[0].power_unit_mw && ps.bat[0].design_capacity == 5200 && ps.bat[0].full_capacity == 5000 && !strcmp(ps.bat[0].model, "LAPTOP-BAT") &&
          !strcmp(ps.bat[0].type, "LiP") && !ps.bat[0].extended, "_BIF (model \"%s\", full %u mAh)", ps.bat[0].model, ps.bat[0].full_capacity);
    CHECK(ps.percent == 80 && ps.ac_online == 1 && ps.lid_open == 1 && !ps.charging && !ps.discharging && ps.minutes_left == -1, "initial state: %d%%, AC %d, lid %d", ps.percent, ps.ac_online, ps.lid_open);
    CHECK(ps.tz[0].temp_dk == 3132 && ps.tz[0].crit_dk == 3782 && ps.tz[0].psv_dk == 3632, "thermal zone: %d dK, critical %d", ps.tz[0].temp_dk, ps.tz[0].crit_dk);
    int pc, chg, ac;
    CHECK(acpi_power_tray(&pc, &chg, &ac) == 1 && pc == 80 && !chg && ac == 1, "tray data");

    acpi_ev_enable();
    CHECK(gpe_enabled(2) && gpe_enabled(3) && gpe_enabled(0x17) && !gpe_enabled(5) && (pm1_en & 0x0300) == 0x0300, "GPEs with a method or handler and the fixed buttons enabled (PM1_EN 0x%x)", pm1_en);

    /* ---- EC events: _Qxx -> Notify -> power ---- */
    ec_ram[0] &= (u8)~1; ec_ram[1] = 1; set16(2, 1000);            /* AC unplugged, discharging 1000 mA */
    ec_raise(0x21);
    sci();
    power_get(&ps);
    CHECK(n_changed == 1 && (last_what & POWER_CH_STATUS) && ps.ac_online == 0 && ps.discharging && ps.minutes_left == 240, "EC query 0x21 -> _Q21 -> Notify(ADP1) -> AC offline, 4:00 left (%d changes, %d min)", n_changed, ps.minutes_left);
    CHECK(!gpe_sts[2] && gpe_enabled(0x17) && !(ec_status & 0x20), "the EC's GPE is acknowledged and enabled again");
    set16(4, 3500);
    ec_raise(0x20);
    sci();
    power_get(&ps);
    CHECK(n_changed == 2 && ps.percent == 70 && ps.generation >= 3, "EC query 0x20 -> battery 70%% (%d)", ps.percent);
    /* two queries pending at once, and one without a method */
    set16(8, 4000); ec_ram[0] |= 1; ec_ram[1] = 2;
    ec_raise(0x24); ec_raise(0x21); ec_raise(0x7F);
    sci();
    power_get(&ps);
    CHECK(ps.bat[0].full_capacity == 4000 && ps.percent == 88 && ps.charging && ps.ac_online == 1 && ps.minutes_left == 30, "Notify(BAT0, 0x81) re-reads _BIF; charging, 0:30 to full (%d%%, %d min)", ps.percent, ps.minutes_left);
    ec_get_stats(&ecs);
    CHECK(ecs.queries >= 5 && ec_ram[0x11] == 4, "every query answered; _Q methods ran %u times", ec_ram[0x11]);

    /* ---- lid ---- */
    ec_ram[0] &= (u8)~2;
    ec_raise(0x22);
    sci();
    power_get(&ps);
    CHECK(ps.lid_open == 0 && n_display == 1 && last_display == 0 && ps.display_off && (last_what & POWER_CH_LID), "lid closed -> display off");
    ec_ram[0] |= 2;
    ec_raise(0x22);
    sci();
    CHECK(n_display == 2 && last_display == 1, "lid opened -> display on");
    power_set_lid_action(POWER_LID_NOTHING);
    ec_ram[0] &= (u8)~2; ec_raise(0x22); sci();
    CHECK(n_display == 2, "lid action \"nothing\": the display stays on");
    power_set_lid_action(POWER_LID_DISPLAY_OFF);
    CHECK(n_display == 3 && last_display == 0, "switching the lid action while it is closed applies it");
    ec_ram[0] |= 2; ec_raise(0x22); sci();
    CHECK(n_display == 4 && last_display == 1, "and opening turns it on again");
    sleep_possible = 1;
    power_set_lid_action(POWER_LID_SLEEP);
    ec_ram[0] &= (u8)~2; ec_raise(0x22); sci();
    CHECK(n_sleep == 1 && n_display == 4, "lid action \"sleep\": closing suspends to RAM");
    ec_ram[0] |= 2; ec_raise(0x22); sci();
    sleep_possible = 0;
    ec_ram[0] &= (u8)~2; ec_raise(0x22); sci();
    CHECK(n_sleep == 2 && n_display == 5 && last_display == 0, "and turns the display off when S3 is not possible");
    ec_ram[0] |= 2; ec_raise(0x22); sci();
    power_set_lid_action(POWER_LID_DISPLAY_OFF);

    /* ---- polling finds what nobody notified ---- */
    set16(4, 2000);
    int ch = n_changed;
    CHECK(power_refresh() == POWER_CH_STATUS && n_changed == ch + 1, "polling notices a change without Notify");
    CHECK(power_refresh() == 0 && n_changed == ch + 1, "and reports nothing when nothing changed");

    /* ---- fixed events ---- */
    sleep_possible = 1; n_sleep = 0;
    pm1_sts |= 0x0200;                                             /* sleep button, S3 possible */
    sci();
    power_get(&ps);
    CHECK(n_sleep == 1 && !ps.standby, "sleep button -> S3 when it is possible");
    sleep_possible = 0;
    pm1_sts |= 0x0200;                                             /* and when it is not */
    sci();
    power_get(&ps);
    CHECK(ps.standby && last_display == 0 && !(pm1_sts & 0x0200), "sleep button -> standby (display off), status bit cleared");
    pm1_sts |= 0x0100;                                             /* power button while asleep: wake */
    sci();
    power_get(&ps);
    CHECK(!ps.standby && last_display == 1 && n_shutdown == 0, "power button in standby wakes, does not shut down");
    pm1_sts |= 0x0100;
    sci();
    CHECK(n_shutdown == 1 && !strcmp(last_why, "power button"), "power button -> orderly shutdown (%s)", last_why);
    pm1_en &= (u16)~0x0100; pm1_sts |= 0x0100;                      /* a disabled event must be ignored */
    CHECK(acpi_ev_sci() == 0, "a status bit whose enable bit is off is not an event");
    pm1_sts = 0; pm1_en |= 0x0100;

    /* ---- GPE methods ---- */
    gpe_sts[0] |= 1 << 2;                                          /* level: _L02 Notifies the power button device */
    CHECK(acpi_ev_sci() == 1 && !gpe_enabled(2) && (gpe_sts[0] & 4), "a level GPE is masked (not cleared) until its method ran");
    acpi_ev_process();
    CHECK(aml_eval_int(NULL, "\\_GPE.L02C", &v) == 0 && v == 1 && gpe_enabled(2) && !(gpe_sts[0] & 4), "_L02 ran, then the GPE was cleared and unmasked");
    CHECK(n_shutdown == 2, "Notify(PWRB, 0x80) from _L02 is a power button press");
    gpe_sts[0] |= 1 << 3;
    CHECK(acpi_ev_sci() == 1 && !(gpe_sts[0] & 8) && gpe_enabled(3), "an edge GPE is cleared at once and stays enabled");
    acpi_ev_process();
    CHECK(aml_eval_int(NULL, "\\_GPE.E03C", &v) == 0 && v == 1, "_E03 ran");
    gpe_en[0] |= 1 << 5; gpe_sts[0] |= 1 << 5;                     /* nobody handles GPE 5 */
    CHECK(acpi_ev_sci() == 0 && !gpe_enabled(5) && !(gpe_sts[0] & 0x20), "a GPE without a method is switched off (no interrupt storm)");
    acpi_ev_get_stats(&es);
    CHECK(es.gpe_methods == 2 && es.fixed == 4 && es.notifies >= 9 && es.dropped == 0, "statistics: %u GPE methods, %u fixed, %u notifies", es.gpe_methods, es.fixed, es.notifies);

    /* ---- thermal ---- */
    set16(10, 3400);
    ec_raise(0x23); sci();
    power_get(&ps);
    CHECK(ps.tz[0].temp_dk == 3400 && (last_what & POWER_CH_THERMAL) && n_shutdown == 2, "Notify(THM0): 66.8 C, no shutdown yet");
    set16(10, 3800);
    power_refresh();
    CHECK(n_shutdown == 3 && !strcmp(last_why, "critical temperature"), "temperature above _CRT -> shutdown (%s)", last_why);
    set16(10, 3100);

    /* ---- battery low, critical, removed ---- */
    ec_ram[0] &= (u8)~1; ec_ram[1] = 1; set16(4, 240); set16(2, 500);
    ec_raise(0x20); sci();
    power_get(&ps);
    CHECK((last_what & POWER_CH_LOW) && ps.percent == 6, "below the low level: POWER_CH_LOW (%d%%)", ps.percent);
    ec_ram[1] = 5;
    ec_raise(0x20); sci();
    CHECK(n_shutdown == 4 && !strcmp(last_why, "battery critically low"), "critical + discharging + no AC -> shutdown (%s)", last_why);
    ec_ram[0] &= (u8)~4;
    ec_raise(0x20); sci();
    power_get(&ps);
    CHECK(!ps.bat[0].present && ps.percent == -1 && acpi_power_tray(&pc, &chg, &ac) == 0, "battery removed: no battery, no tray icon");
    ec_ram[0] |= 5; ec_ram[1] = 0; set16(4, 4000);
    ec_raise(0x20); sci();
    power_get(&ps);
    CHECK(ps.bat[0].present && ps.percent == 100, "battery inserted again (%d%%)", ps.percent);

    /* ---- Notify queue overflow is survived ---- */
    for (int i = 0; i < 200; i++) ec_raise(0x21), acpi_ev_sci(), ec_gpe(0x17, NULL);
    acpi_ev_process();
    acpi_ev_get_stats(&es);
    CHECK(es.dropped > 0 && es.dropped < 200, "a burst of 200 Notifies: the queue drops the oldest (%u) and goes on", es.dropped);

    /* ---- an EC that stops answering ---- */
    ec_dead = 1;
    u64 t0 = host_ms;
    CHECK(ec_read(0, &b) < 0 && host_ms - t0 >= 500 && host_ms - t0 < 5000, "a dead EC times out (%llu ms)", host_ms - t0);
    CHECK(aml_eval_int(NULL, "\\_SB.ADP1._PSR", &v) < 0, "and the AML that needs it fails cleanly");
    ec_dead = 0;
    CHECK(aml_eval_int(NULL, "\\_SB.ADP1._PSR", &v) == 0 && v == 1, "and works again afterwards");

    /* ---- soft off ---- */
    u16 ta = 0, tb = 0;
    n_cnt_writes = 0;
    CHECK(acpi_sleep_prepare(5, &ta, &tb) == 0 && ta == 7 && tb == 7, "\\_S5 from the namespace: SLP_TYP %u", ta);
    CHECK(aml_eval_int(NULL, "\\PTSV", &v) == 0 && v == 5 && ec_ram[0x10] == 5, "\\_PTS(5) ran (and reached the EC)");
    CHECK(!gpe_en[0] && !gpe_en[2] && pm1_en == 0, "events are off before sleeping");
    acpi_sleep_enter(ta, tb);
    CHECK(n_cnt_writes == 2 && pm1_cnt_writes[1] == ((7 << 10) | (1 << 13) | 1), "PM1 control: SLP_TYP, then SLP_TYP | SLP_EN (0x%x)", pm1_cnt_writes[1]);
    CHECK(acpi_sleep_prepare(4, &ta, &tb) < 0, "a sleep state the firmware does not have is refused");

    aml_stats_t st;
    aml_get_stats(&st);
    CHECK(st.unknown_ops == 0 && st.load_errors == 0, "no unknown opcodes or load errors");
    printf("%s acpitest: %d checks passed, %d failed\n", fails ? "FAIL" : "PASS", passes, fails);
    return fails != 0;
}
