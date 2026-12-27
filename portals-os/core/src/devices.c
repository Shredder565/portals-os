/*
 * devices.c - the plug-in points of kapi.h: interrupt handler registration,
 * the driver table, block devices, file systems, the input event queue,
 * framebuffer access and klog.
 */
#include "core.h"

/* ---- logging ---------------------------------------------------------------------- */
void klog(const char *subsystem, const char *fmt, ...)
{
    char buf[256];
    int n = fmt_snprintf(buf, sizeof buf, "[%s] ", subsystem);
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    con_puts(buf);
}

/* ---- interrupts ---------------------------------------------------------------------- */
#define MAX_SHARED 4
static struct { irq_handler_t fn; void *ctx; } handlers[256][MAX_SHARED];
static u8 vec_used[256];
static spinlock_t irq_lock = SPINLOCK_INIT;

int irq_alloc_vector(void)
{
    u64 f = spin_lock_irqsave(&irq_lock);
    int r = -1;
    for (int v = VEC_DYN_FIRST; v <= VEC_DYN_LAST; v++) if (!vec_used[v]) { vec_used[v] = 1; r = v; break; }
    spin_unlock_irqrestore(&irq_lock, f);
    return r;
}

int irq_register(int vector, irq_handler_t h, void *ctx)
{
    if (vector < 0x20 || vector > 0xFE || !h) return -1;
    u64 f = spin_lock_irqsave(&irq_lock);
    int r = -1;
    for (int i = 0; i < MAX_SHARED; i++)
        if (!handlers[vector][i].fn) { handlers[vector][i].ctx = ctx; handlers[vector][i].fn = h; vec_used[vector] = 1; r = 0; break; }
    spin_unlock_irqrestore(&irq_lock, f);
    return r;
}

int irq_has_handler(int v) { return handlers[v][0].fn != NULL; }

void irq_dispatch(int v)
{
    for (int i = 0; i < MAX_SHARED && handlers[v][i].fn; i++) handlers[v][i].fn(v, handlers[v][i].ctx);
}

/* one vector per GSI, so devices sharing a line share the vector */
static u8 gsi_vector[256];

int irq_register_gsi(u32 gsi, int level, int active_low, irq_handler_t h, void *ctx)
{
    if (gsi >= 256 || !acpi_ioapic_base) return -1;
    int v = gsi_vector[gsi];
    if (!v) {
        v = irq_alloc_vector();
        if (v < 0) return -1;
        gsi_vector[gsi] = (u8)v;
    }
    if (irq_register(v, h, ctx) < 0) return -1;
    ioapic_route_gsi(gsi, (u8)v, level, active_low);
    return v;
}

int irq_register_isa(int isa_irq, irq_handler_t h, void *ctx)
{
    int low, level;
    u32 gsi = acpi_isa_irq((u32)isa_irq, &low, &level);
    return irq_register_gsi(gsi, level, low, h, ctx);
}

int acpi_pci_irq(pci_dev_t *d, u32 *gsi, int *level, int *active_low) __attribute__((weak));

int irq_register_pci(pci_dev_t *d, irq_handler_t h, void *ctx)
{
    if (pci_find_cap(d, 0x05)) {
        int v = irq_alloc_vector();
        if (v >= 0 && irq_register(v, h, ctx) == 0 && pci_enable_msi(d, v) == 0) return v;
    }
    /* The ACPI driver's answer from the bridge's _PRT (drivers/acpi/acpi.c), when it is there. */
    u32 gsi; int level, low;
    if (acpi_pci_irq && acpi_pci_irq(d, &gsi, &level, &low) == 0) return irq_register_gsi(gsi, level, low, h, ctx);
    if (!d->irq_pin || d->irq_line == 0xFF || !d->irq_line) return -1;
    /* Without an AML interpreter we trust the firmware's interrupt line
     * register (QEMU and most PCs fill it in for the I/O APIC numbering). */
    return irq_register_gsi(d->irq_line, 1, 1, h, ctx);
}

/* ---- drivers ---------------------------------------------------------------------------- */
__attribute__((used, section(".kdrv$a"))) static driver_t *const kdrv_start = NULL;
__attribute__((used, section(".kdrv$z"))) static driver_t *const kdrv_end = NULL;

void drivers_init(void)
{
    int n = 0;
    driver_t *const *first = &kdrv_start + 1, *const *last = &kdrv_end;
    __asm__("" : "+r"(first), "+r"(last));               /* the linker placed them in order */
    for (driver_t *const *d = first; d < last; d++) {
        if (!*d) continue;
        n++;
        if ((*d)->init) {
            int r = (*d)->init();
            if (r) kprintf("[portals] driver %s: init returned %d\n", (*d)->name, r);
        }
    }
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *pd = pci_get(i);
        for (driver_t *const *d = first; d < last && !pd->driver; d++)
            if (*d && (*d)->probe && (*d)->probe(pd) == 0) {
                pd->driver = *d;
                kprintf("[portals] driver %s owns PCI %02x:%02x.%x\n", (*d)->name, pd->bus, pd->dev, pd->fn);
            }
    }
    kprintf("[portals] drivers: %d registered\n", n);
}

/* ---- block devices and file systems --------------------------------------------------- */
#define MAX_BLOCKDEV 64
#define MAX_FS 8
static blockdev_t *bdevs[MAX_BLOCKDEV];
static int n_bdevs;
static const filesystem_t *fses[MAX_FS];
static int n_fses;
static volume_t volumes[26];
static u8 bdev_mounted[MAX_BLOCKDEV], bdev_removed[MAX_BLOCKDEV];
static int automount_done;

int blockdev_register(blockdev_t *bd)
{
    int i = 0;
    while (i < n_bdevs && !bdev_removed[i]) i++;           /* reuse the slot of a removed device */
    if (i == n_bdevs && n_bdevs >= MAX_BLOCKDEV) return -1;
    bdevs[i] = bd; bdev_mounted[i] = 0; bdev_removed[i] = 0;
    if (i == n_bdevs) n_bdevs++;
    kprintf("[portals] block device %s: %llu sectors of %u bytes\n", bd->name, bd->sectors, bd->sector_size);
    if (automount_done) fs_automount();
    return i;
}

/* Hot-unplug (kapi.h): drop the drive letter; the slot is free again. */
void blockdev_remove(blockdev_t *bd)
{
    for (int l = 0; l < 26; l++)
        if (volumes[l].fs && volumes[l].bd == bd) {
            kprintf("[portals] %c: removed (%s is gone)\n", 'A' + l, bd->name);
            memset(&volumes[l], 0, sizeof volumes[l]);
        }
    for (int b = 0; b < n_bdevs; b++) if (bdevs[b] == bd) { bdev_removed[b] = 1; bdev_mounted[b] = 1; }
}
int blockdev_count(void) { return n_bdevs; }
blockdev_t *blockdev_get(int i) { return i >= 0 && i < n_bdevs ? bdevs[i] : NULL; }
blockdev_t *blockdev_find(const char *name)
{
    for (int i = 0; i < n_bdevs; i++) if (!strcmp(bdevs[i]->name, name)) return bdevs[i];
    return NULL;
}

int fs_register(const filesystem_t *fs)
{
    if (n_fses >= MAX_FS) return -1;
    fses[n_fses++] = fs;
    if (automount_done) fs_automount();
    return 0;
}

u8  storage_boot_guid[16];      /* filled by boot.c; read by drivers/storage */
int storage_boot_guid_valid;
int blk_is_boot(blockdev_t *bd) __attribute__((weak));   /* drivers/storage */

int storage_root_wanted;        /* an installed Portals (boot.c, CORE.CFG): C: is that partition and nothing else */

static int one_apps(const fs_dirent_t *e, void *ctx) { (void)e; *(int *)ctx = 1; return 1; }
/* C: is where Portals writes its registry and the users' files, so it must be a Portals volume. The partition we were
 * started from is one; if the firmware did not say which that is (started from a CD, or from an MBR stick), one
 * with \PORTALS\APPS. Never "the first disk there is": that may be somebody's Windows. */
int live_is_disk(blockdev_t *bd) __attribute__((weak));     /* drivers/setup/live.c */
static int may_be_c(const filesystem_t *fs, void *vol, int boot_dev, blockdev_t *bd)
{
    if (boot.live) return live_is_disk && live_is_disk(bd);
    if (boot_dev) return 1;
    if (storage_root_wanted || storage_boot_guid_valid) return 0;
    int any = 0;
    return fs->readdir && fs->readdir(vol, "PORTALS\\APPS", one_apps, &any) == 0 && any;
}

static void mount_all(void)
{
    /* pass 0: the partition we booted from (C:), pass 1: everything else */
    for (int pass = 0; pass < 2; pass++)
    for (int b = 0; b < n_bdevs; b++) {
        if (bdev_mounted[b]) continue;
        int boot_dev = blk_is_boot && blk_is_boot(bdevs[b]);
        if (pass == 0 && !boot_dev) continue;
        for (int f = 0; f < n_fses; f++) {
            void *vol = NULL;
            if (!fses[f]->mount || fses[f]->mount(bdevs[b], 0, &vol) != 0) continue;
            int letter = volumes[2].fs || may_be_c(fses[f], vol, boot_dev, bdevs[b]) ? 2 : 3;      /* C: */
            while (letter < 26 && volumes[letter].fs) letter++;
            if (letter >= 26) break;
            volumes[letter].letter = (char)('A' + letter);
            volumes[letter].fs = fses[f];
            volumes[letter].vol = vol;
            volumes[letter].bd = bdevs[b];
            bdev_mounted[b] = 1;
            kprintf("[portals] %c: is %s on %s\n", 'A' + letter, fses[f]->name, bdevs[b]->name);
            break;
        }
    }
}
/* One at a time (the USB thread, setup, start-up). A mount can register partitions (a USB disk's), which calls this again. */
void fs_automount(void)
{
    static volatile u32 busy, owner, again;
    automount_done = 1;
    if (busy && owner == current_tid()) { again = 1; return; }
    while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) sleep_ms(1);
    owner = current_tid();
    do { again = 0; mount_all(); } while (again);
    owner = 0;
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

volume_t *fs_volume(char letter)
{
    int i = (letter | 0x20) - 'a';
    return (i >= 0 && i < 26 && volumes[i].fs) ? &volumes[i] : NULL;
}

/* ---- input events ------------------------------------------------------------------------ */
#define INQ 256
static input_event_t evq[INQ];
static u32 ev_head, ev_tail;
static spinlock_t ev_lock = SPINLOCK_INIT;
static kevent_t ev_ready;
static int ev_init;

void (*volatile input_activity_hook)(void);      /* drivers/acpi/power_sys.c: user activity ends standby */
void (*volatile input_tap_hook)(const input_event_t *e);     /* drivers/input/gamepad_sys.c: raw input */

/* win32/nls/kernel/kbd.c: puts in the virtual key and the character of the active keyboard layout; 1 = a left Ctrl key goes before this key (AltGr) */
int (*volatile input_layout_hook)(input_event_t *e);
static void push_event(const input_event_t *ev);
void input_push(const input_event_t *ev)
{
    if (ev->type != INPUT_KEY || (ev->mods & KMOD_INJECTED)) { push_event(ev); return; }
    input_event_t e = *ev;
    if (input_layout_hook && input_layout_hook(&e)) { input_event_t c = e; c.vk = 0xA2; c.scancode = 0x1D; c.ch = 0; push_event(&c); }
    push_event(&e);
    if (!e.pressed || con_screen_released()) return;           /* the text console types too, unless the desktop has the keyboard */
    if ((e.mods & KMOD_CTRL) && !(e.mods & KMOD_ALT) && e.vk >= 'A' && e.vk <= 'Z') { con_input_push((u8)(e.vk - 'A' + 1)); return; }
    u32 two[2] = { e.ch, (u32)e.dx };
    for (int i = 0; i < 2; i++) {
        u32 c = two[i];
        if (c && c < 0x80) con_input_push((u8)c);
        else if (c && c < 0x800) { con_input_push((u8)(0xC0 | c >> 6)); con_input_push((u8)(0x80 | (c & 63))); }
        else if (c && c < 0x10000) { con_input_push((u8)(0xE0 | c >> 12)); con_input_push((u8)(0x80 | (c >> 6 & 63))); con_input_push((u8)(0x80 | (c & 63))); }
    }
}
static void push_event(const input_event_t *ev)
{
    if (input_activity_hook) input_activity_hook();
    if (input_tap_hook) input_tap_hook(ev);
    if (!ev_init) { kevent_init(&ev_ready, 0, 0); ev_init = 1; }
    u64 f = spin_lock_irqsave(&ev_lock);
    if (ev_head - ev_tail >= INQ) ev_tail++;                /* full: drop the oldest */
    evq[ev_head++ % INQ] = *ev;
    if (!evq[(ev_head - 1) % INQ].time_ms) evq[(ev_head - 1) % INQ].time_ms = tick_ms();
    spin_unlock_irqrestore(&ev_lock, f);
    kevent_set(&ev_ready);
}

int input_poll(input_event_t *ev)
{
    u64 f = spin_lock_irqsave(&ev_lock);
    int r = 0;
    if (ev_tail != ev_head) { *ev = evq[ev_tail++ % INQ]; r = 1; }
    spin_unlock_irqrestore(&ev_lock, f);
    return r;
}

int input_wait(input_event_t *ev, u64 timeout_ms)
{
    if (!ev_init) { kevent_init(&ev_ready, 0, 0); ev_init = 1; }
    u64 end = timeout_ms == KWAIT_INFINITE ? 0 : tick_ms() + timeout_ms;
    for (;;) {
        if (input_poll(ev)) return 1;
        u64 left = KWAIT_INFINITE;
        if (end) { u64 now = tick_ms(); if (now >= end) return 0; left = end - now; }
        if (kevent_wait(&ev_ready, left) < 0) return 0;
    }
}

void input_key_event(u16 scancode, u16 vk, u32 ch, int pressed, u8 mods)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_KEY; e.pressed = (u8)pressed; e.vk = vk; e.scancode = scancode; e.ch = ch; e.mods = mods;
    input_push(&e);
}

/* ---- framebuffer -------------------------------------------------------------------------- */
static fb_info_t fbi;
const fb_info_t *fb_get(void)
{
    if (!boot.fb_base) return NULL;
    if (!fbi.base) {
        fbi.phys = boot.fb_base;
        fbi.base = phys_to_virt(boot.fb_base);
        if (boot.fb_base + boot.fb_size > user_min) fbi.base = map_mmio_wc(boot.fb_base, boot.fb_size);
        fbi.width = boot.fb_width; fbi.height = boot.fb_height; fbi.stride = boot.fb_stride;
        fbi.rshift = boot.fb_rshift; fbi.gshift = boot.fb_gshift; fbi.bshift = boot.fb_bshift;
    }
    return &fbi;
}

/* ---- displays (kapi.h "displays") ------------------------------------------------------- */
/* The registry of screens. Drivers (core/drivers/gpu/) register theirs; the
 * firmware's GOP framebuffer is always there as "gop0" (one mode, no
 * acceleration). When the machine had no linear framebuffer at boot
 * (virtio-gpu alone: the firmware offers it as "Blt only") the first
 * display that registers with a mode becomes the text console's screen. */
#define MAX_DISPLAYS 8
static display_t *displays[MAX_DISPLAYS];
static int n_displays;
static void (*display_listeners[8])(display_t *d, int ev);
static int n_display_listeners;
static spinlock_t display_lock = SPINLOCK_INIT;
static display_t gop_display;
static display_t *console_display;
extern void (*con_present_hook)(int y0, int y1);

static int gop_get_modes(display_t *d, display_mode_t *out, int max)
{
    if (max < 1 || !d->mode.width) return 0;
    out[0] = d->mode;
    out[0].flags = DMODE_CURRENT | DMODE_PREFERRED;
    return 1;
}
static int gop_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    (void)refresh;
    return (w == d->mode.width && h == d->mode.height) ? 0 : -1;   /* the firmware's mode only */
}

static display_t *gop_get(void)
{
    if (gop_display.mode.width) return &gop_display;
    if (console_display) return NULL;                 /* boot.fb_* now belongs to a driver's display */
    const fb_info_t *f = fb_get();
    if (!f) return NULL;
    display_t *d = &gop_display;
    strcpy(d->name, "gop0");
    d->desc = "UEFI GOP framebuffer (firmware mode, no mode changes)";
    d->connected = 1;
    d->fb = *f;
    d->mode.width = (u16)f->width; d->mode.height = (u16)f->height; d->mode.refresh = 60;
    d->mode.flags = DMODE_CURRENT | DMODE_PREFERRED;
    d->max_width = f->width; d->max_height = f->height;
    d->boot_display = 1;
    d->get_modes = gop_get_modes;
    d->set_mode = gop_set_mode;
    kevent_init(&d->frame_done, 0, 0);
    return d;
}

static void console_present(int y0, int y1)
{
    display_t *d = console_display;
    if (!d || !d->present || y1 <= y0) return;
    display_rect_t r = { 0, y0, (int)d->fb.width, y1 - y0 };
    if (r.y + r.h > (int)d->fb.height) r.h = (int)d->fb.height - r.y;
    if (r.h > 0) d->present(d, &r, 1);
}

int display_register(display_t *d)
{
    u64 f = spin_lock_irqsave(&display_lock);
    if (n_displays == MAX_DISPLAYS) { spin_unlock_irqrestore(&display_lock, f); return -1; }
    int i = n_displays++;
    displays[i] = d;
    spin_unlock_irqrestore(&display_lock, f);
    if (!d->frame_done.type) kevent_init(&d->frame_done, 0, 0);
    /* no firmware framebuffer: the first display with a mode in RAM below 4 GB becomes the console's */
    if (!boot.fb_base && !console_display && d->mode.width && d->fb.phys && d->fb.phys < 0x100000000ull &&
        d->fb.rshift == 16 && d->fb.gshift == 8 && d->fb.bshift == 0) {
        console_display = d;
        d->boot_display = 1;
        boot.fb_base = d->fb.phys;
        boot.fb_size = (u64)d->fb.stride * d->fb.height * 4;
        boot.fb_width = d->fb.width; boot.fb_height = d->fb.height; boot.fb_stride = d->fb.stride;
        boot.fb_rshift = 16; boot.fb_gshift = 8; boot.fb_bshift = 0;
        if (d->caps & DCAP_PRESENT) con_present_hook = console_present;
        fb_init();
        kprintf("[portals] console now on %s (%ux%u)\n", d->name, d->fb.width, d->fb.height);
    }
    return i;
}

int display_count(void) { return n_displays + (gop_get() ? 1 : 0); }

display_t *display_get(int index)
{
    if (index >= 0 && index < n_displays) return displays[index];
    if (index == n_displays) return gop_get();
    return NULL;
}

display_t *display_primary(void)
{
    for (int i = 0; i < n_displays; i++) if (displays[i]->boot_display) return displays[i];
    if (n_displays) return displays[0];
    return gop_get();
}

int display_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    if (!d || !d->set_mode) return -1;
    int r = d->set_mode(d, w, h, refresh);
    if (r == 0) display_event(d, DISPLAY_EV_MODE);
    return r;
}

void display_event(display_t *d, int ev)
{
    if (ev == DISPLAY_EV_FRAME) kevent_set(&d->frame_done);
    for (int i = 0; i < n_display_listeners; i++) display_listeners[i](d, ev);
}

int display_listen(void (*fn)(display_t *d, int ev))
{
    u64 f = spin_lock_irqsave(&display_lock);
    int r = -1;
    if (n_display_listeners < 8) { display_listeners[n_display_listeners++] = fn; r = 0; }
    spin_unlock_irqrestore(&display_lock, f);
    return r;
}
