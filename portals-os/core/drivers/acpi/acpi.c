/*
 * acpi.c - the ACPI driver: boot order, the SCI interrupt, the worker
 * thread, PCI interrupt routing for the kernel, soft off, the "acpi" shell
 * command.
 *
 * Boot (driver init, thread context, before any PCI driver is probed):
 *   1. the table list (RSDP -> XSDT), FADT, FACS (global lock)
 *   2. the AML namespace: DSDT, then every SSDT / PSDT in XSDT order
 *   3. events: ACPI mode on, PM1 and GPE registers quiet, \_GPE methods found
 *   4. _REG for the built-in address spaces; the ECDT's embedded controller
 *   5. \_PIC(1): we use the I/O APICs - before any _PRT or _CRS is evaluated
 *   6. \_SB._INI, then _STA/_INI of every device, top down
 *   7. the EC from the namespace (PNP0C09), _PRT of every PCI bridge, the
 *      power devices (battery, AC adapter, lid, buttons, thermal zones)
 *   8. the SCI interrupt (FADT SCI_INT, level, shared), fixed events and GPEs
 *      enabled, the worker thread started
 *
 * The SCI handler only latches (acpi_ev.c); the worker thread "acpi" runs
 * the _Lxx/_Exx/_Qxx methods and delivers Notify() values, and polls the
 * power devices every few seconds (batteries drain without telling anyone).
 *
 * The small ACPI code in core/src/acpi.c stays: it runs before memory and
 * interrupts exist (MADT, MCFG, PM timer). This driver takes over power off
 * (sys_reset calls acpi_enter_s5: \_PTS(5), \_S5, PM1 control) and PCI
 * interrupt routing (irq_register_pci asks acpi_pci_irq).
 */
#include "../../src/core.h"
#include "aml_int.h"
#include "acpi.h"

static int ready, sci_vector = -1, sci_gsi = -1;
static kevent_t work_ev;
static u32 poll_ms = 2000;
static volatile u32 sci_count;
volatile int power_want_refresh, power_want_standby;

int acpi_ready(void) { return ready; }
void power_kick(void) { if (ready) kevent_set(&work_ev); }
void power_set_poll(u32 ms) { poll_ms = ms < 100 ? 100 : ms; power_kick(); }

static void sci_handler(int vector, void *ctx)
{
    (void)vector; (void)ctx;
    sci_count++;
    if (acpi_ev_sci()) kevent_set(&work_ev);
}

/* Notify values every device can get: bus check / device check mean "look
 * again at what is below this device". Power devices are cheap to re-read,
 * so we do that for any of them (and it is the event QEMU can produce on
 * demand: PCI hot-plug -> GPE -> _E01 -> Notify(slot, 1), see tests/acpi). */
static void generic_notify(aml_node *dev, u32 value, void *ctx)
{
    (void)ctx;
    if (aml_debug) { char p[80]; aml_path(dev, p, sizeof p); klog("acpi", "Notify(%s, 0x%x)\n", p, value); }
    if (value <= 1) power_refresh();
}

static void worker(void *arg)
{
    (void)arg;
    u64 last_poll = tick_ms();
    for (;;) {
        u32 wait = poll_ms;
        acpi_power_state_t s;
        power_get(&s);
        if (s.standby && wait < 30000) wait = 30000;         /* asleep: nothing to draw, poll rarely */
        kevent_wait(&work_ev, wait);
        acpi_ev_process();
        if (power_want_standby) { int w = power_want_standby; power_want_standby = 0; power_standby(w == 1); }
        u64 now = tick_ms();
        if (power_want_refresh || now - last_poll >= wait) {
            power_want_refresh = 0;
            last_poll = now;
            ec_stats_t es;
            ec_get_stats(&es);
            if (ec_present() && es.gpe < 0) ec_gpe(-1, NULL);     /* an EC without a usable GPE is polled */
            power_refresh();
        }
    }
}

/* ---- PCI interrupt routing for the kernel (devices.c irq_register_pci) ------------------- */
int acpi_pci_irq(pci_dev_t *d, u32 *gsi, int *level, int *active_low)
{
    if (!ready || !acpi_prt_count() || !d->irq_pin) return -1;
    if (acpi_prt_lookup(d->segment, d->bus, d->dev, d->irq_pin, gsi, level, active_low)) return -1;
    return *gsi < 256 ? 0 : -1;
}

/* ---- soft off (sys_reset in main.c) -------------------------------------------------------- */
void acpi_enter_s5(void)
{
    u16 a, b;
    if (!ready || !acpi_fadt.pm1a_cnt) return;
    if (acpi_sleep_prepare(5, &a, &b)) { klog("acpi", "no usable \\_S5: falling back\n"); return; }
    kprintf("[portals] ACPI power off (S5 from the AML namespace: \\_PTS(5) done, SLP_TYP %u/%u, PM1a_CNT 0x%x)\n", a, b, acpi_fadt.pm1a_cnt);
    cli();
    acpi_sleep_enter(a, b);
    udelay(200000);
    sti();
}

/* ---- the shell command ---------------------------------------------------------------------- */
static const char *type_name(int t)
{
    static const char *const n[] = { "Uninit", "Integer", "String", "Buffer", "Package", "Field", "Device", "Event", "Method",
        "Mutex", "Region", "PowerRes", "Processor", "ThermalZone", "BufferField", "DDB", "Debug" };
    return t >= 0 && t <= 16 ? n[t] : t == AML_SCOPE ? "Scope" : t == AML_ALIAS ? "Alias" : "?";
}

static void print_obj(aml_obj *o, int depth)
{
    if (!o) { kprintf("(nothing)\n"); return; }
    switch (o->type) {
    case AML_INT: kprintf("0x%llx (%llu)\n", o->ival, o->ival); break;
    case AML_STR: kprintf("\"%s\"\n", o->str.ptr); break;
    case AML_BUF:
        kprintf("Buffer(%u) {", o->buf.len);
        for (u32 i = 0; i < o->buf.len && i < 64; i++) kprintf(" %02x", o->buf.ptr[i]);
        kprintf(o->buf.len > 64 ? " ... }\n" : " }\n");
        break;
    case AML_PKG:
        kprintf("Package(%u)\n", o->pkg.n);
        for (u32 i = 0; i < o->pkg.n && i < 40 && depth < 3; i++) {
            for (int k = 0; k <= depth; k++) kprintf("  ");
            aml_obj *e = o->pkg.e[i];
            if (e && e->type == AML_REF && e->ref.kind == REF_NAME) kprintf("%s\n", e->ref.path ? e->ref.path : "?");
            else print_obj(e, depth + 1);
        }
        break;
    case AML_REF: {
        char p[80] = "?";
        if (o->ref.kind == REF_NODE) aml_path(o->ref.node, p, sizeof p);
        kprintf("reference to %s\n", o->ref.kind == REF_NODE ? p : "an object");
        break;
    }
    default: kprintf("%s object\n", type_name(o->type));
    }
}

static int ns_print(aml_node *n, int depth, void *ctx)
{
    int *count = ctx;
    if (++*count > 600) { kprintf("  ...\n"); return -1; }
    for (int i = 0; i < depth; i++) kprintf("  ");
    int t = n->type;
    kprintf("%.4s  %s", n->name, type_name(t));
    if (t == AML_METHOD && n->obj) kprintf("(%d)", n->obj->m.flags & 7);
    if (t == AML_REGION && n->obj) kprintf(" space %d 0x%llx+0x%llx", n->obj->rgn.space, n->obj->rgn.base, n->obj->rgn.len);
    if (t == AML_INT && n->obj) kprintf(" 0x%llx", n->obj->ival);
    if (t == AML_STR && n->obj) kprintf(" \"%s\"", n->obj->str.ptr);
    kprintf("\n");
    return (t == AML_METHOD) ? 1 : 0;
}

static struct { u32 objs, methods, skipped, errors; } sw;
static int never_blind(const char *nm)
{
    /* methods that change the machine: never run them just to see whether they parse */
    static const char *const no[] = { "_PTS", "_WAK", "_TTS", "_GTS", "_BFS", "_SWS", "_DIS", "_OFF", "_ON_", "_PS0", "_PS1", "_PS2", "_PS3",
                                      "_RST", "_INI", "_REG", "_EJ0", "_EJ1", "_EJ2", "_EJ3", "_EJ4", "_LCK", "_STM", "_SRS", "_PIC", "_BFS", NULL };
    for (int i = 0; no[i]; i++) if (!memcmp(nm, no[i], 4)) return 1;
    return (nm[0] == '_' && (nm[1] == 'L' || nm[1] == 'E' || nm[1] == 'Q') && nm[2] <= 'F' && nm[3] <= 'F');   /* event methods */
}

static int sweep_cb(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    int t = n->type;
    if (t == AML_METHOD) {
        if (!n->obj || n->obj->m.native || (n->obj->m.flags & 7) || never_blind(n->name)) { sw.skipped++; return 1; }
        sw.methods++;
    } else if (t == AML_INT || t == AML_STR || t == AML_BUF || t == AML_PKG || t == AML_FIELD || t == AML_BUFFIELD) sw.objs++;
    else return 0;
    aml_obj *r = NULL;
    if (aml_eval(n, NULL, NULL, 0, &r) < 0) {
        char p[100], e[160];
        aml_path(n, p, sizeof p); aml_last_error(e, sizeof e);
        if (sw.errors++ < 10) kprintf("   %s: %s\n", p, e);
    }
    aml_unref(r);
    return t == AML_METHOD ? 1 : 0;
}

static void hex_dump_table(const u8 *t)
{
    u32 len = rd32(t + 4);
    kprintf("ACPIDUMP BEGIN %.4s %u\n", t, len);
    for (u32 i = 0; i < len; i += 32) {
        char line[80]; int k = 0;
        static const char hx[] = "0123456789abcdef";
        for (u32 j = i; j < len && j < i + 32; j++) { line[k++] = hx[t[j] >> 4]; line[k++] = hx[t[j] & 15]; }
        line[k] = 0;
        kprintf("ACPIDUMP %s\n", line);
    }
    kprintf("ACPIDUMP END\n");
}

static void cmd_acpi(const char *args)
{
    while (*args == ' ') args++;
    if (!ready) { kprintf("ACPI: no namespace (no tables, or the driver did not start)\n"); return; }
    if (!*args || !strncmp(args, "info", 4)) {
        aml_stats_t st; acpi_ev_stats_t ev; ec_stats_t es;
        aml_get_stats(&st); acpi_ev_get_stats(&ev); ec_get_stats(&es);
        kprintf("ACPI: %d tables; namespace %u nodes, %u methods, %u devices; %u objects live; %llu opcodes run\n",
                acpi_table_count(), st.nodes, st.methods, st.devices, st.objects_live, st.ops);
        kprintf("  AML tables loaded: %u; load errors %u, evaluation errors %u, loop timeouts %u, unknown opcodes %u\n",
                st.tables, st.load_errors, st.eval_errors, st.loop_timeouts, st.unknown_ops);
        kprintf("  SCI: GSI %d (vector %d), %u interrupts; fixed events %u; GPEs: %d with methods, %d enabled, %u+%u fired, %u methods run; Notify %u (%u dropped)\n",
                sci_gsi, sci_vector, sci_count, ev.fixed, ev.n_gpe, ev.n_gpe_enabled, ev.gpe[0], ev.gpe[1], ev.gpe_methods, ev.notifies, ev.dropped);
        kprintf("  FADT rev %u: PM1a_EVT 0x%x, PM1a_CNT 0x%x, GPE0 0x%x (%u bytes), flags 0x%x%s\n", acpi_fadt.revision, acpi_fadt.pm1a_evt,
                acpi_fadt.pm1a_cnt, acpi_fadt.gpe0_blk, acpi_fadt.gpe0_len, acpi_fadt.flags, (acpi_fadt.flags & FADT_HW_REDUCED) ? " (hardware-reduced)" : "");
        if (ec_present()) kprintf("  EC %s: ports 0x%x/0x%x, GPE 0x%x; %u reads, %u writes, %u queries, %u timeouts\n", es.path, es.data_port, es.cmd_port,
                                  es.gpe, es.reads, es.writes, es.queries, es.timeouts);
        else kprintf("  EC: none\n");
        kprintf("  _PRT: %d routing tables\n", acpi_prt_count());
        for (int i = 0; i < acpi_table_count(); i++) { const u8 *t = acpi_table_at(i); kprintf("  table %.4s %.6s %.8s %u bytes\n", t, t + 10, t + 16, rd32(t + 4)); }
        return;
    }
    if (!strncmp(args, "ns", 2)) {
        const char *p = args + 2; while (*p == ' ') p++;
        aml_node *n = *p ? aml_find(NULL, p) : aml_root();
        if (!n) { kprintf("not found: %s\n", p); return; }
        int count = 0;
        aml_walk(n, ns_print, &count);
        return;
    }
    if (!strncmp(args, "eval ", 5)) {
        char path[128]; int k = 0;
        const char *p = args + 5; while (*p == ' ') p++;
        while (*p && *p != ' ' && k < 127) path[k++] = *p++;
        path[k] = 0;
        aml_obj *argv[7]; int na = 0;
        while (*p && na < 7) {
            while (*p == ' ') p++;
            if (!*p) break;
            u64 v = 0;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { p += 2; for (;; p++) { int d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : -1; if (d < 0) break; v = v * 16 + (u64)d; } }
            else for (; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u64)(*p - '0');
            while (*p && *p != ' ') p++;
            argv[na++] = aml_new_int(v);
        }
        aml_obj *r = NULL;
        if (aml_eval(NULL, path, argv, na, &r) < 0) { char e[160]; aml_last_error(e, sizeof e); kprintf("%s: %s\n", path, e[0] ? e : "not found"); }
        else { kprintf("%s = ", path); print_obj(r, 0); }
        aml_unref(r);
        for (int i = 0; i < na; i++) aml_unref(argv[i]);
        return;
    }
    if (!strncmp(args, "crs ", 4)) {
        aml_node *n = aml_find(NULL, args + 4);
        if (!n) { kprintf("not found\n"); return; }
        aml_res r[16];
        int c = aml_crs(n, r, 16);
        static const char *const tn[] = { "?", "IRQ", "I/O", "Memory", "Address", "GPIO", "I2C", "DMA", "SPI", "UART", "Register", "Vendor" };
        for (int i = 0; i < c; i++) {
            kprintf("  %-8s", tn[r[i].type]);
            if (r[i].type == AML_RES_IRQ || r[i].type == AML_RES_GPIO) { for (int k = 0; k < r[i].nirq; k++) kprintf(" %u", r[i].irqs[k]); kprintf(" %s %s%s %s", r[i].level ? "level" : "edge", r[i].active_low ? "low" : "high", r[i].shared ? " shared" : "", r[i].source); }
            else if (r[i].type == AML_RES_I2C) kprintf(" address 0x%x, %u Hz, on %s", r[i].i2c_addr, r[i].i2c_speed, r[i].source);
            else kprintf(" 0x%llx + 0x%llx", r[i].base, r[i].len);
            kprintf("\n");
        }
        kprintf("  %d resource(s)\n", c);
        return;
    }
    if (!strncmp(args, "prt", 3)) {
        for (int i = 0; i < pci_count(); i++) {
            pci_dev_t *d = pci_get(i);
            u32 gsi; int lv, lo;
            if (!d->irq_pin) continue;
            if (acpi_prt_lookup(d->segment, d->bus, d->dev, d->irq_pin, &gsi, &lv, &lo) == 0)
                kprintf("  %02x:%02x.%x INT%c -> GSI %u (%s, active %s); firmware's interrupt line %u\n", d->bus, d->dev, d->fn, 'A' + d->irq_pin - 1, gsi,
                        lv ? "level" : "edge", lo ? "low" : "high", d->irq_line);
            else kprintf("  %02x:%02x.%x INT%c -> no _PRT entry; firmware's interrupt line %u\n", d->bus, d->dev, d->fn, 'A' + d->irq_pin - 1, d->irq_line);
        }
        return;
    }
    if (!strncmp(args, "dump", 4)) {
        for (int i = 0; i < acpi_table_count(); i++) {
            const u8 *t = acpi_table_at(i);
            if (!memcmp(t, "SSDT", 4) || !memcmp(t, "PSDT", 4) || !memcmp(t, "FACP", 4)) hex_dump_table(t);
        }
        const u8 *d = acpi_map_table(acpi_fadt.dsdt);
        if (d) hex_dump_table(d);
        return;
    }
    if (!strncmp(args, "test", 4)) {
        /* every object and every method without arguments must evaluate without a parse error */
        memset(&sw, 0, sizeof sw);
        int dbg = aml_debug;
        aml_debug = 0;
        aml_walk(NULL, sweep_cb, NULL);
        aml_debug = dbg;
        aml_stats_t st;
        aml_get_stats(&st);
        kprintf("[acpi] sweep: %u objects and %u methods evaluated (%u skipped), %u failed; load errors %u, unknown opcodes %u, loop timeouts %u\n",
                sw.objs, sw.methods, sw.skipped, sw.errors, st.load_errors, st.unknown_ops, st.loop_timeouts);
        return;
    }
    if (!strncmp(args, "debug", 5)) { aml_debug = args[5] == ' ' ? args[6] - '0' : !aml_debug; kprintf("AML debug level %d\n", aml_debug); return; }
    kprintf("acpi [info] | ns [PATH] | eval PATH [ARG...] | crs PATH | prt | test | dump | debug [0-2]\n");
}

/* ---- start ------------------------------------------------------------------------------------ */
static int acpi_drv_init(void)
{
    if (acpi_tables_init() <= 0) { klog("acpi", "no ACPI tables\n"); return 0; }
    const u8 *facp = acpi_table("FACP", 0);
    if (!facp || acpi_parse_fadt(facp, &acpi_fadt)) { klog("acpi", "no FADT\n"); return 0; }
    acpi_set_facs(acpi_fadt.facs);
    const u8 *dsdt = acpi_map_table(acpi_fadt.dsdt);
    if (!dsdt || memcmp(dsdt, "DSDT", 4)) { klog("acpi", "no DSDT\n"); return 0; }
    u64 t0 = tick_ms();
    aml_debug = 1;
    if (aml_init()) return -1;
    int errs = aml_load_table(dsdt, "DSDT"), nssdt = 0;
    for (int i = 0; i < acpi_table_count(); i++) {
        const u8 *t = acpi_table_at(i);
        if (memcmp(t, "SSDT", 4) && memcmp(t, "PSDT", 4)) continue;
        errs += aml_load_table(t, "SSDT");
        nssdt++;
    }
    aml_stats_t st;
    aml_get_stats(&st);
    klog("acpi", "AML: DSDT (%u bytes, rev %u) + %d SSDT: %u nodes, %u methods, %u devices, %d load error(s)\n",
         rd32(dsdt + 4), dsdt[8], nssdt, st.nodes, st.methods, st.devices, errs);

    kevent_init(&work_ev, 0, 0);
    acpi_ev_init();
    aml_reg_defaults();
    ec_init_ecdt(acpi_table("ECDT", 0));
    if (aml_exists(NULL, "\\_PIC")) { aml_obj *one = aml_new_int(1); aml_eval(NULL, "\\_PIC", &one, 1, NULL); aml_unref(one); }
    int inis = aml_init_devices();
    ec_init_namespace();
    acpi_pci_scan();
    power_scan();
    acpi_notify_register(NULL, generic_notify, NULL);
    acpi_notify_register(NULL, power_notify, NULL);
    acpi_set_fixed_handler(power_fixed_event);
    power_sys_init();
    ready = 1;

    if (!(acpi_fadt.flags & FADT_HW_REDUCED) && acpi_fadt.sci_int) {
        sci_gsi = acpi_fadt.sci_int;
        if (acpi_fadt.sci_int < 16) { sci_vector = irq_register_isa(acpi_fadt.sci_int, sci_handler, NULL); int lo, lv; sci_gsi = (int)acpi_isa_irq(acpi_fadt.sci_int, &lo, &lv); }
        else sci_vector = irq_register_gsi(acpi_fadt.sci_int, 1, 1, sci_handler, NULL);
    }
    acpi_ev_enable();
    kthread_create("acpi", worker, NULL);
    kapi_shell_command("acpi", "acpi [info|ns|eval|crs|prt|test|dump]  the ACPI namespace, events and routing", cmd_acpi);

    acpi_ev_stats_t ev;
    acpi_ev_get_stats(&ev);
    acpi_power_state_t ps;
    power_get(&ps);
    aml_get_stats(&st);
    klog("acpi", "ready in %llu ms: _INI ran for %d device(s), %d _PRT, SCI on GSI %d%s, %d GPE method(s), EC %s; %u opcodes\n", tick_ms() - t0, inis,
         acpi_prt_count(), sci_gsi, sci_vector < 0 ? " (NOT connected)" : "", ev.n_gpe, ec_present() ? "present" : "none", (u32)st.ops);
    klog("acpi", "power devices: %d battery, %d AC adapter, %d lid, %d button(s), %d thermal zone(s); fixed power button %s\n", ps.n_batteries, ps.n_ac,
         ps.n_lids, ps.n_buttons, ps.n_thermal, (acpi_fadt.flags & FADT_PWR_BUTTON) ? "absent" : "enabled");
    return 0;
}

static driver_t acpi_driver = { "acpi", acpi_drv_init, NULL };
KAPI_DRIVER(acpi_driver);
