/*
 * vmsvga.c - VMware SVGA II: QEMU "-vga vmware", VMware products and
 * VirtualBox "VMSVGA" (PCI 15AD:0405).
 *
 * Registers are reached through an index/value port pair (BAR0); the
 * framebuffer is in VRAM (BAR1, at FB_OFFSET); commands go through the FIFO
 * (BAR2): a ring of 32-bit words between FIFO_MIN and FIFO_MAX that the
 * device consumes up to NEXT_CMD. We use:
 *   - mode setting: WIDTH / HEIGHT / BITS_PER_PIXEL, then BYTES_PER_LINE and
 *     FB_OFFSET tell where the new framebuffer is;
 *   - SVGA_CMD_UPDATE per damaged rectangle, then SYNC (the device - QEMU in
 *     particular - copies the rectangles to the screen);
 *   - the hardware cursor (SVGA_CAP_CURSOR): DEFINE_CURSOR with a 1-bit AND
 *     mask and a 32-bit image, moved with the CURSOR_X/Y/ON registers.
 * No 3D, no GMRs, no screen objects, no IRQ (polled SYNC/BUSY).
 */
#include "gpu.h"

enum {
    R_ID = 0, R_ENABLE, R_WIDTH, R_HEIGHT, R_MAX_WIDTH, R_MAX_HEIGHT, R_DEPTH, R_BPP, R_PSEUDOCOLOR,
    R_RED_MASK, R_GREEN_MASK, R_BLUE_MASK, R_BYTES_PER_LINE, R_FB_START, R_FB_OFFSET, R_VRAM_SIZE, R_FB_SIZE,
    R_CAPABILITIES, R_MEM_START, R_MEM_SIZE, R_CONFIG_DONE, R_SYNC, R_BUSY, R_GUEST_ID, R_CURSOR_ID,
    R_CURSOR_X, R_CURSOR_Y, R_CURSOR_ON,
};
#define SVGA_ID_2 0x90000002u
#define CAP_CURSOR        0x00000020
#define CAP_CURSOR_BYPASS_2 0x00000080
#define CAP_ALPHA_CURSOR  0x00000200
#define CAP_EXTENDED_FIFO 0x00008000
#define F_MIN 0
#define F_MAX 1
#define F_NEXT_CMD 2
#define F_STOP 3
#define CMD_UPDATE 1
#define CMD_DEFINE_CURSOR 19

typedef struct {
    display_t d;
    u16 port;
    u64 fb_phys, vram;
    u8 *fb_map;
    volatile u32 *fifo;
    u32 fifo_size, caps;
    spinlock_t lock;
    int cur_shown;
    u32 boot_w, boot_h;
    pm_dev_t pm;
} vmsvga;

static int n_svga;

static u32 rreg(vmsvga *s, u32 i) { outl(s->port, i); return inl((u16)(s->port + 1)); }
static void wreg(vmsvga *s, u32 i, u32 v) { outl(s->port, i); outl((u16)(s->port + 1), v); }

static void sync_wait(vmsvga *s)
{
    wreg(s, R_SYNC, 1);
    u64 t0 = tick_ms();
    while (rreg(s, R_BUSY) && tick_ms() - t0 < 50) cpu_relax();
}

/* room for n words in the FIFO? (lock held) */
static void fifo_reserve(vmsvga *s, u32 words)
{
    volatile u32 *f = s->fifo;
    for (int tries = 0; tries < 3; tries++) {
        u32 min = f[F_MIN], max = f[F_MAX], next = f[F_NEXT_CMD], stop = f[F_STOP];
        u32 used = next >= stop ? next - stop : (max - min) - (stop - next);
        if (used + words * 4 + 4 < max - min) return;
        sync_wait(s);                                    /* let the device catch up */
    }
}

static void fifo_put(vmsvga *s, u32 v)
{
    volatile u32 *f = s->fifo;
    u32 next = f[F_NEXT_CMD];
    f[next / 4] = v;
    next += 4;
    if (next >= f[F_MAX]) next = f[F_MIN];
    mb();
    f[F_NEXT_CMD] = next;
}

static int vs_get_modes(display_t *d, display_mode_t *out, int max)
{
    vmsvga *s = d->priv;
    return gpu_build_modes(NULL, 0, d->max_width, d->max_height, s->vram, s->boot_w << 16 | s->boot_h, &d->mode, out, max);
}

static void read_fb(vmsvga *s)
{
    display_t *d = &s->d;
    u32 w = rreg(s, R_WIDTH), h = rreg(s, R_HEIGHT), bpl = rreg(s, R_BYTES_PER_LINE), off = rreg(s, R_FB_OFFSET);
    d->mode.width = (u16)w; d->mode.height = (u16)h; d->mode.refresh = 60; d->mode.flags = DMODE_CURRENT;
    d->fb.phys = s->fb_phys + off;
    d->fb.base = s->fb_map + off;
    d->fb.width = w; d->fb.height = h; d->fb.stride = bpl / 4;
    d->fb.rshift = 16; d->fb.gshift = 8; d->fb.bshift = 0;
}

static int vs_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    vmsvga *s = d->priv;
    (void)refresh;
    if (w < 320 || h < 200 || w > d->max_width || h > d->max_height || (u64)w * h * 4 > s->vram) return -1;
    spin_lock(&s->lock);
    sync_wait(s);
    wreg(s, R_WIDTH, w);
    wreg(s, R_HEIGHT, h);
    wreg(s, R_BPP, 32);
    wreg(s, R_ENABLE, 1);
    int ok = rreg(s, R_WIDTH) == w && rreg(s, R_HEIGHT) == h;
    read_fb(s);
    /* clear the new framebuffer and show it whole */
    for (u32 y = 0; y < d->fb.height; y++) memset((u8 *)d->fb.base + (u64)y * d->fb.stride * 4, 0, (size_t)d->fb.width * 4);
    fifo_reserve(s, 5);
    fifo_put(s, CMD_UPDATE); fifo_put(s, 0); fifo_put(s, 0); fifo_put(s, d->fb.width); fifo_put(s, d->fb.height);
    sync_wait(s);
    spin_unlock(&s->lock);
    return ok ? 0 : -1;
}

static void vs_present(display_t *d, const display_rect_t *r, int n)
{
    vmsvga *s = d->priv;
    spin_lock(&s->lock);
    u64 px = 0;
    for (int i = 0; i < n; i++) {
        int x0 = r[i].x < 0 ? 0 : r[i].x, y0 = r[i].y < 0 ? 0 : r[i].y;
        int x1 = r[i].x + r[i].w, y1 = r[i].y + r[i].h;
        if (x1 > (int)d->fb.width) x1 = (int)d->fb.width;
        if (y1 > (int)d->fb.height) y1 = (int)d->fb.height;
        if (x1 <= x0 || y1 <= y0) continue;
        fifo_reserve(s, 5);
        fifo_put(s, CMD_UPDATE); fifo_put(s, (u32)x0); fifo_put(s, (u32)y0); fifo_put(s, (u32)(x1 - x0)); fifo_put(s, (u32)(y1 - y0));
        px += (u64)(x1 - x0) * (y1 - y0);
    }
    sync_wait(s);
    spin_unlock(&s->lock);
    d->frames++;
    d->present_pixels += px;
    kevent_set(&d->frame_done);
}

static int vs_cursor_image(display_t *d, const u32 *argb, int w, int h, int hotx, int hoty)
{
    vmsvga *s = d->priv;
    spin_lock(&s->lock);
    if (!argb) {
        wreg(s, R_CURSOR_ID, 1);
        wreg(s, R_CURSOR_ON, 0);
        s->cur_shown = 0;
        spin_unlock(&s->lock);
        return 0;
    }
    if (w < 1 || h < 1 || w > 64 || h > 64) { spin_unlock(&s->lock); return -1; }
    /* AND mask: 1 bit per pixel, 1 = transparent, MSB first; then the image, 32 bits per pixel.
     * The width is padded to 32 so a mask row is exactly one word (QEMU reads the
     * mask with (width + 7) / 8 bytes per row, VMware with 32-bit padded rows). */
    int pw = (w + 31) & ~31;
    u32 mwords = (u32)(pw / 32) * (u32)h;
    fifo_reserve(s, 8 + mwords + (u32)(pw * h));
    fifo_put(s, CMD_DEFINE_CURSOR);
    fifo_put(s, 1); fifo_put(s, (u32)hotx); fifo_put(s, (u32)hoty); fifo_put(s, (u32)pw); fifo_put(s, (u32)h);
    fifo_put(s, 1); fifo_put(s, 32);
    for (int y = 0; y < h; y++)
        for (int x0 = 0; x0 < pw; x0 += 32) {
            u32 bits = 0;
            for (int b = 0; b < 32; b++) {
                int x = x0 + b;
                if (x >= w || (argb[y * w + x] >> 24) < 128) bits |= 0x80000000u >> b;
            }
            fifo_put(s, __builtin_bswap32(bits));       /* the device reads the mask as a byte stream */
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < pw; x++) fifo_put(s, x >= w || (argb[y * w + x] >> 24) < 128 ? 0 : argb[y * w + x] & 0xFFFFFF);
    sync_wait(s);
    wreg(s, R_CURSOR_ID, 1);
    wreg(s, R_CURSOR_ON, 1);
    s->cur_shown = 1;
    spin_unlock(&s->lock);
    return 0;
}

static void vs_cursor_move(display_t *d, int x, int y)
{
    vmsvga *s = d->priv;
    spin_lock(&s->lock);
    wreg(s, R_CURSOR_ID, 1);
    wreg(s, R_CURSOR_X, (u32)x);
    wreg(s, R_CURSOR_Y, (u32)y);
    wreg(s, R_CURSOR_ON, s->cur_shown);
    spin_unlock(&s->lock);
}

/* FIFO: registers first, then the ring */
static void fifo_init(vmsvga *s)
{
    u32 min = (s->caps & CAP_EXTENDED_FIFO) ? 293 * 4 : 4 * 4;
    s->fifo[F_MIN] = min;
    s->fifo[F_MAX] = s->fifo_size;
    s->fifo[F_NEXT_CMD] = min;
    s->fifo[F_STOP] = min;
    mb();
    wreg(s, R_GUEST_ID, 0x5010);                           /* "other 64-bit" */
    wreg(s, R_CONFIG_DONE, 1);
}

/* S3 (kapi.h). The framebuffer must be where and as it was (console, desktop). */
static int vs_pm_resume(void *ctx)
{
    vmsvga *s = ctx;
    display_t *d = &s->d;
    fb_info_t was = d->fb;
    wreg(s, R_ID, SVGA_ID_2);
    if (rreg(s, R_ID) != SVGA_ID_2) return -1;
    fifo_init(s);
    if (!was.width) return 0;
    if (vs_set_mode(d, was.width, was.height, 0)) return -1;
    if (d->fb.base == was.base && d->fb.stride == was.stride) return 0;
    klog("gpu", "%s: the framebuffer moved during S3\n", d->name);
    display_event(d, DISPLAY_EV_MODE);
    return -1;
}

static int vs_probe(pci_dev_t *pci)
{
    if (pci->vendor_id != 0x15AD || pci->device_id != 0x0405) return -1;
    if (!(pci->bar_flags[0] & PCI_BAR_IO) || !pci->bar[1] || !pci->bar[2]) return -1;
    vmsvga *s = kzalloc(sizeof *s);
    if (!s) return -1;
    pci_enable(pci, 1);
    s->port = (u16)pci->bar[0];
    wreg(s, R_ID, SVGA_ID_2);
    if (rreg(s, R_ID) != SVGA_ID_2) { klog("gpu", "vmsvga: SVGA II not supported by the device\n"); kfree(s); return -1; }
    s->fb_phys = rreg(s, R_FB_START);
    if (!s->fb_phys) s->fb_phys = pci->bar[1];
    s->vram = rreg(s, R_VRAM_SIZE);
    if (!s->vram || s->vram > pci->bar_size[1]) s->vram = pci->bar_size[1];
    s->fifo_size = rreg(s, R_MEM_SIZE);
    u64 fifo_phys = rreg(s, R_MEM_START);
    if (!fifo_phys) fifo_phys = pci->bar[2];
    if (!s->fifo_size || s->fifo_size > pci->bar_size[2]) s->fifo_size = (u32)pci->bar_size[2];
    s->caps = rreg(s, R_CAPABILITIES);
    s->fb_map = map_mmio_wc(s->fb_phys, s->vram);
    s->fifo = map_mmio(fifo_phys, s->fifo_size);
    if (!s->fb_map || !s->fifo) { kfree(s); return -1; }
    fifo_init(s);

    display_t *d = &s->d;
    fmt_snprintf(d->name, sizeof d->name, "vmsvga%d", n_svga++);
    d->desc = "VMware SVGA II (FIFO)";
    d->caps = DCAP_MODESET | DCAP_PRESENT | ((s->caps & CAP_CURSOR) ? DCAP_CURSOR : 0);
    d->connected = 1;
    d->max_width = rreg(s, R_MAX_WIDTH);
    d->max_height = rreg(s, R_MAX_HEIGHT);
    if (d->max_width > 4096) d->max_width = 4096;
    if (d->max_height > 4096) d->max_height = 4096;
    d->vram_size = s->vram;
    d->priv = s;
    d->get_modes = vs_get_modes;
    d->set_mode = vs_set_mode;
    d->present = vs_present;
    if (s->caps & CAP_CURSOR) { d->cursor_image = vs_cursor_image; d->cursor_move = vs_cursor_move; }
    kevent_init(&d->frame_done, 0, 0);
    const fb_info_t *f = fb_get();
    if (f && f->phys >= s->fb_phys && f->phys < s->fb_phys + s->vram) d->boot_display = 1;
    if (rreg(s, R_ENABLE)) read_fb(s);
    else if (d->boot_display) {               /* the firmware set the mode through the VGA/VBE side */
        d->fb = *f;
        d->fb.base = s->fb_map + (f->phys - s->fb_phys);
        d->mode.width = (u16)f->width; d->mode.height = (u16)f->height; d->mode.refresh = 60; d->mode.flags = DMODE_CURRENT;
    }
    s->boot_w = d->mode.width; s->boot_h = d->mode.height;
    pci->driver_data = s;
    klog("gpu", "%s: %s, PCI %02x:%02x.%x, ports %x, VRAM %llu KB, FIFO %u KB, caps %x%s, now %ux%u, largest %ux%u%s\n",
         d->name, d->desc, pci->bus, pci->dev, pci->fn, s->port, s->vram >> 10, s->fifo_size >> 10, s->caps,
         (s->caps & CAP_CURSOR) ? " (hardware cursor)" : "", d->mode.width, d->mode.height, d->max_width, d->max_height,
         d->boot_display ? ", firmware framebuffer" : "");
    s->pm = (pm_dev_t){ .name = d->name, .pci = pci, .order = PM_DISPLAY, .resume = vs_pm_resume, .ctx = s };
    pm_register(&s->pm);
    display_register(d);
    gpu_log_modes(d);
    return 0;
}

static driver_t vmsvga_driver = { "vmware-svga", NULL, vs_probe };
KAPI_DRIVER(vmsvga_driver);
