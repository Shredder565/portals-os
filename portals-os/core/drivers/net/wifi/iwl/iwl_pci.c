/*
 * iwl_pci.c - the Intel Wi-Fi driver's place in the Portals kernel: PCI
 * probe, register and DMA access, the interrupt, and reading the firmware
 * files from C:\PORTALS\FIRMWARE (or C:\PORTALS\SYSTEM\FIRMWARE).
 *
 * UNTESTED ON HARDWARE: no real Intel card has run this driver. See README.md.
 */
#include "iwl.h"
#include "../wifi_kernel.h"

u32  iwl_os_read32(iwl_softc *sc, u32 reg) { return ng_rd32(sc->regs + reg); }
void iwl_os_write32(iwl_softc *sc, u32 reg, u32 v) { ng_wr32(sc->regs + reg, v); }
void *iwl_os_dma_alloc(iwl_softc *sc, size_t bytes, u64 *phys) { (void)sc; return ng_dma_alloc(bytes, phys); }
void iwl_os_sleep_ms(iwl_softc *sc, int ms) { (void)sc; sleep_ms((u64)ms); }
void iwl_os_udelay(iwl_softc *sc, int us) { (void)sc; udelay((u64)us); }

int iwl_os_read_file(iwl_softc *sc, const char *name, u8 **data, u32 *len)
{
    char path[128];
    void *file;
    (void)sc;
    volume_t *v = fs_volume('C');
    if (!v) return -1;
    /* C:\PORTALS\FIRMWARE is where the user puts the files; C:\PORTALS\SYSTEM\FIRMWARE is accepted too */
    fmt_snprintf(path, sizeof path, "PORTALS\\FIRMWARE\\%s", name);
    if (v->fs->open(v->vol, path, FS_O_READ, &file) != 0) {
        fmt_snprintf(path, sizeof path, "PORTALS\\SYSTEM\\FIRMWARE\\%s", name);
        if (v->fs->open(v->vol, path, FS_O_READ, &file) != 0) return -1;
    }
    u64 size = v->fs->size(file);
    u8 *buf = size && size < (16u << 20) ? kmalloc(size) : NULL;
    s64 got = buf ? v->fs->read(file, 0, buf, size) : -1;
    v->fs->close(file);
    if (got != (s64)size) { if (buf) kfree(buf); ILOG("%s: could not be read\n", path); return -1; }
    *data = buf; *len = (u32)size;
    return 0;
}
void iwl_os_free_file(iwl_softc *sc, u8 *data) { (void)sc; kfree(data); }

static void iwl_irq(int vector, void *ctx)
{
    iwl_softc *sc = ctx;
    (void)vector;
    if (!sc->started) return;
    u32 inta = ng_rd32(sc->regs + CSR_INT);
    if (!inta || inta == 0xFFFFFFFF) return;               /* not ours (shared line), or the card is gone */
    ng_wr32(sc->regs + CSR_INT_MASK, 0);                   /* quiet until the wifi thread has looked (it turns them on again) */
    wifi_kernel_wake();
}

static wifi_dev *iwl_start(void *arg)
{
    iwl_softc *sc = arg;
    pci_dev_t *pci = sc->os;
    sc->irq_mode = ng_irq_pci(pci, iwl_irq, sc, 0) ? 1 : 0;
    ILOG("%s: interrupts %s\n", sc->cfg->name, sc->irq_mode ? "MSI/INTx" : "not available, polling");
    if (iwl_attach(sc) < 0) return NULL;
    return &sc->wd;
}

static int iwl_probe(pci_dev_t *d)
{
    if (d->vendor_id != 0x8086 || d->class_code != 0x02 || d->subclass != 0x80) return -1;
    const iwl_cfg *cfg = iwl_find_cfg(d->device_id);
    if (!cfg) {
        /* the first-generation cards: recognised, so that nobody takes the silence for a fault, but not driven */
        static const struct { u16 id; const char *name; } old[] = {
            { 0x08B1, "Wireless-AC 7260" }, { 0x08B2, "Wireless-AC 7260" }, { 0x08B3, "Wireless-AC 3160" }, { 0x08B4, "Wireless-AC 3160" },
            { 0x095A, "Wireless-AC 7265" }, { 0x095B, "Wireless-AC 7265" }, { 0x3165, "Wireless-AC 3165" }, { 0x3166, "Wireless-AC 3165" },
            { 0x24FB, "Wireless-AC 3168" }, { 0x24F3, "Wireless-AC 8260" }, { 0x24F4, "Wireless-AC 8260" }, { 0x24FD, "Wireless-AC 8265" },
            { 0x2526, "Wireless-AC 9260" }, { 0x271B, "Wireless-AC 9260" }, { 0x9DF0, "Wireless-AC 9560" }, { 0xA370, "Wireless-AC 9560" },
            { 0x31DC, "Wireless-AC 9560" }, { 0x30DC, "Wireless-AC 9560" }, { 0x02F0, NULL } };
        const char *name = "wireless card";
        for (int i = 0; old[i].name; i++) if (old[i].id == d->device_id) name = old[i].name;
        ILOG("PCI %02x:%02x.%x: Intel %s (8086:%04x) is recognised but NOT supported yet: this driver speaks the second/third-generation transport "
             "(AX200, AX201, AX210, AX211); the 7260/8265/9260 generation needs the first-generation one (drivers/net/wifi/iwl/README.md)\n",
             d->bus, d->dev, d->fn, name, d->device_id);
        return -1;
    }
    if (!d->bar[0] || (d->bar_flags[0] & PCI_BAR_IO)) return -1;
    iwl_softc *sc = kzalloc(sizeof *sc);
    if (!sc) return -1;
    sc->cfg = cfg;
    sc->os = d;
    pci_enable(d, 1);
    pci_write8(d, 0x41, 0);                                /* PCI retry timeout: must not interfere with the CPU's sleep states */
    sc->regs = pci_map_regs(d, 0);
    if (!sc->regs) { kfree(sc); return -1; }
    ILOG("PCI %02x:%02x.%x: %s (%04x), hardware revision %08x\n", d->bus, d->dev, d->fn, cfg->name, d->device_id, ng_rd32(sc->regs + CSR_HW_REV));
    d->driver_data = sc;
    wifi_kernel_add_adapter(cfg->name, iwl_start, sc);
    return 0;
}

static driver_t iwl_driver = { "iwl", NULL, iwl_probe };
KAPI_DRIVER(iwl_driver);
