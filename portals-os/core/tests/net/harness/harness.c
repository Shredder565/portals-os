/*
 * harness.c - a tiny test kernel for the network code (tests only).
 *
 * Implements the part of core/src/kapi.h that core/net and core/drivers/net
 * use, so the drivers and the stack can boot in QEMU on their own, the same
 * code that links into Portals Core:
 *   - UEFI entry: take 128 MB of memory below 4 GB, leave boot services;
 *   - MSI and MSI-X interrupts (own IDT, local APIC); no I/O APIC, so cards
 *     with only legacy INTx stay polled; no threads (kthread_create fails),
 *     so the stack runs from whoever waits (its fallback mode);
 *   - time from the TSC (calibrated against the PIT);
 *   - COM1 for kprintf and a line-based shell that calls net_shell();
 *   - PCI through ports 0xCF8/0xCFC; memory and MMIO identity-mapped (the
 *     firmware's page tables);
 *   - every KAPI_DRIVER's init(), then probe() for each PCI function.
 * "exit" ends QEMU through the isa-debug-exit device (port 0xF4).
 */
#include "../../../src/kapi.h"
#include "../../../src/efi.h"

int net_shell(const char *cmd, const char *args);

/* ---- C library bits ------------------------------------------------------ */
void *memcpy(void *d, const void *s, size_t n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, size_t n)
{
    u8 *a = d; const u8 *b = s;
    if (a < b) while (n--) *a++ = *b++; else while (n--) a[n] = b[n];
    return d;
}
void *memset(void *d, int c, size_t n) { u8 *a = d; while (n--) *a++ = (u8)c; return d; }
int memcmp(const void *x, const void *y, size_t n)
{
    const u8 *a = x, *b = y;
    for (; n; n--, a++, b++) if (*a != *b) return *a - *b;
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (u8)*a - (u8)*b; }
int strncmp(const char *a, const char *b, size_t n) { for (; n; n--, a++, b++) { if (*a != *b || !*a) return (u8)*a - (u8)*b; } return 0; }
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }
char *strncpy(char *d, const char *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }

/* ---- serial and printf ----------------------------------------------------- */
#define COM1 0x3F8
static void ser_put(char c)
{
    if (c == '\n') ser_put('\r');
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++) ;
    outb(COM1, (u8)c);
}

typedef struct { char *buf; size_t size, len; } out_t;
static void out(out_t *o, char c) { if (o->len + 1 < o->size) o->buf[o->len] = c; o->len++; }

static int vfmt(char *buf, size_t size, const char *f, __builtin_va_list ap)
{
    out_t o = { buf, size, 0 };
    for (; *f; f++) {
        if (*f != '%') { out(&o, *f); continue; }
        f++;
        int left = 0, zero = 0, width = 0, lng = 0;
        if (*f == '-') { left = 1; f++; }
        if (*f == '0') { zero = 1; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        while (*f == 'l') { lng++; f++; }
        char tmp[24], *s = tmp;
        int n = 0;
        if (*f == 's') { s = __builtin_va_arg(ap, char *); if (!s) s = "(null)"; n = (int)strlen(s); }
        else if (*f == 'c') { tmp[0] = (char)__builtin_va_arg(ap, int); n = 1; }
        else if (*f == 'd' || *f == 'u' || *f == 'x' || *f == 'p') {
            unsigned long long v; int neg = 0;
            if (*f == 'p') v = (u64)__builtin_va_arg(ap, void *);
            else if (*f == 'd') { long long x = lng ? __builtin_va_arg(ap, long long) : __builtin_va_arg(ap, int); if (x < 0) { neg = 1; v = (unsigned long long)-x; } else v = (unsigned long long)x; }
            else v = lng ? __builtin_va_arg(ap, unsigned long long) : __builtin_va_arg(ap, unsigned);
            int base = (*f == 'x' || *f == 'p') ? 16 : 10;
            char rev[24]; int k = 0;
            do { rev[k++] = "0123456789abcdef"[v % (unsigned)base]; v /= (unsigned)base; } while (v);
            if (neg) tmp[n++] = '-';
            while (k) tmp[n++] = rev[--k];
        } else if (*f == '%') { tmp[0] = '%'; n = 1; }
        else { out(&o, '%'); out(&o, *f); continue; }
        if (!left) for (int i = n; i < width; i++) out(&o, zero ? '0' : ' ');
        for (int i = 0; i < n; i++) out(&o, s[i]);
        if (left) for (int i = n; i < width; i++) out(&o, ' ');
    }
    if (size) buf[o.len < size ? o.len : size - 1] = 0;
    return (int)o.len;
}

int fmt_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int n = vfmt(buf, size, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

int kprintf(const char *fmt, ...)
{
    char buf[512];
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int n = vfmt(buf, sizeof buf, fmt, ap);
    __builtin_va_end(ap);
    for (char *p = buf; *p; p++) ser_put(*p);
    return n;
}

void klog(const char *sub, const char *fmt, ...)
{
    char buf[512];
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    vfmt(buf, sizeof buf, fmt, ap);
    __builtin_va_end(ap);
    kprintf("[%s] %s", sub, buf);
}

__attribute__((noreturn)) static void qemu_exit(int code) { outl(0xF4, (u32)code); for (;;) __asm__ volatile("cli; hlt"); }

void panic(const char *fmt, ...)
{
    char buf[256];
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    vfmt(buf, sizeof buf, fmt, ap);
    __builtin_va_end(ap);
    kprintf("PANIC: %s\n", buf);
    qemu_exit(3);
}

/* ---- time: the TSC, calibrated against PIT channel 2 ------------------------ */
static u64 tsc_per_ms, tsc0;
static u64 rdtsc(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return (u64)hi << 32 | lo; }

static void calibrate(void)
{
    u16 count = 59659;                                    /* 50 ms at 1.193182 MHz */
    outb(0x61, (inb(0x61) & ~0x02) | 0x01);
    outb(0x43, 0xB0);
    outb(0x42, (u8)count); outb(0x42, (u8)(count >> 8));
    u8 v = inb(0x61) & ~0x01;
    outb(0x61, v); outb(0x61, v | 1);
    u64 t0 = rdtsc();
    while (!(inb(0x61) & 0x20)) ;
    tsc_per_ms = (rdtsc() - t0) / 50;
    if (!tsc_per_ms) tsc_per_ms = 1000000;
    tsc0 = rdtsc();
}

u64  tick_ms(void) { return (rdtsc() - tsc0) / tsc_per_ms; }
void udelay(u64 us) { u64 end = rdtsc() + tsc_per_ms * us / 1000; while (rdtsc() < end) __asm__ volatile("pause"); }
void sleep_ms(u64 ms) { udelay(ms * 1000); }
u64  filetime_now(void) { return 0; }

/* ---- memory: 128 MB from the firmware, a page bitmap ----------------------- */
#define POOL_PAGES 32768
static u64 pool;
static u8 used[POOL_PAGES / 8];

u64 page_alloc(size_t pages)
{
    size_t run = 0;
    for (size_t p = 0; p < POOL_PAGES; p++) {
        if (used[p / 8] & (1 << (p % 8))) { run = 0; continue; }
        if (++run == pages) {
            size_t first = p + 1 - pages;
            for (size_t q = first; q <= p; q++) used[q / 8] |= (u8)(1 << (q % 8));
            memset((void *)(pool + first * PAGE_SIZE), 0, pages * PAGE_SIZE);
            return pool + first * PAGE_SIZE;
        }
    }
    return 0;
}

void page_free(u64 a, size_t pages)
{
    for (size_t p = (a - pool) / PAGE_SIZE, n = 0; n < pages; n++, p++) used[p / 8] &= (u8)~(1 << (p % 8));
}

/* kmalloc: whole pages, the count kept in front (test harness: simple beats small) */
void *kmalloc(size_t size)
{
    size_t pages = (size + 16 + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 a = page_alloc(pages);
    if (!a) return NULL;
    *(u64 *)a = pages;
    return (void *)(a + 16);
}
void *kzalloc(size_t size) { return kmalloc(size); }       /* page_alloc zeroes */
void kfree(void *p) { if (p) page_free((u64)p - 16, *(u64 *)((u64)p - 16)); }
void *phys_to_virt(u64 phys) { return (void *)phys; }
u64 virt_to_phys(const void *v) { return (u64)v; }
void *map_mmio(u64 phys, size_t size) { (void)size; return (void *)phys; }    /* firmware identity map */
void *map_mmio_wc(u64 phys, size_t size) { return map_mmio(phys, size); }

/* ---- locks, events, threads: one CPU, no interrupts, no threads ------------- */
void spin_lock(spinlock_t *l) { l->locked = 1; }
void spin_unlock(spinlock_t *l) { l->locked = 0; }
u64 spin_lock_irqsave(spinlock_t *l) { l->locked = 1; return 0; }
void spin_unlock_irqrestore(spinlock_t *l, u64 f) { (void)f; l->locked = 0; }
void kevent_init(kevent_t *e, int manual, int sig) { memset(e, 0, sizeof *e); e->manual_reset = manual; e->signaled = sig; }
void kevent_set(kevent_t *e) { e->signaled = 1; }
void kevent_reset(kevent_t *e) { e->signaled = 0; }
int kevent_wait(kevent_t *e, u64 ms) { u64 end = tick_ms() + ms; while (!e->signaled && tick_ms() < end) ; if (!e->signaled) return 1; if (!e->manual_reset) e->signaled = 0; return 0; }
int kthread_create(const char *name, void (*fn)(void *), void *arg) { (void)name; (void)fn; (void)arg; return -1; }
u32 current_tid(void) { return 1; }

/* ---- system calls: no user mode here; sock_sys.c still registers its own */
int ksyscall_register(u32 nr, ksyscall_fn fn) { (void)nr; (void)fn; return 0; }
int copy_from_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
int copy_to_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
u32 current_pid(void) { return 0; }

/* ---- interrupts: MSI / MSI-X only (no I/O APIC routing, so no INTx) ---------
 * Our own IDT: every vector enters one stub that saves the caller-saved
 * registers and calls irq_entry(vector); device vectors are 0x40..0x4F. */
static struct { irq_handler_t h; void *ctx; u64 count; } vecs[256];
static int next_vec = 0x40;
static volatile u32 *lapic;

void irq_entry(u64 v)
{
    if (v < 32) panic("CPU exception %llu", v);
    vecs[v].count++;
    if (vecs[v].h) vecs[v].h((int)v, vecs[v].ctx);
    lapic[0xB0 / 4] = 0;                                  /* EOI */
}

__asm__(".text\n"
        "irq_common:\n"                                   /* vector number pushed by the stub */
        "  push %rax; push %rcx; push %rdx; push %r8; push %r9; push %r10; push %r11\n"
        "  mov 56(%rsp), %rcx\n"
        "  mov %rsp, %rax; and $-16, %rsp; push %rax; sub $136, %rsp\n"
        "  movdqu %xmm0, 40(%rsp); movdqu %xmm1, 56(%rsp); movdqu %xmm2, 72(%rsp)\n"
        "  movdqu %xmm3, 88(%rsp); movdqu %xmm4, 104(%rsp); movdqu %xmm5, 120(%rsp)\n"
        "  call irq_entry\n"
        "  movdqu 40(%rsp), %xmm0; movdqu 56(%rsp), %xmm1; movdqu 72(%rsp), %xmm2\n"
        "  movdqu 88(%rsp), %xmm3; movdqu 104(%rsp), %xmm4; movdqu 120(%rsp), %xmm5\n"
        "  add $136, %rsp; pop %rsp\n"
        "  pop %r11; pop %r10; pop %r9; pop %r8; pop %rdx; pop %rcx; pop %rax\n"
        "  add $8, %rsp\n"
        "  iretq\n"
        ".balign 16\n"
        "irq_stubs:\n"                                    /* 256 stubs, 16 bytes apart */
        "  .set vec, 0\n"
        "  .rept 256\n"
        "  .balign 16\n"
        "  pushq $vec\n"
        "  jmp irq_common\n"
        "  .set vec, vec + 1\n"
        "  .endr\n");
extern char irq_stubs[];

static void irq_setup(void)
{
    static u64 idt[512] __attribute__((aligned(16)));
    u16 cs;
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    for (int v = 0; v < 256; v++) {
        u64 a = (u64)(irq_stubs + 16 * v);
        idt[2 * v] = (a & 0xFFFF) | (u64)cs << 16 | 0x8E0000000000ull | ((a >> 16) & 0xFFFF) << 48;
        idt[2 * v + 1] = a >> 32;
    }
    struct __attribute__((packed)) { u16 limit; u64 base; } idtr = { sizeof idt - 1, (u64)idt };
    __asm__ volatile("lidt %0" : : "m"(idtr));
    outb(0x21, 0xFF); outb(0xA1, 0xFF);                   /* legacy PIC: all masked */
    lapic = (volatile u32 *)0xFEE00000;
    lapic[0xF0 / 4] = 0x1FF;                              /* enabled, spurious vector 0xFF */
    lapic[0x80 / 4] = 0;                                  /* TPR: accept everything */
    lapic[0x320 / 4] = 1 << 16;                           /* LAPIC timer masked */
    __asm__ volatile("sti");
}

static u64 irq_total(void) { u64 n = 0; for (int v = 0x40; v < 0x50; v++) n += vecs[v].count; return n; }

int irq_alloc_vector(void) { return next_vec < 0x50 ? next_vec++ : -1; }
int irq_register(int v, irq_handler_t h, void *c) { if (v < 0x40 || v >= 0x50) return -1; vecs[v].h = h; vecs[v].ctx = c; return 0; }

int pci_enable_msi(pci_dev_t *d, int v)
{
    int cap = pci_find_cap(d, 0x05);
    if (!cap) return -1;
    u16 ctl = pci_read16(d, (u16)(cap + 2));
    pci_write32(d, (u16)(cap + 4), 0xFEE00000u);          /* CPU 0 (the BSP's APIC ID in QEMU) */
    if (ctl & 0x80) { pci_write32(d, (u16)(cap + 8), 0); pci_write16(d, (u16)(cap + 12), (u16)v); }
    else pci_write16(d, (u16)(cap + 8), (u16)v);
    pci_write16(d, (u16)(cap + 2), (u16)((ctl & ~0x70) | 1));
    pci_write16(d, 4, pci_read16(d, 4) | 0x400);          /* INTx off */
    return 0;
}

int irq_register_pci(pci_dev_t *d, irq_handler_t h, void *c)
{
    if (!pci_find_cap(d, 0x05)) return -1;                /* INTx would need the I/O APIC: polled */
    int v = irq_alloc_vector();
    if (v < 0 || irq_register(v, h, c) || pci_enable_msi(d, v)) return -1;
    return v;
}

/* ---- PCI --------------------------------------------------------------------- */
static pci_dev_t devs[64];
static int ndevs;

static u32 cfg_addr(pci_dev_t *d, u16 off) { return 0x80000000u | (u32)d->bus << 16 | (u32)d->dev << 11 | (u32)d->fn << 8 | (off & 0xFC); }
u32  pci_read32(pci_dev_t *d, u16 off) { outl(0xCF8, cfg_addr(d, off)); return inl(0xCFC); }
u16  pci_read16(pci_dev_t *d, u16 off) { outl(0xCF8, cfg_addr(d, off)); return inw((u16)(0xCFC + (off & 2))); }
u8   pci_read8(pci_dev_t *d, u16 off)  { outl(0xCF8, cfg_addr(d, off)); return inb((u16)(0xCFC + (off & 3))); }
void pci_write32(pci_dev_t *d, u16 off, u32 v) { outl(0xCF8, cfg_addr(d, off)); outl(0xCFC, v); }
void pci_write16(pci_dev_t *d, u16 off, u16 v) { outl(0xCF8, cfg_addr(d, off)); outw((u16)(0xCFC + (off & 2)), v); }
void pci_write8(pci_dev_t *d, u16 off, u8 v)   { outl(0xCF8, cfg_addr(d, off)); outb((u16)(0xCFC + (off & 3)), v); }
void pci_enable(pci_dev_t *d, int bm) { pci_write16(d, 4, (u16)(pci_read16(d, 4) | 3 | (bm ? 4 : 0))); }
int pci_count(void) { return ndevs; }
pci_dev_t *pci_get(int i) { return i >= 0 && i < ndevs ? &devs[i] : NULL; }
void *pci_map_bar(pci_dev_t *d, int bar) { return (d->bar_flags[bar] & PCI_BAR_IO) ? NULL : map_mmio(d->bar[bar], d->bar_size[bar]); }
void *pci_map_regs(pci_dev_t *d, int bar) { return pci_map_bar(d, bar); }

int pci_find_cap(pci_dev_t *d, u8 id)
{
    if (!(pci_read16(d, 6) & 0x10)) return 0;
    u8 p = pci_read8(d, 0x34) & 0xFC;
    for (int n = 0; p && n < 48; n++, p = pci_read8(d, (u16)(p + 1)) & 0xFC)
        if (pci_read8(d, p) == id) return p;
    return 0;
}

static void read_bars(pci_dev_t *d)
{
    u16 cmd = pci_read16(d, 4);
    pci_write16(d, 4, cmd & ~3);
    for (int i = 0; i < 6; i++) {
        u16 off = (u16)(0x10 + 4 * i);
        u32 lo = pci_read32(d, off);
        pci_write32(d, off, 0xFFFFFFFF);
        u32 sz = pci_read32(d, off);
        pci_write32(d, off, lo);
        if (lo & 1) { d->bar_flags[i] = PCI_BAR_IO; d->bar[i] = lo & ~3u; d->bar_size[i] = (u16)(~(sz & ~3u) + 1); continue; }
        u64 base = lo & ~0xFull, mask = sz & ~0xFull;
        if (((lo >> 1) & 3) == 2 && i < 5) {
            u32 hi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, 0xFFFFFFFF);
            u32 szhi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, hi);
            d->bar[i] = base | (u64)hi << 32;
            mask |= (u64)szhi << 32;
            d->bar_size[i] = mask ? ~mask + 1 : 0;
            d->bar_flags[i] = PCI_BAR_64;
            i++;
            continue;
        }
        d->bar[i] = base;
        d->bar_size[i] = mask ? (u32)(~(u32)mask + 1) : 0;
    }
    pci_write16(d, 4, cmd);
}

static void pci_scan(void)
{
    for (int bus = 0; bus < 256; bus++)
        for (int dev = 0; dev < 32; dev++)
            for (int fn = 0; fn < 8 && ndevs < 64; fn++) {
                pci_dev_t *d = &devs[ndevs];
                memset(d, 0, sizeof *d);
                d->bus = (u8)bus; d->dev = (u8)dev; d->fn = (u8)fn;
                u32 id = pci_read32(d, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                d->vendor_id = (u16)id; d->device_id = (u16)(id >> 16);
                u32 cls = pci_read32(d, 8);
                d->class_code = (u8)(cls >> 24); d->subclass = (u8)(cls >> 16);
                d->header_type = pci_read8(d, 0x0E);
                if (!(d->header_type & 0x7F)) read_bars(d);
                ndevs++;
                if (fn == 0 && !(d->header_type & 0x80)) break;
            }
}

/* ---- the KAPI_DRIVER table (.kdrv$m, between our markers) ------------------ */
__attribute__((used, section(".kdrv$a"))) static driver_t *const drv_start = NULL;
__attribute__((used, section(".kdrv$z"))) static driver_t *const drv_end = NULL;

static void start_drivers(void)
{
    for (driver_t *const *p = &drv_start + 1; p < &drv_end; p++)
        if (*p && (*p)->init) (*p)->init();
    for (int i = 0; i < ndevs; i++)
        for (driver_t *const *p = &drv_start + 1; p < &drv_end; p++)
            if (*p && (*p)->probe && (*p)->probe(&devs[i]) == 0) { devs[i].driver = *p; break; }
}

/* ---- the shell over COM1 ------------------------------------------------------ */
static int read_line(char *buf, int size)
{
    int n = 0;
    for (;;) {
        if (!(inb(COM1 + 5) & 1)) continue;
        char c = (char)inb(COM1);
        if (c == '\r' || c == '\n') { ser_put('\n'); buf[n] = 0; return n; }
        if ((c == 8 || c == 127) && n) { n--; continue; }
        if (n < size - 1 && c >= ' ') { buf[n++] = c; ser_put(c); }
    }
}

static void shell(void)
{
    char line[256];
    for (;;) {
        kprintf("net> ");
        read_line(line, sizeof line);
        char *cmd = line;
        while (*cmd == ' ') cmd++;
        char *rest = cmd;
        while (*rest && *rest != ' ') rest++;
        if (*rest) *rest++ = 0;
        while (*rest == ' ') rest++;
        if (!*cmd) continue;
        if (!strcmp(cmd, "exit")) { kprintf("bye\n"); qemu_exit(0); }
        if (!strcmp(cmd, "irqs")) { kprintf("HARNESS irqs=%llu\n", irq_total()); continue; }
        if (!net_shell(cmd, rest)) kprintf("unknown command: %s\n", cmd);
    }
}

/* ---- UEFI entry -------------------------------------------------------------- */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_BOOT_SERVICES *bs = st->BootServices;
    EFI_PHYSICAL_ADDRESS a = 0xFFFFFFFF;
    if (bs->AllocatePages(AllocateMaxAddress, EfiLoaderData, POOL_PAGES, &a) != EFI_SUCCESS) return 1;
    pool = a;
    static u8 map[64 * 1024];
    UINTN size, key, dsize; UINT32 dver;
    for (int tries = 0; tries < 8; tries++) {
        size = sizeof map;
        if (bs->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR *)map, &key, &dsize, &dver) != EFI_SUCCESS) continue;
        if (bs->ExitBootServices(image, key) == EFI_SUCCESS) break;
    }
    __asm__ volatile("cli");
    outb(COM1 + 1, 0); outb(COM1 + 3, 0x80); outb(COM1, 1); outb(COM1 + 1, 0); outb(COM1 + 3, 3); outb(COM1 + 2, 0xC7);
    calibrate();
    irq_setup();
    kprintf("\nnet-harness: boot services left; %llu MB pool at 0x%llx, TSC %llu MHz\n",
            (u64)POOL_PAGES * PAGE_SIZE >> 20, pool, tsc_per_ms / 1000);
    pci_scan();
    kprintf("net-harness: %d PCI functions\n", ndevs);
    start_drivers();
    shell();
    return 0;
}
