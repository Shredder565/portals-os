/*
 * bochs.c - Bochs/QEMU "std VGA" and VirtualBox VBoxVGA/VBoxSVGA mode
 * setting through the VBE DISPI interface.
 *
 *   QEMU -vga std / -device VGA         PCI 1234:1111, LFB = BAR0, DISPI in
 *                                        the MMIO BAR2 at 0x500 (EDID at 0)
 *   QEMU -device bochs-display          the same without the VGA part
 *   VirtualBox VBoxVGA / VBoxSVGA       PCI 80EE:BEEF, DISPI on ports
 *                                        0x1CE (index) / 0x1CF (data)
 *
 * The adapter scans the linear framebuffer (VRAM) out directly, so there is
 * nothing to present: what the compositor writes is on the glass. Changing
 * the mode reprograms XRES/YRES/BPP/VIRT_WIDTH and re-enables the LFB.
 * There is no hardware cursor, no vblank interrupt and no hot-plug.
 */
#include "gpu.h"

#define DISPI_ID 0
#define DISPI_XRES 1
#define DISPI_YRES 2
#define DISPI_BPP 3
#define DISPI_ENABLE 4
#define DISPI_BANK 5
#define DISPI_VIRT_WIDTH 6
#define DISPI_VIRT_HEIGHT 7
#define DISPI_X_OFFSET 8
#define DISPI_Y_OFFSET 9
#define DISPI_VIDEO_MEMORY_64K 10
#define EN_ENABLED 0x01
#define EN_GETCAPS 0x02
#define EN_LFB 0x40
#define EN_NOCLEARMEM 0x80

typedef struct {
    display_t d;
    pci_dev_t *pci;
    volatile u8 *mmio;                      /* BAR2 (QEMU), NULL: ports 0x1CE/0x1CF */
    u64 lfb_phys, vram;
    u8 *lfb;                                /* VRAM mapped write-combining */
    int vga;                                /* has the legacy VGA part (unblank after a mode set) */
    u8 edid[256];
    int edid_len;
    u16 id;
    u16 saved[10];                          /* the DISPI registers, for S3 */
    pm_dev_t pm;
} bochs;

static int n_bochs;

static u16 rd(bochs *b, int idx)
{
    if (b->mmio) return *(volatile u16 *)(b->mmio + 0x500 + idx * 2);
    outw(0x1CE, (u16)idx);
    return inw(0x1CF);
}
static void wr(bochs *b, int idx, u16 v)
{
    if (b->mmio) { *(volatile u16 *)(b->mmio + 0x500 + idx * 2) = v; return; }
    outw(0x1CE, (u16)idx);
    outw(0x1CF, v);
}

static void unblank(bochs *b)
{
    if (!b->vga) return;
    if (b->mmio) { (void)*(volatile u8 *)(b->mmio + 0x400 + 0x1A); *(volatile u8 *)(b->mmio + 0x400) = 0x20; }
    else { (void)inb(0x3DA); outb(0x3C0, 0x20); }       /* attribute controller: palette address source on */
}

static void read_mode(bochs *b)
{
    display_t *d = &b->d;
    u32 w = rd(b, DISPI_XRES), h = rd(b, DISPI_YRES), vw = rd(b, DISPI_VIRT_WIDTH);
    u32 xo = rd(b, DISPI_X_OFFSET), yo = rd(b, DISPI_Y_OFFSET);
    if (vw < w) vw = w;
    d->mode.width = (u16)w; d->mode.height = (u16)h; d->mode.refresh = 60; d->mode.flags = DMODE_CURRENT;
    d->fb.phys = b->lfb_phys + ((u64)yo * vw + xo) * 4;
    d->fb.base = b->lfb + ((u64)yo * vw + xo) * 4;
    d->fb.width = w; d->fb.height = h; d->fb.stride = vw;
    d->fb.rshift = 16; d->fb.gshift = 8; d->fb.bshift = 0;
}

static int bo_get_modes(display_t *d, display_mode_t *out, int max)
{
    bochs *b = d->priv;
    display_mode_t e[GPU_MAX_MODES];
    int ne = gpu_edid_modes(b->edid, b->edid_len, e, GPU_MAX_MODES);
    return gpu_build_modes(e, ne, d->max_width, d->max_height, b->vram, 0, &d->mode, out, max);
}

static int bo_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    bochs *b = d->priv;
    (void)refresh;                                        /* DISPI has no timing registers */
    if (w < 320 || h < 200 || w > d->max_width || h > d->max_height || (u64)w * h * 4 > b->vram) return -1;
    w &= ~7u;                                             /* keep lines 32-byte aligned */
    wr(b, DISPI_ENABLE, 0);
    wr(b, DISPI_BPP, 32);
    wr(b, DISPI_XRES, (u16)w);
    wr(b, DISPI_YRES, (u16)h);
    wr(b, DISPI_BANK, 0);
    wr(b, DISPI_VIRT_WIDTH, (u16)w);
    wr(b, DISPI_VIRT_HEIGHT, (u16)h);
    wr(b, DISPI_X_OFFSET, 0);
    wr(b, DISPI_Y_OFFSET, 0);
    wr(b, DISPI_ENABLE, EN_ENABLED | EN_LFB);             /* the adapter clears VRAM */
    unblank(b);
    if (rd(b, DISPI_XRES) != w || rd(b, DISPI_YRES) != h || rd(b, DISPI_BPP) != 32) { read_mode(b); return -1; }
    read_mode(b);
    return 0;
}

static int bo_read_edid(display_t *d, u8 *buf, int len)
{
    bochs *b = d->priv;
    int n = b->edid_len < len ? b->edid_len : len;
    memcpy(buf, b->edid, (size_t)n);
    return n;
}

/* S3 (kapi.h): the mode comes back register by register; what was on the
 * screen is drawn again by its owner (power_sys.c: display on). */
static int bo_pm_suspend(void *ctx)
{
    bochs *b = ctx;
    for (int i = DISPI_XRES; i <= DISPI_Y_OFFSET; i++) b->saved[i] = rd(b, i);
    return 0;
}
static int bo_pm_resume(void *ctx)
{
    static const u8 order[] = { DISPI_BPP, DISPI_XRES, DISPI_YRES, DISPI_BANK, DISPI_VIRT_WIDTH, DISPI_VIRT_HEIGHT, DISPI_X_OFFSET, DISPI_Y_OFFSET };
    bochs *b = ctx;
    if (!(b->saved[DISPI_ENABLE] & EN_ENABLED)) return 0;
    wr(b, DISPI_ENABLE, 0);
    for (unsigned i = 0; i < sizeof order; i++) wr(b, order[i], b->saved[order[i]]);
    wr(b, DISPI_ENABLE, EN_ENABLED | EN_LFB | EN_NOCLEARMEM);
    wr(b, DISPI_VIRT_WIDTH, b->saved[DISPI_VIRT_WIDTH]);    /* (enabling resets the virtual size and the offsets) */
    wr(b, DISPI_X_OFFSET, b->saved[DISPI_X_OFFSET]);
    wr(b, DISPI_Y_OFFSET, b->saved[DISPI_Y_OFFSET]);
    unblank(b);
    return rd(b, DISPI_XRES) == b->saved[DISPI_XRES] && rd(b, DISPI_YRES) == b->saved[DISPI_YRES] ? 0 : -1;
}

static int bo_probe(pci_dev_t *pci)
{
    int qemu = pci->vendor_id == 0x1234 && pci->device_id == 0x1111;
    int vbox = pci->vendor_id == 0x80EE && pci->device_id == 0xBEEF;
    if (!qemu && !vbox) return -1;
    bochs *b = kzalloc(sizeof *b);
    if (!b) return -1;
    b->pci = pci;
    b->vga = pci->class_code == 3 && pci->subclass == 0;
    pci_enable(pci, 0);
    /* the VRAM is the largest memory BAR (BAR0 on QEMU and VBoxVGA, BAR1 on VBoxSVGA) */
    int vb = -1;
    for (int i = 0; i < 6; i++)
        if (pci->bar[i] && !(pci->bar_flags[i] & PCI_BAR_IO) && (vb < 0 || pci->bar_size[i] > pci->bar_size[vb])) vb = i;
    if (vb < 0) { kfree(b); return -1; }
    if (qemu && pci->bar[2] && !(pci->bar_flags[2] & PCI_BAR_IO) && vb != 2 && pci->bar_size[2] >= 0x1000)
        b->mmio = pci_map_bar(pci, 2);
    b->id = rd(b, DISPI_ID);
    if (b->id < 0xB0C0 || b->id > 0xB0CF) { klog("gpu", "bochs: no VBE DISPI interface (id %x)\n", b->id); kfree(b); return -1; }
    b->lfb_phys = pci->bar[vb];
    b->vram = (u64)rd(b, DISPI_VIDEO_MEMORY_64K) * 65536;
    if (!b->vram || b->vram > pci->bar_size[vb]) b->vram = pci->bar_size[vb];
    b->lfb = map_mmio_wc(b->lfb_phys, b->vram);
    if (!b->lfb) { kfree(b); return -1; }

    display_t *d = &b->d;
    /* largest mode: GETCAPS makes XRES/YRES read back the maximum */
    u16 en = rd(b, DISPI_ENABLE);
    wr(b, DISPI_ENABLE, EN_GETCAPS);
    u32 mx = rd(b, DISPI_XRES), my = rd(b, DISPI_YRES);
    wr(b, DISPI_ENABLE, (u16)(en | EN_NOCLEARMEM));
    if (en & EN_ENABLED) unblank(b);
    if (mx < 640 || mx > 16384) mx = 2560;
    if (my < 480 || my > 16384) my = 1600;
    d->max_width = mx > 4096 ? 4096 : mx;
    d->max_height = my > 4096 ? 4096 : my;
    if (b->mmio) {                                        /* QEMU: EDID blob at the start of the MMIO BAR */
        for (int i = 0; i < 256; i++) b->edid[i] = *(volatile u8 *)(b->mmio + i);
        display_mode_t e[GPU_MAX_MODES];
        b->edid_len = gpu_edid_modes(b->edid, 256, e, GPU_MAX_MODES) ? (b->edid[0x7E] ? 256 : 128) : 0;
    }
    fmt_snprintf(d->name, sizeof d->name, "bochs%d", n_bochs++);
    d->desc = qemu ? (b->vga ? "QEMU standard VGA (Bochs VBE DISPI)" : "QEMU bochs-display (VBE DISPI)")
                   : "VirtualBox VBoxVGA/VBoxSVGA (VBE DISPI)";
    d->caps = DCAP_MODESET | (b->edid_len ? DCAP_EDID : 0);
    d->connected = 1;
    d->vram_size = b->vram;
    d->priv = b;
    d->get_modes = bo_get_modes;
    d->set_mode = bo_set_mode;
    d->read_edid = b->edid_len ? bo_read_edid : NULL;
    kevent_init(&d->frame_done, 0, 0);
    if (en & EN_ENABLED) read_mode(b);
    const fb_info_t *f = fb_get();
    if (f && f->phys >= b->lfb_phys && f->phys < b->lfb_phys + pci->bar_size[vb]) d->boot_display = 1;
    pci->driver_data = b;
    char mon[16];
    gpu_edid_name(b->edid, b->edid_len, mon, sizeof mon);
    klog("gpu", "%s: %s, PCI %02x:%02x.%x, DISPI id %x via %s, VRAM %llu KB, now %ux%u, largest %ux%u, EDID %s%s%s%s\n", d->name, d->desc,
         pci->bus, pci->dev, pci->fn, b->id, b->mmio ? "MMIO" : "ports 0x1CE/0x1CF", b->vram >> 10, d->mode.width, d->mode.height,
         d->max_width, d->max_height, b->edid_len ? "yes (monitor \"" : "no", mon, b->edid_len ? "\")" : "",
         d->boot_display ? ", firmware framebuffer" : "");
    b->pm = (pm_dev_t){ .name = d->name, .pci = pci, .order = PM_DISPLAY, .suspend = bo_pm_suspend, .resume = bo_pm_resume, .ctx = b };
    pm_register(&b->pm);
    display_register(d);
    gpu_log_modes(d);
    return 0;
}

static driver_t bochs_driver = { "bochs-vga", NULL, bo_probe };
KAPI_DRIVER(bochs_driver);
