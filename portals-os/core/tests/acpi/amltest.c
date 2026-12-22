/*
 * amltest.c - host tests of the AML interpreter (drivers/acpi/aml*.c).
 *
 *   amltest unit DIR            DIR/ops.aml (+ ssdt.aml, dyn.aml): self-checking
 *                               methods T### (must return 0) and E### (must fail
 *                               cleanly), plus the C API (resources, _DSM, ids).
 *   amltest sweep DSDT [SSDT..] real firmware tables: load, _REG/_INI, then
 *                               evaluate every object and every method without
 *                               arguments; no parse error may happen.
 */
#include "host.h"

static int fails, passes;
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static u8 cmos[256], cmos_idx;
static u64 io_read(u32 port, int width) { (void)width; if (port == 0x71) return cmos[cmos_idx]; if (port == 0x70) return cmos_idx; return 0xFF; }
static void io_write(u32 port, int width, u64 v) { (void)width; if (port == 0x70) cmos_idx = (u8)v; else if (port == 0x71) cmos[cmos_idx] = (u8)v; }

static int notifies; static u32 last_notify; static char notify_path[80];
static void on_notify(aml_node *n, u32 v, void *ctx) { (void)ctx; notifies++; last_notify = v; aml_path(n, notify_path, sizeof notify_path); }

static int unit(const char *dir)
{
    char path[512];
    u32 len;
    snprintf(path, sizeof path, "%s/ops.aml", dir);
    u8 *dsdt = host_load_file(path, &len);
    if (!dsdt) { printf("FAIL cannot read %s\n", path); return 1; }
    snprintf(path, sizeof path, "%s/ssdt.aml", dir);
    u8 *ssdt = host_load_file(path, &len);
    snprintf(path, sizeof path, "%s/dyn.aml", dir);
    u8 *dyn = host_load_file(path, &len);
    if (dyn) host_add_table(dyn);
    host_io_read = io_read; host_io_write = io_write;
    host_pci[0][0x1C][2][0x19] = 2;                           /* bridge 00:1c.2 -> bus 2 */
    host_pci[2][3][1][0] = 0x86; host_pci[2][3][1][1] = 0x80; host_pci[2][3][1][2] = 0x34; host_pci[2][3][1][3] = 0x12;

    aml_init();
    aml_set_notify_callback(on_notify, NULL);
    CHECK(aml_load_table(dsdt, "DSDT") == 0, "DSDT load errors");
    CHECK(ssdt && aml_load_table(ssdt, "SSDT") == 0, "SSDT load errors");
    aml_reg_defaults();
    int inis = aml_init_devices();
    CHECK(inis == 2, "_INI ran for %d devices, expected 2", inis);

    aml_stats_t st0;
    aml_get_stats(&st0);
    int nt = 0, ne = 0;
    host_quiet = 1;
    for (int round = 0; round < 2; round++)                   /* twice: nothing may be left behind by a run */
    for (aml_node *n = aml_child(aml_root(), NULL); n; n = aml_child(aml_root(), n)) {
        const char *nm = aml_name(n);
        if (aml_type(n) != AML_METHOD || (nm[0] != 'T' && nm[0] != 'E') || nm[1] < '0' || nm[1] > '9') continue;
        if (round == 1 && !memcmp(nm, "T018", 4)) continue;   /* loads a table: once */
        aml_obj *r = NULL;
        char name[5]; memcpy(name, nm, 5);
        u64 t0 = host_ms;
        int e = aml_eval(n, NULL, NULL, 0, &r);
        aml_value v; aml_get(r, &v);
        if (name[0] == 'T') {
            nt++;
            char err[160]; aml_last_error(err, sizeof err);
            CHECK(e == 0 && v.type == AML_INT && v.ival == 0, "%s: %s%s (step %llu)", name, e ? "error: " : "returned non-zero", e ? err : "", v.ival);
        } else {
            ne++;
            CHECK(e != 0, "%s should have failed", name);
            if (!memcmp(name, "E002", 4)) CHECK(host_ms - t0 >= 10000 && host_ms - t0 < 20000, "E002: loop guard after %llu ms", host_ms - t0);
        }
        aml_unref(r);
    }
    host_quiet = 0;
    printf("   %d T methods, %d E methods run (two rounds)\n", nt, ne);
    CHECK(nt >= 37 && ne == 10, "method counts");
    CHECK(notifies == 2 && last_notify == 0x80 && !strcmp(notify_path, "\\_SB_.PCI0.HERE"), "Notify callback (%d, %s)", notifies, notify_path);
    CHECK(host_global_locks == 0, "global lock balance %d", host_global_locks);
    CHECK(cmos[0x10] == 0xAB && cmos[0x12] == 0xEF && cmos[0x13] == 0xBE, "IndexField wrote the CMOS");
    CHECK(host_pci[0][0x1F][0][0x60] == 0x0A && host_pci[0][0x1F][0][0x61] == 0x0B, "PCI_Config field wrote 00:1f.0");

    /* the C API */
    aml_node *here = aml_find(NULL, "\\_SB.PCI0.HERE");
    CHECK(here != NULL, "aml_find");
    if (here) {
        char hid[16] = "";
        aml_hid(here, hid, sizeof hid);
        CHECK(!strcmp(hid, "TEST0002"), "_HID text %s", hid);
        CHECK(aml_match_id(here, "TESTCID1") && aml_match_id(here, "PNP0C50") && !aml_match_id(here, "PNP0C0A"), "_CID match");
        CHECK(aml_sta(here) == 0x0F && aml_sta(aml_find(NULL, "\\_SB.PCI0.GONE")) == 0 && aml_sta(aml_find(NULL, "\\_SB.PCI0.LPCB")) == 0x0F, "_STA");
        aml_res r[12];
        int n = aml_crs(here, r, 12);
        CHECK(n == 7, "_CRS entries %d", n);
        CHECK(r[0].type == AML_RES_MEM && r[0].base == 0xFED00000 && r[0].len == 0x1000, "Memory32Fixed");
        CHECK(r[1].type == AML_RES_IO && r[1].base == 0x60 && r[1].len == 1, "IO");
        CHECK(r[2].type == AML_RES_IRQ && r[2].irqs[0] == 9 && r[2].level && r[2].active_low && r[2].shared, "IRQ");
        CHECK(r[3].type == AML_RES_IRQ && r[3].irqs[0] == 43 && r[3].level && r[3].active_low && !r[3].shared, "Interrupt");
        CHECK(r[4].type == AML_RES_I2C && r[4].i2c_addr == 0x2C && r[4].i2c_speed == 400000 && !strcmp(r[4].source, "\\_SB.PCI0.I2C1"), "I2cSerialBus (%x %u %s)", r[4].i2c_addr, r[4].i2c_speed, r[4].source);
        CHECK(r[5].type == AML_RES_GPIO && r[5].gpio_int && r[5].irqs[0] == 0x55 && r[5].level && r[5].active_low && r[5].wake && !strcmp(r[5].source, "\\_SB.GPI0"), "GpioInt (%u %s)", r[5].irqs[0], r[5].source);
        CHECK(r[6].type == AML_RES_ADDR && r[6].base == 0x100000000ull && r[6].len == 0x100000000ull, "QWordMemory");
        u8 uuid[16];
        aml_uuid("3cdff6f7-4267-4555-ad05-b30a3d8938de", uuid);
        aml_obj *res = NULL;
        aml_value v;
        CHECK(aml_dsm(here, uuid, 1, 1, NULL, &res) == 0, "_DSM call");
        aml_get(res, &v);
        CHECK(v.type == AML_INT && v.ival == 0x20, "_DSM HID descriptor address");
        aml_unref(res);
    }
    u64 iv;
    CHECK(aml_eval_int(NULL, "\\INT0", &iv) == 0 && iv == 0x1234, "aml_eval_int of a Name");
    CHECK(aml_eval_int(NULL, "\\_SB.PCI0.LPCB.PRQA", &iv) == 0 && iv == 0x0A, "aml_eval_int of a field");
    aml_obj *args[2] = { aml_new_int(40), aml_new_int(2) }, *res = NULL;
    aml_value v;
    CHECK(aml_eval(NULL, "\\ADD2", args, 2, &res) == 0, "method with arguments");
    aml_get(res, &v);
    CHECK(v.ival == 42, "ADD2 = %llu", v.ival);
    aml_unref(res); aml_unref(args[0]); aml_unref(args[1]);
    CHECK(aml_eval(NULL, "\\NOPE", NULL, 0, NULL) < 0, "missing object");
    aml_stats_t st1;
    aml_get_stats(&st1);
    printf("   namespace: %u nodes, %u methods, %u devices; %llu opcodes run; %u objects live\n", st1.nodes, st1.methods, st1.devices, st1.ops, st1.objects_live);
    CHECK(st1.unknown_ops == 0, "unknown opcodes %u", st1.unknown_ops);
    CHECK(st1.loop_timeouts == 2, "loop timeouts %u", st1.loop_timeouts);
    /* T018's table adds 2 objects; everything else must be freed again */
    CHECK(st1.objects_live <= st0.objects_live + 4, "objects leaked: %u before, %u after", st0.objects_live, st1.objects_live);
    return 0;
}

/* ---- sweep over real firmware tables ---- */
static int sw_objs, sw_methods, sw_errs, sw_skipped;
static int sweep_walk(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    int t = aml_type(n);
    const char *nm = aml_name(n);
    if (t == AML_METHOD) {
        /* methods with arguments cannot be called blind; our _OSI is native */
        extern int amltest_method_args(aml_node *n);
        int na = amltest_method_args(n);
        if (na != 0) { sw_skipped++; return 0; }
        if (!memcmp(nm, "_PTS", 4) || !memcmp(nm, "_WAK", 4)) { sw_skipped++; return 0; }
        sw_methods++;
        aml_obj *r = NULL;
        if (aml_eval(n, NULL, NULL, 0, &r) < 0) {
            char p[120], e[160];
            aml_path(n, p, sizeof p); aml_last_error(e, sizeof e);
            sw_errs++;
            if (sw_errs <= 12) printf("   note: %s: %s\n", p, e);
        }
        aml_unref(r);
    } else if (t == AML_INT || t == AML_STR || t == AML_BUF || t == AML_PKG || t == AML_FIELD || t == AML_BUFFIELD) {
        sw_objs++;
        aml_obj *r = NULL;
        if (aml_eval(n, NULL, NULL, 0, &r) < 0) { char p[120]; aml_path(n, p, sizeof p); sw_errs++; if (sw_errs <= 12) printf("   note: read of %s failed\n", p); }
        aml_unref(r);
    }
    return 0;
}

static int sweep(int n, char **files)
{
    aml_init();
    aml_debug = 0;
    int load_errors = 0;
    for (int i = 0; i < n; i++) {
        u32 len;
        u8 *t = host_load_file(files[i], &len);
        if (!t || len < 36) { printf("FAIL cannot read %s\n", files[i]); return 1; }
        if (memcmp(t, "DSDT", 4) && memcmp(t, "SSDT", 4)) { printf("   (%s is a %.4s: skipped)\n", files[i], t); continue; }
        host_add_table(t);
        int e = aml_load_table(t, files[i]);
        printf("   %.4s %.6s %.8s: %u bytes, %d load error(s)\n", t, t + 10, t + 16, len, e);
        load_errors += e;
    }
    aml_reg_defaults();
    int inis = aml_init_devices();
    aml_stats_t st;
    aml_get_stats(&st);
    printf("   namespace: %u nodes, %u methods, %u devices; _INI ran for %d\n", st.nodes, st.methods, st.devices, inis);
    host_quiet = 1;
    aml_walk(NULL, sweep_walk, NULL);
    host_quiet = 0;
    aml_get_stats(&st);
    printf("   evaluated %d objects and %d methods (%d with arguments skipped): %d failed, %u loop timeouts, %llu opcodes\n",
           sw_objs, sw_methods, sw_skipped, sw_errs, st.loop_timeouts, st.ops);
    CHECK(load_errors == 0, "load errors: %d", load_errors);
    CHECK(st.unknown_ops == 0, "unknown opcodes: %u", st.unknown_ops);
    CHECK(sw_methods + sw_objs > 0, "nothing to evaluate");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "unit")) unit(argv[2]);
    else if (argc >= 3 && !strcmp(argv[1], "sweep")) sweep(argc - 2, argv + 2);
    else { printf("usage: amltest unit DIR | sweep DSDT [SSDT...]\n"); return 2; }
    printf("%s amltest %s: %d checks passed, %d failed\n", fails ? "FAIL" : "PASS", argv[1], passes, fails);
    return fails != 0;
}
