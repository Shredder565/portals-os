/*
 * acpi_pci.c - PCI interrupt routing from the namespace.
 *
 * Every PCI root bridge (PNP0A03 / PNP0A08), and bridges that have one, carry
 * a _PRT: packages { address (device << 16 | 0xFFFF), pin (0 = INTA),
 * source, source index }. Source 0 means "source index is the global system
 * interrupt"; otherwise it names an interrupt link device (PNP0C0F) whose
 * _CRS says which interrupt the link is wired to right now. A device on a
 * bus without a _PRT is routed through its parent bridge with the standard
 * swizzle (pin' = (pin + device) mod 4). _PRT is evaluated after \_PIC(1)
 * (I/O APIC mode), like Windows does.
 */
#include "aml_int.h"
#include "acpi.h"

#define MAX_PRT 16
static struct { u16 seg; u8 bus; aml_node *dev; aml_obj *prt; } prts[MAX_PRT];
static int n_prt;
static struct { u16 seg; u8 bbn; aml_node *dev; } roots[8];
static int n_roots;

static int is_root(aml_node *n) { return aml_find(n, "_HID") && (aml_match_id(n, "PNP0A03") || aml_match_id(n, "PNP0A08")); }

static u64 int_of(aml_node *n, const char *name, u64 def)
{
    u64 v;
    if (!aml_find(n, name) || aml_eval_int(n, name, &v) < 0) return def;
    return v;
}

/* bus number below a bridge device node (-1 unknown) */
static int bus_below(aml_node *n, u16 *seg)
{
    if (is_root(n)) { *seg = (u16)int_of(n, "_SEG", 0); return (int)int_of(n, "_BBN", 0); }
    aml_node *p = aml_parent(n);
    while (p && aml_type(p) != AML_DEVICE) p = aml_parent(p);
    if (!p || !aml_find(n, "_ADR")) return -1;
    int pb = bus_below(p, seg);
    if (pb < 0) return -1;
    u64 adr = int_of(n, "_ADR", 0);
    u8 d = (u8)((adr >> 16) & 31), f = (u8)(adr & 7);
    if (((u8)aml_os_pci_read(*seg, (u8)pb, d, f, 0x0E, 8) & 0x7F) != 1) return -1;
    if ((u16)aml_os_pci_read(*seg, (u8)pb, d, f, 0, 16) == 0xFFFF) return -1;
    return (int)(u8)aml_os_pci_read(*seg, (u8)pb, d, f, 0x19, 8);
}

static int scan_cb(aml_node *n, int depth, void *ctx)
{
    (void)depth; (void)ctx;
    if (aml_type(n) != AML_DEVICE) return 0;
    if (is_root(n) && n_roots < 8) {
        roots[n_roots].dev = n; roots[n_roots].seg = (u16)int_of(n, "_SEG", 0); roots[n_roots].bbn = (u8)int_of(n, "_BBN", 0);
        n_roots++;
    }
    if (!aml_find(n, "_PRT") || n_prt >= MAX_PRT) return 0;
    u16 seg = 0;
    int bus = bus_below(n, &seg);
    if (bus < 0) return 0;
    aml_obj *p = NULL;
    if (aml_eval(n, "_PRT", NULL, 0, &p) < 0 || !p) return 0;
    aml_value v; aml_get(p, &v);
    if (v.type != AML_PKG) { aml_unref(p); return 0; }
    prts[n_prt].seg = seg; prts[n_prt].bus = (u8)bus; prts[n_prt].dev = n; prts[n_prt].prt = p;
    n_prt++;
    return 0;
}

void acpi_pci_scan(void)
{
    for (int i = 0; i < n_prt; i++) aml_unref(prts[i].prt);
    n_prt = 0; n_roots = 0;
    aml_walk(NULL, scan_cb, NULL);
}

int acpi_prt_count(void) { return n_prt; }

static int link_irq(aml_node *link, u32 index, u32 *gsi, int *level, int *low)
{
    aml_res r[8];
    int n = aml_crs(link, r, 8);
    u32 seen = 0;
    for (int i = 0; i < n; i++) {
        if (r[i].type != AML_RES_IRQ) continue;
        if (seen++ != index && index != 0) continue;
        if (!r[i].nirq || !r[i].irqs[0]) return -1;          /* the link is disabled */
        *gsi = r[i].irqs[0]; *level = r[i].level; *low = r[i].active_low;
        return 0;
    }
    return -1;
}

int acpi_prt_lookup(u16 seg, u8 bus, u8 dev, u8 pin, u32 *gsi, int *level, int *active_low)
{
    if (pin < 1 || pin > 4) return -1;
    for (int hop = 0; hop < 8; hop++) {
        for (int t = 0; t < n_prt; t++) {
            if (prts[t].seg != seg || prts[t].bus != bus) continue;
            aml_value pv; aml_get(prts[t].prt, &pv);
            for (u32 i = 0; i < pv.len; i++) {
                aml_obj *e = aml_pkg_elem(prts[t].prt, i);
                aml_value ev; aml_get(e, &ev);
                u64 adr, p, idx = 0;
                if (ev.type != AML_PKG || ev.len < 4 || aml_pkg_int(e, 0, &adr) || aml_pkg_int(e, 1, &p)) continue;
                if (((adr >> 16) & 0xFFFF) != dev || p != (u64)(pin - 1)) continue;
                aml_node *link = aml_pkg_elem_node(e, 2);
                aml_pkg_int(e, 3, &idx);
                if (link) return link_irq(link, (u32)idx, gsi, level, active_low);
                *gsi = (u32)idx; *level = 1; *active_low = 1;   /* PCI: level, active low */
                return 0;
            }
            return -1;                                       /* this bus has a _PRT without the device */
        }
        /* no _PRT for this bus: through the bridge above it */
        if (bus == 0) return -1;
        int found = 0;
        for (int b = 0; b < bus && !found; b++)
            for (int d = 0; d < 32 && !found; d++)
                for (int f = 0; f < 8 && !found; f++) {
                    if ((u16)aml_os_pci_read(seg, (u8)b, (u8)d, (u8)f, 0, 16) == 0xFFFF) { if (!f) break; continue; }
                    if (((u8)aml_os_pci_read(seg, (u8)b, (u8)d, (u8)f, 0x0E, 8) & 0x7F) == 1 &&
                        (u8)aml_os_pci_read(seg, (u8)b, (u8)d, (u8)f, 0x19, 8) == bus) {
                        pin = (u8)(((pin - 1 + dev) % 4) + 1);
                        bus = (u8)b; dev = (u8)d;
                        found = 1;
                    }
                }
        if (!found) return -1;
    }
    return -1;
}

static aml_node *find_below(aml_node *n, u16 seg, int nbus, u8 bus, u8 dev, u8 fn, int depth)
{
    if (depth > 6) return NULL;
    for (aml_node *c = aml_child(n, NULL); c; c = aml_child(n, c)) {
        if (aml_type(c) != AML_DEVICE || !aml_find(c, "_ADR")) continue;
        u64 adr = int_of(c, "_ADR", ~0ull);
        u8 d = (u8)((adr >> 16) & 31), f = (u8)(adr & 7);
        if (nbus == bus) { if (d == dev && (f == fn || (adr & 0xFFFF) == 0xFFFF)) return c; continue; }
        if (((u8)aml_os_pci_read(seg, (u8)nbus, d, f, 0x0E, 8) & 0x7F) != 1) continue;
        u8 sec = (u8)aml_os_pci_read(seg, (u8)nbus, d, f, 0x19, 8), sub = (u8)aml_os_pci_read(seg, (u8)nbus, d, f, 0x1A, 8);
        if (sec && sec <= bus && bus <= sub) { aml_node *r = find_below(c, seg, sec, bus, dev, fn, depth + 1); if (r) return r; }
    }
    return NULL;
}

aml_node *acpi_pci_node(u16 seg, u8 bus, u8 dev, u8 fn)
{
    for (int i = 0; i < n_roots; i++) {
        if (roots[i].seg != seg) continue;
        aml_node *r = find_below(roots[i].dev, seg, roots[i].bbn, bus, dev, fn, 0);
        if (r) return r;
    }
    return NULL;
}
