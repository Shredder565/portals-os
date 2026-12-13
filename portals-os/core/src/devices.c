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

int irq_register_pci(pci_dev_t *d, irq_handler_t h, void *ctx)
{
    if (pci_find_cap(d, 0x05)) {
        int v = irq_alloc_vector();
        if (v >= 0 && irq_register(v, h, ctx) == 0 && pci_enable_msi(d, v) == 0) return v;
    }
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
#define MAX_BLOCKDEV 16
#define MAX_FS 8
static blockdev_t *bdevs[MAX_BLOCKDEV];
static int n_bdevs;
static const filesystem_t *fses[MAX_FS];
static int n_fses;
static volume_t volumes[26];
static u8 bdev_mounted[MAX_BLOCKDEV];
static int automount_done;

int blockdev_register(blockdev_t *bd)
{
    if (n_bdevs >= MAX_BLOCKDEV) return -1;
    bdevs[n_bdevs] = bd;
    kprintf("[portals] block device %s: %llu sectors of %u bytes\n", bd->name, bd->sectors, bd->sector_size);
    int i = n_bdevs++;
    if (automount_done) fs_automount();
    return i;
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

void fs_automount(void)
{
    automount_done = 1;
    /* pass 0: the partition we booted from (C:), pass 1: everything else */
    for (int pass = 0; pass < 2; pass++)
    for (int b = 0; b < n_bdevs; b++) {
        if (bdev_mounted[b]) continue;
        int boot_dev = blk_is_boot && blk_is_boot(bdevs[b]);
        if (pass == 0 && !boot_dev) continue;
        for (int f = 0; f < n_fses; f++) {
            void *vol = NULL;
            if (!fses[f]->mount || fses[f]->mount(bdevs[b], 0, &vol) != 0) continue;
            int letter = 2;                                  /* C: */
            while (letter < 26 && volumes[letter].fs) letter++;
            if (letter >= 26) return;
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

void input_push(const input_event_t *ev)
{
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
