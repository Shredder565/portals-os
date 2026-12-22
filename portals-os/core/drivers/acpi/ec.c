/*
 * ec.c - the ACPI embedded controller (the laptop's keyboard/battery/fan
 * microcontroller): two I/O ports (data, usually 0x62; command/status,
 * usually 0x66), found through the ECDT table (usable before the namespace
 * is initialised) or a PNP0C09 device (_CRS, _GPE).
 *
 *   status bits: 0 OBF (data for us), 1 IBF (the EC is still reading), 5 SCI_EVT
 *   commands:    0x80 read byte, 0x81 write byte, 0x84 query event
 *
 * AML reaches the EC's RAM through the EmbeddedControl address space (we
 * install the handler and run _REG(3, 1), which firmware uses as its "EC is
 * usable" flag). When the EC wants attention it raises its GPE; we ask which
 * event (query) and run the matching \...EC._Qxx method, which typically
 * Notifies the battery, the AC adapter or the lid.
 */
#include "aml_int.h"
#include "acpi.h"

#define EC_OBF 0x01
#define EC_IBF 0x02
#define EC_SCI 0x20

static struct {
    int present, gpe, ns_done;
    u32 data, cmd;
    aml_node *node;
    kevent_t lock;
    int lock_init;
    ec_stats_t st;
} ec;

static void ec_lock(void) { if (!ec.lock_init) { kevent_init(&ec.lock, 0, 1); ec.lock_init = 1; } kevent_wait(&ec.lock, KWAIT_INFINITE); }
static void ec_unlock(void) { kevent_set(&ec.lock); }

static int wait_status(u8 mask, u8 want)
{
    for (int i = 0; i < 20000; i++) {                        /* up to ~1 s */
        if (((u8)aml_os_io_read(ec.cmd, 8) & mask) == want) return 0;
        aml_os_stall(50);
    }
    ec.st.timeouts++;
    return -1;
}

static int transaction(u8 command, const u8 *w, int wn, u8 *r, int rn)
{
    int ret = -1;
    ec_lock();
    if (wait_status(EC_IBF, 0)) goto out;
    aml_os_io_write(ec.cmd, 8, command);
    for (int i = 0; i < wn; i++) {
        if (wait_status(EC_IBF, 0)) goto out;
        aml_os_io_write(ec.data, 8, w[i]);
    }
    for (int i = 0; i < rn; i++) {
        if (wait_status(EC_OBF, EC_OBF)) goto out;
        r[i] = (u8)aml_os_io_read(ec.data, 8);
    }
    if (!rn && wait_status(EC_IBF, 0)) goto out;
    ret = 0;
out:
    ec_unlock();
    return ret;
}

int ec_present(void) { return ec.present; }
int ec_read(u8 addr, u8 *v) { if (!ec.present) return -1; ec.st.reads++; return transaction(0x80, &addr, 1, v, 1); }
int ec_write(u8 addr, u8 v) { if (!ec.present) return -1; u8 w[2] = { addr, v }; ec.st.writes++; return transaction(0x81, w, 2, NULL, 0); }
int ec_query(u8 *q) { if (!ec.present) return -1; ec.st.queries++; return transaction(0x84, NULL, 0, q, 1); }

static int ec_region(void *ctx, aml_node *region, int write, u64 addr, int width, u64 *value)
{
    (void)ctx; (void)region;
    if (!write) *value = 0;
    for (int i = 0; i < width / 8; i++) {
        u8 b = write ? (u8)(*value >> (8 * i)) : 0;
        if (write ? ec_write((u8)(addr + (u64)i), b) : ec_read((u8)(addr + (u64)i), &b)) return -1;
        if (!write) *value |= (u64)b << (8 * i);
    }
    return 0;
}

/* The EC's GPE fired (or we poll): run every pending query's _Qxx. */
void ec_gpe(int gpe, void *ctx)
{
    (void)gpe; (void)ctx;
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 0; i < 16; i++) {
        if (!((u8)aml_os_io_read(ec.cmd, 8) & EC_SCI)) break;
        u8 q = 0;
        if (ec_query(&q) || !q) break;
        char name[5] = { '_', 'Q', hx[q >> 4], hx[q & 15], 0 };
        if (ec.node && aml_exists(ec.node, name)) aml_eval(ec.node, name, NULL, 0, NULL);
        else if (aml_debug) aml_os_log("[acpi] EC query 0x%02x: no %s method\n", q, name);
    }
}

static void ec_start(void)
{
    ec.present = 1;
    aml_install_region_handler(AML_SPACE_EC, ec_region, NULL);    /* runs _REG(3, 1) */
    if (ec.gpe >= 0 && acpi_gpe_install(ec.gpe, ec_gpe, NULL) < 0) aml_os_log("[acpi] EC: GPE 0x%x is outside the GPE blocks; events are polled\n", ec.gpe);
}

int ec_init_ecdt(const u8 *t)
{
    if (!t || memcmp(t, "ECDT", 4) || rd32(t + 4) < 66) return -1;
    if (t[36] != 1 || t[48] != 1) return -1;                 /* both registers must be I/O ports */
    ec.cmd = (u32)rd64(t + 40); ec.data = (u32)rd64(t + 52);
    ec.gpe = t[64];
    fmt_snprintf(ec.st.path, sizeof ec.st.path, "%s", (const char *)t + 65);
    ec.node = aml_find(NULL, ec.st.path);
    aml_os_log("[acpi] EC from the ECDT: data port 0x%x, command port 0x%x, GPE 0x%x, %s\n", ec.data, ec.cmd, ec.gpe, ec.st.path);
    ec_start();
    return 0;
}

static int find_ec(aml_node *n, int depth, void *ctx)
{
    (void)depth;
    if (aml_type(n) != AML_DEVICE) return 0;
    if (!aml_find(n, "_HID") || !aml_match_id(n, "PNP0C09")) return 0;
    if (!(aml_sta(n) & 1)) return 1;
    *(aml_node **)ctx = n;
    return -1;
}

int ec_init_namespace(void)
{
    if (ec.ns_done) return ec.present ? 0 : -1;
    ec.ns_done = 1;
    aml_node *n = NULL;
    aml_walk(NULL, find_ec, &n);
    if (!n) return ec.present ? 0 : -1;
    aml_res r[8];
    int nr = aml_crs(n, r, 8), io = 0;
    u32 ports[2] = { 0, 0 };
    for (int i = 0; i < nr && io < 2; i++) if (r[i].type == AML_RES_IO) ports[io++] = (u32)r[i].base;
    if (io < 2 && !ec.present) { aml_os_log("[acpi] EC %s: no I/O ports in _CRS\n", aml_name(n)); return -1; }
    int gpe = -1;
    aml_obj *g = NULL;
    if (aml_eval(n, "_GPE", NULL, 0, &g) == 0 && g) {
        u64 v;
        if (g->type == AML_PKG) { if (!aml_pkg_int(g, 0, &v) || !aml_pkg_int(g, 1, &v)) gpe = (int)v; }
        else if (!to_int(g, &v)) gpe = (int)v;
    }
    aml_unref(g);
    int was = ec.present;
    ec.node = n;
    aml_path(n, ec.st.path, sizeof ec.st.path);
    if (!was) {
        ec.data = ports[0]; ec.cmd = ports[1]; ec.gpe = gpe;
        if ((u8)aml_os_io_read(ec.cmd, 8) == 0xFF) { aml_os_log("[acpi] EC %s: nothing answers at port 0x%x\n", ec.st.path, ec.cmd); return -1; }
        ec_start();
    }
    aml_os_log("[acpi] EC %s: data port 0x%x, command port 0x%x, GPE 0x%x%s\n", ec.st.path, ec.data, ec.cmd, ec.gpe, was ? " (started from the ECDT)" : "");
    ec_gpe(ec.gpe, NULL);                                    /* events that were waiting */
    return 0;
}

void ec_get_stats(ec_stats_t *s) { ec.st.data_port = (u16)ec.data; ec.st.cmd_port = (u16)ec.cmd; ec.st.gpe = ec.gpe; *s = ec.st; }
