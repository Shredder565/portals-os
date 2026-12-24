/*
 * dw_i2c_drv.c - finding the DesignWare I2C controllers of a laptop:
 *
 *   PCI   Intel LPSS functions (class 0C80, the device IDs below): BAR 0 is
 *         the register window, power state D0, LPSS reset released. The
 *         function's namespace node (acpi_pci_node) carries the timing
 *         methods and is what I2cSerialBus resources of the devices on the
 *         bus name.
 *   ACPI  controllers that are not PCI functions (Haswell/Broadwell-ULT and
 *         Bay Trail in "ACPI mode", AMD): _HID INT33C2/INT33C3, INT3432/
 *         INT3433, 80860F41, 808622C1, INT3442..INT3447, AMD0010, AMDI0010,
 *         AMDI0510; the window is the memory resource of _CRS.
 *
 * Timing from the firmware when it provides it: SSCN (standard mode) and
 * FMCN (fast mode) return Package { SCL high count, SCL low count, SDA hold }.
 * Both kinds are attached in the driver's init (after the ACPI driver's, by
 * link order), so the client drivers' init already sees every bus.
 * QEMU has no such controller: this file is tested on the host only as far as
 * the core (dw_i2c.c) and the ACPI lookup go; see tests/input.
 */
#define I2C_IMPL
#include "dw_i2c.h"
#include "acpi/aml.h"

aml_node *acpi_pci_node(u16 seg, u8 bus, u8 dev, u8 fn) __attribute__((weak));
int acpi_ready(void) __attribute__((weak));

static const struct { u16 first, last; u32 clk_mhz; const char *name; } pci_ids[] = {
    { 0x9C61, 0x9C62, 100, "Lynx Point-LP" },   { 0x9CE1, 0x9CE2, 100, "Wildcat Point-LP" },
    { 0x0F41, 0x0F47, 100, "Bay Trail" },        { 0x22C1, 0x22C7, 133, "Cherry Trail" },
    { 0x9D60, 0x9D65, 120, "Sunrise Point-LP" }, { 0xA160, 0xA163, 120, "Sunrise Point-H" },
    { 0xA2E0, 0xA2E3, 120, "Union Point" },      { 0x9DE8, 0x9DEB, 216, "Cannon Point-LP" },
    { 0x9DC5, 0x9DC6, 216, "Cannon Point-LP" },  { 0xA368, 0xA36B, 216, "Cannon Lake-H" },
    { 0x02E8, 0x02EB, 216, "Comet Lake-LP" },    { 0x02C5, 0x02C6, 216, "Comet Lake-LP" },
    { 0x06E8, 0x06EB, 216, "Comet Lake-H" },     { 0x34E8, 0x34EB, 133, "Ice Lake-LP" },
    { 0x34C5, 0x34C6, 133, "Ice Lake-LP" },      { 0xA0E8, 0xA0EB, 133, "Tiger Lake-LP" },
    { 0xA0C5, 0xA0C6, 133, "Tiger Lake-LP" },    { 0x43E8, 0x43EA, 133, "Tiger Lake-H" },
    { 0x43AD, 0x43AE, 133, "Tiger Lake-H" },     { 0x51E8, 0x51EB, 133, "Alder Lake-P" },
    { 0x51C5, 0x51C6, 133, "Alder Lake-P" },     { 0x51D8, 0x51D9, 133, "Alder Lake-P" },
    { 0x54E8, 0x54EB, 133, "Alder Lake-N" },     { 0x7ACC, 0x7ACF, 133, "Alder Lake-S" },
    { 0x7AFC, 0x7AFD, 133, "Alder Lake-S" },     { 0x7A4C, 0x7A4F, 133, "Raptor Lake-S" },
    { 0x7A7C, 0x7A7D, 133, "Raptor Lake-S" },    { 0x7E78, 0x7E7B, 133, "Meteor Lake" },
    { 0x7E50, 0x7E51, 133, "Meteor Lake" },      { 0x4DE8, 0x4DEB, 133, "Jasper Lake" },
    { 0x4DC5, 0x4DC6, 133, "Jasper Lake" },      { 0x4B78, 0x4B7B, 133, "Elkhart Lake" },
    { 0x4B44, 0x4B45, 133, "Elkhart Lake" },     { 0x0AAC, 0x0AB8, 133, "Broxton" },
    { 0x5AAC, 0x5ABA, 133, "Apollo Lake" },      { 0x31AC, 0x31BA, 133, "Gemini Lake" },
};
static const struct { const char *hid; u32 clk_mhz; int resets; } acpi_ids[] = {
    { "INT33C2", 100, LPSS_PRIV_RESETS_BYT }, { "INT33C3", 100, LPSS_PRIV_RESETS_BYT }, { "INT3432", 100, LPSS_PRIV_RESETS_BYT }, { "INT3433", 100, LPSS_PRIV_RESETS_BYT },
    { "80860F41", 100, LPSS_PRIV_RESETS_BYT }, { "808622C1", 133, LPSS_PRIV_RESETS_BYT },
    { "INT3442", 120, LPSS_PRIV_RESETS }, { "INT3443", 120, LPSS_PRIV_RESETS }, { "INT3444", 120, LPSS_PRIV_RESETS }, { "INT3445", 120, LPSS_PRIV_RESETS },
    { "INT3446", 120, LPSS_PRIV_RESETS }, { "INT3447", 120, LPSS_PRIV_RESETS },
    { "AMD0010", 133, 0 }, { "AMDI0010", 133, 0 }, { "AMDI0510", 133, 0 },
};

/* SSCN / FMCN of the controller's namespace node */
static void dw_i2c_acpi_timing(dw_i2c *d, void *node)
{
    static const char *const names[2] = { "SSCN", "FMCN" };
    for (int k = 0; node && k < 2; k++) {
        aml_obj *p = NULL;
        u64 h = 0, l = 0, hold = 0;
        if (!aml_exists(node, names[k]) || aml_eval(node, names[k], NULL, 0, &p) < 0 || !p) continue;
        if (!aml_pkg_int(p, 0, &h) && !aml_pkg_int(p, 1, &l) && h && l) {
            if (k == 0) { d->ss_hcnt = (u32)h; d->ss_lcnt = (u32)l; } else { d->fs_hcnt = (u32)h; d->fs_lcnt = (u32)l; }
            if (!aml_pkg_int(p, 2, &hold) && hold && (k == 1 || !d->sda_hold)) d->sda_hold = (u32)hold;
        }
        aml_unref(p);
    }
}

static int n_found;
static driver_t dw_driver;

static void attach(dw_i2c *d, const char *what, const char *where)
{
    dw_i2c_acpi_timing(d, d->bus.acpi_node);
    if (dw_i2c_init(d)) { klog("i2c", "%s at %s: not a DesignWare I2C controller (type 0x%x)\n", what, where, d->base ? *(volatile u32 *)(d->base + DW_IC_COMP_TYPE) : 0); kfree(d); return; }
    char path[80] = "no ACPI node";
    if (d->bus.acpi_node) aml_path(d->bus.acpi_node, path, sizeof path);
    klog("i2c", "%s: DesignWare I2C %s at %s (%s), version %c.%c%c, %u MHz, FIFO %u/%u, %s mode (SCL high/low %u/%u)\n", d->bus.name, what, where, path,
         (char)(d->version >> 24), (char)(d->version >> 16), (char)(d->version >> 8), d->clk_hz / 1000000, d->tx_depth, d->rx_depth,
         d->bus.speed_hz > 100000 ? "fast" : "standard", d->bus.speed_hz > 100000 ? d->fs_hcnt : d->ss_hcnt, d->bus.speed_hz > 100000 ? d->fs_lcnt : d->ss_lcnt);
    n_found++;
}

static void attach_pci(pci_dev_t *pd, u32 clk_mhz, const char *name)
{
    if (!pd->bar[0] || (pd->bar_flags[0] & PCI_BAR_IO)) return;
    int pm = pci_find_cap(pd, 0x01);
    if (pm && (pci_read16(pd, (u16)(pm + 4)) & 3)) {           /* D3 -> D0 */
        pci_write16(pd, (u16)(pm + 4), (u16)(pci_read16(pd, (u16)(pm + 4)) & ~3u));
        sleep_ms(10);
    }
    pci_enable(pd, 1);
    dw_i2c *d = kzalloc(sizeof *d);
    if (!d) return;
    d->base = pci_map_bar(pd, 0);
    if (!d->base) { kfree(d); return; }
    d->clk_hz = clk_mhz * 1000000;
    d->resets_off = pd->bar_size[0] >= 0x300 ? LPSS_PRIV_RESETS : 0;
    if (pd->device_id >= 0x0F41 && pd->device_id <= 0x0F47) d->resets_off = LPSS_PRIV_RESETS_BYT;
    if (pd->device_id >= 0x22C1 && pd->device_id <= 0x22C7) d->resets_off = LPSS_PRIV_RESETS_BYT;
    if (acpi_pci_node) d->bus.acpi_node = acpi_pci_node(pd->segment, pd->bus, pd->dev, pd->fn);
    char where[24];
    fmt_snprintf(where, sizeof where, "PCI %02x:%02x.%x", pd->bus, pd->dev, pd->fn);
    pd->driver = &dw_driver;
    pd->driver_data = d;
    attach(d, name, where);
}

static int acpi_cb(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    if (aml_type(n) != AML_DEVICE || !aml_exists(n, "_HID")) return 0;
    char hid[16] = "";
    if (aml_hid(n, hid, sizeof hid)) return 0;
    for (unsigned i = 0; i < sizeof acpi_ids / sizeof *acpi_ids; i++) {
        if (strcmp(hid, acpi_ids[i].hid)) continue;
        if (!(aml_sta(n) & 1)) return 1;
        aml_res r[8];
        int nr = aml_crs(n, r, 8);
        for (int k = 0; k < nr; k++) {
            if (r[k].type != AML_RES_MEM || !r[k].base || r[k].len < 0x100) continue;
            dw_i2c *d = kzalloc(sizeof *d);
            if (!d) return 1;
            d->base = map_mmio(r[k].base, r[k].len);
            if (!d->base) { kfree(d); return 1; }
            d->clk_hz = acpi_ids[i].clk_mhz * 1000000;
            d->resets_off = r[k].len > (u64)acpi_ids[i].resets ? acpi_ids[i].resets : 0;
            d->bus.acpi_node = n;
            char where[32];
            fmt_snprintf(where, sizeof where, "memory 0x%llx", r[k].base);
            attach(d, hid, where);
            break;
        }
        return 1;
    }
    return 0;
}

static void cmd_i2c(const char *args)
{
    (void)args;
    if (!i2c_count()) { kprintf("no I2C controllers\n"); return; }
    for (int i = 0; i < i2c_count(); i++) {
        i2c_bus *b = i2c_get(i);
        dw_i2c *d = b->priv;
        char path[80] = "-";
        if (b->acpi_node) aml_path(b->acpi_node, path, sizeof path);
        kprintf("%s: %s, %u Hz, %u transfers, %u errors (last abort source 0x%x)\n", b->name, path, b->speed_hz, b->n_xfers, b->n_errors, d ? d->last_abort : 0);
    }
    if (!strncmp(args, "scan", 4)) {
        for (int i = 0; i < i2c_count(); i++) {
            kprintf("%s:", i2c_get(i)->name);
            for (u16 a = 0x08; a < 0x78; a++) { u8 b; if (i2c_read(i2c_get(i), a, &b, 1) == 0) kprintf(" 0x%02x", a); }
            kprintf("\n");
        }
    }
}

/* S3: nobody programs these controllers and what hangs on them (touchpads) again yet. */
static const char *dw_blocked(void *ctx) { (void)ctx; return "its driver cannot restart the controller (and a touchpad on it) after S3 yet"; }
static pm_dev_t dw_pm = { .name = "I2C", .order = PM_INPUT, .blocked = dw_blocked };

static int dw_drv_init(void)
{
    if (acpi_ready && acpi_ready()) aml_walk(NULL, acpi_cb, NULL);
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *pd = pci_get(i);
        if (pd->vendor_id != 0x8086 || pd->driver) continue;
        for (unsigned k = 0; k < sizeof pci_ids / sizeof *pci_ids; k++)
            if (pd->device_id >= pci_ids[k].first && pd->device_id <= pci_ids[k].last) { attach_pci(pd, pci_ids[k].clk_mhz, pci_ids[k].name); break; }
    }
    if (n_found) pm_register(&dw_pm);
    if (n_found) kapi_shell_command("i2c", "i2c [scan]  I2C controllers (and the addresses that answer)", cmd_i2c);
    return 0;
}

static driver_t dw_driver = { "dw-i2c", dw_drv_init, NULL };
KAPI_DRIVER(dw_driver);
