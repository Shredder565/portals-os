/*
 * pci.c - PCI configuration access, bus enumeration, BAR sizing and MSI.
 *
 * Configuration space: PCI Express ECAM (memory-mapped, 4 KB per function)
 * from the ACPI MCFG table if there is one, else the legacy I/O ports
 * 0xCF8/0xCFC (first 256 bytes only). Enumeration starts at bus 0 and
 * follows PCI-to-PCI bridges to their secondary buses. Every function is
 * recorded in a pci_dev_t (kapi.h) with its BARs sized (decoding is turned
 * off while the size is probed, then restored).
 */
#include "core.h"

#define MAX_PCI 128
static pci_dev_t devs[MAX_PCI];
static int n_devs;
static volatile u8 *bus_map[256];
static spinlock_t cfg_lock = SPINLOCK_INIT;

static volatile u8 *ecam(u8 bus, u8 dev, u8 fn)
{
    if (!acpi_mcfg_base || bus < acpi_mcfg_bus_start || bus > acpi_mcfg_bus_end) return NULL;
    if (!bus_map[bus]) bus_map[bus] = map_mmio(acpi_mcfg_base + ((u64)(bus - acpi_mcfg_bus_start) << 20), 1 << 20);
    if (!bus_map[bus]) return NULL;
    return bus_map[bus] + ((u32)dev << 15) + ((u32)fn << 12);
}

static u32 cfg_read(u8 bus, u8 dev, u8 fn, u16 off, int size)
{
    volatile u8 *e = ecam(bus, dev, fn);
    if (e) {
        if (size == 1) return *(volatile u8 *)(e + off);
        if (size == 2) return *(volatile u16 *)(e + off);
        return *(volatile u32 *)(e + off);
    }
    if (off >= 256) return 0xFFFFFFFF;
    u64 f = spin_lock_irqsave(&cfg_lock);
    outl(0xCF8, 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC));
    u32 v = inl(0xCFC) >> ((off & 3) * 8);
    spin_unlock_irqrestore(&cfg_lock, f);
    return size == 1 ? (v & 0xFF) : size == 2 ? (v & 0xFFFF) : v;
}

static void cfg_write(u8 bus, u8 dev, u8 fn, u16 off, u32 v, int size)
{
    volatile u8 *e = ecam(bus, dev, fn);
    if (e) {
        if (size == 1) *(volatile u8 *)(e + off) = (u8)v;
        else if (size == 2) *(volatile u16 *)(e + off) = (u16)v;
        else *(volatile u32 *)(e + off) = v;
        return;
    }
    if (off >= 256) return;
    u64 f = spin_lock_irqsave(&cfg_lock);
    outl(0xCF8, 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC));
    if (size == 4) outl(0xCFC, v);
    else {
        u32 old = inl(0xCFC), sh = (off & 3) * 8, mask = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
        outl(0xCFC, (old & ~mask) | ((v << sh) & mask));
    }
    spin_unlock_irqrestore(&cfg_lock, f);
}

u8   pci_read8(pci_dev_t *d, u16 off)  { return (u8)cfg_read(d->bus, d->dev, d->fn, off, 1); }
u16  pci_read16(pci_dev_t *d, u16 off) { return (u16)cfg_read(d->bus, d->dev, d->fn, off, 2); }
u32  pci_read32(pci_dev_t *d, u16 off) { return cfg_read(d->bus, d->dev, d->fn, off, 4); }
void pci_write8(pci_dev_t *d, u16 off, u8 v)   { cfg_write(d->bus, d->dev, d->fn, off, v, 1); }
void pci_write16(pci_dev_t *d, u16 off, u16 v) { cfg_write(d->bus, d->dev, d->fn, off, v, 2); }
void pci_write32(pci_dev_t *d, u16 off, u32 v) { cfg_write(d->bus, d->dev, d->fn, off, v, 4); }

int pci_count(void) { return n_devs; }
pci_dev_t *pci_get(int i) { return i >= 0 && i < n_devs ? &devs[i] : NULL; }

pci_dev_t *pci_find(u16 vendor, u16 device, pci_dev_t *after)
{
    for (int i = after ? (int)(after - devs) + 1 : 0; i < n_devs; i++)
        if ((vendor == 0xFFFF || devs[i].vendor_id == vendor) && (device == 0xFFFF || devs[i].device_id == device))
            return &devs[i];
    return NULL;
}

pci_dev_t *pci_find_class(u8 cls, u8 sub, int prog_if, pci_dev_t *after)
{
    for (int i = after ? (int)(after - devs) + 1 : 0; i < n_devs; i++)
        if (devs[i].class_code == cls && devs[i].subclass == sub && (prog_if < 0 || devs[i].prog_if == prog_if))
            return &devs[i];
    return NULL;
}

/* D3 (asleep) -> D0. Laptops' firmware leaves devices nobody needed at start like that (Thunderbolt's USB controller): they
 * answer configuration reads, but every register reads as all ones. Some forget their BARs on the way: put back. */
static void wake(pci_dev_t *d)
{
    int pm = pci_find_cap(d, 0x01);
    if (!pm) return;
    u16 st = pci_read16(d, pm + 4);
    if (st == 0xFFFF || !(st & 3)) return;
    u32 cfg[16];
    for (int r = 0; r < 16; r++) cfg[r] = pci_read32(d, (u16)(4 * r));
    pci_write16(d, pm + 4, (u16)(st & ~(3 | 0x8000)));     /* bit 15 (PME status) is cleared by writing 1: leave it */
    udelay(10000);                                         /* PCI PM: 10 ms before the first access */
    for (int r = 3; r < 16; r++)
        if (r != 7 && r != 11 && r != 13 && r != 14 && pci_read32(d, (u16)(4 * r)) != cfg[r]) pci_write32(d, (u16)(4 * r), cfg[r]);
    if (d->header_type == 1) pci_write16(d, 0x1C, (u16)cfg[7]);
    pci_write16(d, 4, (u16)cfg[1]);
    kprintf("[portals] PCI %02x:%02x.%x was asleep (D%d)%s\n", d->bus, d->dev, d->fn, st & 3,
            pci_read16(d, pm + 4) & 3 ? " and does not wake up" : ": woken up");
}

/* The bridges on the way to bus `bus`, the one next to the CPU first: awake, and passing memory accesses on. */
static void wake_path(u8 bus, int depth)
{
    if (!bus || depth > 8) return;
    for (int i = 0; i < n_devs; i++) {
        pci_dev_t *b = &devs[i];
        if (b->header_type != 1 || pci_read8(b, 0x19) != bus) continue;
        wake_path(b->bus, depth + 1);
        wake(b);
        u16 cmd = pci_read16(b, 4), base = pci_read16(b, 0x20) & 0xFFF0, limit = pci_read16(b, 0x22) & 0xFFF0;
        int low = !base && limit != 0xFFF0;                 /* never set up: it would claim the first MB(s) */
        if (cmd != 0xFFFF && (cmd & 6) != 6 && !low) pci_write16(b, 4, cmd | 6);
        return;
    }
}

void pci_enable(pci_dev_t *d, int bus_master)
{
    wake_path(d->bus, 0);
    wake(d);
    u16 cmd = pci_read16(d, 4) | 0x3;                      /* I/O + memory space */
    if (bus_master) cmd |= 0x4;
    pci_write16(d, 4, cmd);
}

int pci_find_cap(pci_dev_t *d, u8 id)
{
    if (!(pci_read16(d, 6) & 0x10)) return 0;
    u8 p = pci_read8(d, 0x34) & 0xFC;
    for (int n = 0; p && n < 48; n++) {
        if (pci_read8(d, p) == id) return p;
        p = pci_read8(d, p + 1) & 0xFC;
    }
    return 0;
}

void *pci_map_bar(pci_dev_t *d, int bar)
{
    if (bar < 0 || bar > 5 || !d->bar[bar] || (d->bar_flags[bar] & PCI_BAR_IO)) return NULL;
    return map_mmio(d->bar[bar], d->bar_size[bar] ? d->bar_size[bar] : 4096);
}

/* The registers in a memory BAR, for a driver's first contact; NULL if nobody answers there: a read then gives all ones,
 * and no device's first register looks like that. */
int pci_answers(pci_dev_t *d, volatile void *regs)
{
    if (*(volatile u32 *)regs != 0xFFFFFFFF) return 1;
    int pm = pci_find_cap(d, 0x01);
    kprintf("[portals] PCI %02x:%02x.%x %04x:%04x does not answer (command %04x, power D%d): left alone\n", d->bus, d->dev, d->fn,
            d->vendor_id, d->device_id, pci_read16(d, 4), pm ? pci_read16(d, pm + 4) & 3 : 0);
    return 0;
}

void *pci_map_regs(pci_dev_t *d, int bar)
{
    void *m = pci_map_bar(d, bar);
    return m && pci_answers(d, m) ? m : NULL;
}

int pci_enable_msi(pci_dev_t *d, int vector)
{
    int c = pci_find_cap(d, 0x05);
    if (!c) return -1;
    u16 ctl = pci_read16(d, c + 2);
    pci_write32(d, c + 4, 0xFEE00000u | (cpus[0].apic_id << 12));
    if (ctl & 0x80) { pci_write32(d, c + 8, 0); pci_write16(d, c + 12, (u16)vector); }
    else pci_write16(d, c + 8, (u16)vector);
    ctl = (ctl & ~0x70) | 1;                               /* one vector, enabled */
    pci_write16(d, c + 2, ctl);
    pci_write16(d, 4, pci_read16(d, 4) | (1 << 10));       /* INTx off */
    return 0;
}

static void size_bars(pci_dev_t *d)
{
    int nbars = d->header_type == 0 ? 6 : d->header_type == 1 ? 2 : 0;
    u16 cmd = pci_read16(d, 4);
    pci_write16(d, 4, cmd & ~3);                           /* decoding off while probing */
    for (int i = 0; i < nbars; i++) {
        u16 off = 0x10 + 4 * i;
        u32 v = pci_read32(d, off);
        pci_write32(d, off, 0xFFFFFFFF);
        u32 sz = pci_read32(d, off);
        pci_write32(d, off, v);
        if (!sz || sz == 0xFFFFFFFF) continue;
        if (v & 1) {                                       /* I/O BAR */
            d->bar[i] = v & ~3u;
            d->bar_size[i] = (~(sz & ~3u) + 1) & 0xFFFF;
            d->bar_flags[i] = PCI_BAR_IO;
            continue;
        }
        u64 base = v & ~0xFull, mask = sz & ~0xFull;
        d->bar_flags[i] = (v & 8) ? PCI_BAR_PREFETCH : 0;
        if (((v >> 1) & 3) == 2 && i + 1 < nbars) {        /* 64-bit BAR */
            u32 hi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, 0xFFFFFFFF);
            u32 szhi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, hi);
            base |= (u64)hi << 32;
            mask |= (u64)szhi << 32;
            d->bar_flags[i] |= PCI_BAR_64;
            d->bar[i] = base;
            d->bar_size[i] = ~mask + 1;
            i++;
            continue;
        }
        d->bar[i] = base;
        d->bar_size[i] = (u32)(~(u32)mask + 1);
    }
    pci_write16(d, 4, cmd);
}

static void scan_bus(u8 bus, int depth);

static void scan_fn(u8 bus, u8 dev, u8 fn, int depth)
{
    u32 id = cfg_read(bus, dev, fn, 0, 4);
    if ((id & 0xFFFF) == 0xFFFF || n_devs >= MAX_PCI) return;
    pci_dev_t *d = &devs[n_devs++];
    memset(d, 0, sizeof *d);
    d->bus = bus; d->dev = dev; d->fn = fn;
    d->vendor_id = (u16)id; d->device_id = (u16)(id >> 16);
    u32 cls = cfg_read(bus, dev, fn, 8, 4);
    d->revision = (u8)cls; d->prog_if = (u8)(cls >> 8); d->subclass = (u8)(cls >> 16); d->class_code = (u8)(cls >> 24);
    d->header_type = (u8)(cfg_read(bus, dev, fn, 0x0E, 1) & 0x7F);
    d->irq_line = (u8)cfg_read(bus, dev, fn, 0x3C, 1);
    d->irq_pin = (u8)cfg_read(bus, dev, fn, 0x3D, 1);
    size_bars(d);
    if (d->header_type == 1 && depth < 8) {                /* bridge: scan behind it */
        u8 sec = (u8)cfg_read(bus, dev, fn, 0x19, 1);
        if (sec > bus) scan_bus(sec, depth + 1);
    }
}

static void scan_bus(u8 bus, int depth)
{
    for (u8 dev = 0; dev < 32; dev++) {
        if ((cfg_read(bus, dev, 0, 0, 2) & 0xFFFF) == 0xFFFF) continue;
        scan_fn(bus, dev, 0, depth);
        if (cfg_read(bus, dev, 0, 0x0E, 1) & 0x80)
            for (u8 fn = 1; fn < 8; fn++) scan_fn(bus, dev, fn, depth);
    }
}

static const char *class_name(u8 c, u8 s)
{
    switch (c) {
    case 1: return s == 6 ? "SATA" : s == 8 ? "NVMe" : s == 1 ? "IDE" : "storage";
    case 2: return "network";
    case 3: return "display";
    case 4: return "multimedia";
    case 6: return s == 4 ? "PCI bridge" : "bridge";
    case 0xC: return s == 3 ? "USB" : s == 5 ? "SMBus" : "serial bus";
    }
    return "other";
}

void pci_init(void)
{
    scan_bus(0, 0);
    /* host bridges with several root buses (no bridge leads to them) */
    if (acpi_mcfg_base)
        for (int b = 1; b <= acpi_mcfg_bus_end && b < 256 && n_devs < MAX_PCI; b++) {
            int seen = 0;
            for (int i = 0; i < n_devs; i++) if (devs[i].bus == b) { seen = 1; break; }
            if (seen) continue;
            int bridged = 0;
            for (int i = 0; i < n_devs; i++)
                if (devs[i].header_type == 1 && pci_read8(&devs[i], 0x19) <= b && pci_read8(&devs[i], 0x1A) >= b) bridged = 1;
            if (!bridged && b < 8 && (cfg_read((u8)b, 0, 0, 0, 2) & 0xFFFF) != 0xFFFF) scan_bus((u8)b, 1);
        }
    kprintf("[portals] PCI: %d functions (%s)\n", n_devs, acpi_mcfg_base ? "ECAM via ACPI MCFG" : "legacy ports 0xCF8");
    for (int i = 0; i < n_devs; i++) {
        pci_dev_t *d = &devs[i];
        kprintf("  %02x:%02x.%x %04x:%04x class %02x.%02x.%02x %s", d->bus, d->dev, d->fn, d->vendor_id, d->device_id,
                d->class_code, d->subclass, d->prog_if, class_name(d->class_code, d->subclass));
        for (int b = 0; b < 6; b++)
            if (d->bar[b]) kprintf(" BAR%d=%s%llx/%llx", b, (d->bar_flags[b] & PCI_BAR_IO) ? "io:" : "", d->bar[b], d->bar_size[b]);
        kprintf("\n");
    }
}
