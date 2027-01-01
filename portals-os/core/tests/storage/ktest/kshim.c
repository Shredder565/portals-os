/*
 * kshim.c - a tiny stand-in kernel for testing the storage code in QEMU.
 *
 * Core is being rebuilt around kapi.h (milestone 3) and does not boot while
 * that is in progress, so the storage QEMU test boots this instead: a UEFI
 * application that, like core, records the boot partition and leaves boot
 * services, then provides the part of kapi.h the storage code uses (heap,
 * DMA pages, MMIO, time, PCI, drivers, block devices, file systems) in
 * the simplest way: bump allocator, identity-mapped firmware page tables,
 * TSC time, polling only. Then it runs ktest.c and exits QEMU.
 *
 * Built only by tests/storage/run-qemu.sh. Not part of the kernel.
 */
#include "../../../src/kapi.h"
#include "efi.h"
typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)

void ktest_main(void);
u8 storage_boot_guid[16];                    /* the core defines these in src/devices.c */
int storage_boot_guid_valid;
int blk_is_boot(blockdev_t *bd);             /* drivers/storage/blk.c */

/* ---- serial console ------------------------------------------------------ */
static void putc_(char c) { while (!(inb(0x3F8 + 5) & 0x20)) ; outb(0x3F8, (u8)c); }

typedef struct { char *buf; size_t size, n; } out_t;
static void emit(out_t *o, char c)
{
    if (!o->buf) { if (c == '\n') putc_('\r'); putc_(c); }
    else if (o->n + 1 < o->size) o->buf[o->n] = c;
    o->n++;
}

static void vfmt(out_t *o, const char *f, va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') { emit(o, *f); continue; }
        f++;
        int zero = 0, width = 0, longs = 0, left = 0;
        if (*f == '-') { left = 1; f++; }
        if (*f == '0') { zero = 1; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + *f++ - '0';
        while (*f == 'l') { longs++; f++; }
        char tmp[24], *s = tmp;
        int n = 0;
        u64 v;
        switch (*f) {
        case 'd': { s64 x = longs ? va_arg(ap, s64) : va_arg(ap, int); v = x < 0 ? (u64)-x : (u64)x;
                    do tmp[n++] = (char)('0' + v % 10); while (v /= 10);
                    if (x < 0) tmp[n++] = '-';
                    break; }
        case 'u': v = longs ? va_arg(ap, u64) : va_arg(ap, u32); do tmp[n++] = (char)('0' + v % 10); while (v /= 10); break;
        case 'p': longs = 2; /* fall through */
        case 'x': case 'X': v = longs ? va_arg(ap, u64) : va_arg(ap, u32);
                  do tmp[n++] = "0123456789abcdef"[v & 15]; while (v >>= 4); break;
        case 'c': tmp[n++] = (char)va_arg(ap, int); break;
        case 's': s = va_arg(ap, char *); if (!s) s = "(null)"; n = (int)strlen(s); break;
        default: emit(o, *f); continue;
        }
        if (s == tmp) { for (int i = 0; i < n / 2; i++) { char t = tmp[i]; tmp[i] = tmp[n - 1 - i]; tmp[n - 1 - i] = t; } }
        if (!left) for (int i = n; i < width; i++) emit(o, zero ? '0' : ' ');
        for (int i = 0; i < n; i++) emit(o, s[i]);
        if (left) for (int i = n; i < width; i++) emit(o, ' ');
    }
}

int kprintf(const char *fmt, ...)
{
    out_t o = { NULL, 0, 0 };
    va_list ap; va_start(ap, fmt); vfmt(&o, fmt, ap); va_end(ap);
    return (int)o.n;
}

int fmt_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    out_t o = { buf, size, 0 };
    va_list ap; va_start(ap, fmt); vfmt(&o, fmt, ap); va_end(ap);
    if (size) buf[o.n < size ? o.n : size - 1] = 0;
    return (int)o.n;
}

void panic(const char *fmt, ...) { kprintf("PANIC %s\n", fmt); for (;;) __asm__ volatile("cli; hlt"); }

/* ---- the small libc kapi.h promises ------------------------------------------- */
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
    for (; n--; a++, b++) if (*a != *b) return *a - *b;
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (u8)*a - (u8)*b; }
int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) { if (*a != *b) return (u8)*a - (u8)*b; if (!*a) break; }
    return 0;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }
char *strncpy(char *d, const char *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }

/* ---- memory: one pool below 4 GB from the firmware, bump allocated ------------ */
static u64 pool, pool_end;
u64 page_alloc(size_t pages)
{
    if (pool + pages * PAGE_SIZE > pool_end) return 0;
    u64 p = pool;
    pool += pages * PAGE_SIZE;
    memset((void *)p, 0, pages * PAGE_SIZE);
    return p;
}
void page_free(u64 phys, size_t pages) { (void)phys; (void)pages; }
void *kmalloc(size_t size)
{
    u64 *p = (u64 *)page_alloc((size + 16 + PAGE_SIZE - 1) / PAGE_SIZE);
    return p ? p + 2 : NULL;                                   /* page-granular: simple, wasteful */
}
void *kzalloc(size_t size) { return kmalloc(size); }
void kfree(void *p) { (void)p; }
void *phys_to_virt(u64 phys) { return (void *)phys; }
u64 virt_to_phys(const void *v) { return (u64)v; }
void *map_mmio(u64 phys, size_t size) { (void)size; return (void *)phys; }   /* firmware maps all of it 1:1 */

/* ---- time: the TSC, calibrated with the firmware's Stall ----------------------- */
static u64 tsc_khz, tsc0, boot_filetime;
static u64 rdtsc(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return (u64)hi << 32 | lo; }
u64 tick_ms(void) { return (rdtsc() - tsc0) / tsc_khz; }
void udelay(u64 us) { u64 end = rdtsc() + us * tsc_khz / 1000; while (rdtsc() < end) cpu_relax(); }
void sleep_ms(u64 ms) { udelay(ms * 1000); }
u64 filetime_now(void) { return boot_filetime + tick_ms() * 10000; }

/* ---- PCI: legacy configuration ports; BARs sized once ------------------------- */
#define MAX_PCI 64
static pci_dev_t pcis[MAX_PCI];
static int n_pci;
static u32 cfg(pci_dev_t *d, u16 off) { return 0x80000000u | (u32)d->bus << 16 | (u32)d->dev << 11 | (u32)d->fn << 8 | (off & 0xFC); }
u32 pci_read32(pci_dev_t *d, u16 off) { outl(0xCF8, cfg(d, off)); return inl(0xCFC); }
u16 pci_read16(pci_dev_t *d, u16 off) { return (u16)(pci_read32(d, off) >> ((off & 2) * 8)); }
u8  pci_read8(pci_dev_t *d, u16 off) { return (u8)(pci_read32(d, off) >> ((off & 3) * 8)); }
void pci_write32(pci_dev_t *d, u16 off, u32 v) { outl(0xCF8, cfg(d, off)); outl(0xCFC, v); }
void pci_write16(pci_dev_t *d, u16 off, u16 v)
{
    u32 sh = (off & 2) * 8;
    pci_write32(d, off, (pci_read32(d, off) & ~(0xFFFFu << sh)) | (u32)v << sh);
}
void pci_enable(pci_dev_t *d, int bm) { pci_write16(d, 4, pci_read16(d, 4) | 3 | (bm ? 4 : 0)); }
int pci_answers(pci_dev_t *d, volatile void *regs) { (void)d; return *(volatile u32 *)regs != 0xFFFFFFFF; }

static void size_bars(pci_dev_t *d)
{
    for (int i = 0; i < 6; i++) {
        u16 off = (u16)(0x10 + 4 * i);
        u32 lo = pci_read32(d, off);
        int io = lo & 1, is64 = !io && ((lo >> 1) & 3) == 2;
        pci_write32(d, off, 0xFFFFFFFF);
        u64 mask = pci_read32(d, off) & (io ? ~3u : ~15u);
        pci_write32(d, off, lo);
        u64 addr = lo & (io ? ~3u : ~15u);
        if (is64) {
            u32 hi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, 0xFFFFFFFF);
            mask |= (u64)pci_read32(d, off + 4) << 32;
            pci_write32(d, off + 4, hi);
            addr |= (u64)hi << 32;
        } else mask |= 0xFFFFFFFF00000000ull;
        d->bar[i] = addr; d->bar_size[i] = mask ? ~mask + 1 : 0;
        d->bar_flags[i] = (u8)((io ? PCI_BAR_IO : 0) | (is64 ? PCI_BAR_64 : 0));
        if (is64) i++;
    }
}

static void pci_scan(void)
{
    for (int bus = 0; bus < 256; bus++)
        for (int dev = 0; dev < 32; dev++)
            for (int fn = 0; fn < 8 && n_pci < MAX_PCI; fn++) {
                pci_dev_t *d = &pcis[n_pci];
                memset(d, 0, sizeof *d);
                d->bus = (u8)bus; d->dev = (u8)dev; d->fn = (u8)fn;
                u32 id = pci_read32(d, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
                u32 c = pci_read32(d, 8);
                d->vendor_id = (u16)id; d->device_id = (u16)(id >> 16);
                d->class_code = (u8)(c >> 24); d->subclass = (u8)(c >> 16); d->prog_if = (u8)(c >> 8);
                d->header_type = pci_read8(d, 0x0E) & 0x7F;
                if (d->header_type == 0) size_bars(d);
                n_pci++;
                if (!fn && !(pci_read8(d, 0x0E) & 0x80)) break;
            }
}

/* ---- interrupts: our IDT, the firmware's local APIC, MSI / MSI-X -------------- */
__asm__(".text\n"
        "isr_common:\n"
        "  push %rax; push %rcx; push %rdx; push %r8; push %r9; push %r10; push %r11\n"
        "  sub $512, %rsp; fxsave (%rsp)\n"
        "  mov 568(%rsp), %rcx\n"                       /* the vector the stub pushed */
        "  sub $32, %rsp; call shim_isr; add $32, %rsp\n"
        "  fxrstor (%rsp); add $512, %rsp\n"
        "  pop %r11; pop %r10; pop %r9; pop %r8; pop %rdx; pop %rcx; pop %rax\n"
        "  add $16, %rsp; iretq\n"
        ".align 16\n"
        "isr_stubs:\n"
        ".set i, 0\n"
        ".rept 256\n"
        "  .align 16\n"
        "  pushq $0; pushq $i; jmp isr_common\n"
        "  .set i, i + 1\n"
        ".endr\n");
extern char isr_stubs[];
static struct { u16 lo, sel; u8 ist, type; u16 mid; u32 hi, zero; } __attribute__((packed)) idt[256];
static struct { irq_handler_t h; void *ctx; } handlers[256];
static int next_vector = 0x40;
static volatile u8 *lapic;

void shim_isr(u64 v)
{
    if (v < 32) { kprintf("[kshim] CPU exception %u\n", (u32)v); for (;;) __asm__ volatile("cli; hlt"); }
    if (handlers[v].h) handlers[v].h((int)v, handlers[v].ctx);
    *(volatile u32 *)(lapic + 0xB0) = 0;                              /* EOI */
}

static void irq_init(void)
{
    u16 cs;
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    for (int v = 0; v < 256; v++) {
        u64 a = (u64)(isr_stubs + 16 * v);
        idt[v].lo = (u16)a; idt[v].sel = cs; idt[v].type = 0x8E; idt[v].mid = (u16)(a >> 16); idt[v].hi = (u32)(a >> 32);
    }
    struct { u16 limit; u64 base; } __attribute__((packed)) idtr = { sizeof idt - 1, (u64)idt };
    __asm__ volatile("lidt %0" : : "m"(idtr));
    outb(0x21, 0xFF); outb(0xA1, 0xFF);                                /* legacy PIC: all masked */
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1B));
    lapic = (volatile u8 *)(((u64)hi << 32 | lo) & ~0xFFFull);
    *(volatile u32 *)(lapic + 0x320) |= 0x10000;                       /* firmware's timer: masked */
    *(volatile u32 *)(lapic + 0xF0) = 0x1FF;                           /* APIC on, spurious vector 0xFF */
}

#ifdef SHIM_NO_IRQ
int shim_irqs = 0;                           /* test build without interrupts: drivers must poll */
int irq_alloc_vector(void) { return -1; }
#else
int shim_irqs = 1;
int irq_alloc_vector(void) { return next_vector < 0xF0 ? next_vector++ : -1; }
#endif
int irq_register(int v, irq_handler_t h, void *ctx) { handlers[v].h = h; handlers[v].ctx = ctx; return 0; }
int pci_enable_msi(pci_dev_t *d, int vector)
{
    u8 c = pci_read8(d, 0x34);
    while (c && pci_read8(d, c) != 0x05) c = pci_read8(d, c + 1);
    if (!c) return -1;
    u16 ctrl = pci_read16(d, c + 2);
    u32 a, b, cc, dd;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(dd) : "a"(1), "c"(0));
    pci_write32(d, c + 4, 0xFEE00000u | (b >> 24) << 12);
    if (ctrl & 0x80) { pci_write32(d, c + 8, 0); pci_write16(d, c + 12, (u16)vector); }
    else pci_write16(d, c + 8, (u16)vector);
    pci_write16(d, c + 2, (u16)((ctrl & ~0x70) | 1));                  /* one message, enabled */
    return 0;
}

/* One CPU, no threads: waiting is spinning with interrupts on. */
void kevent_init(kevent_t *e, int manual, int sig) { memset(e, 0, sizeof *e); e->manual_reset = manual; e->signaled = sig; }
void kevent_set(kevent_t *e) { e->signaled = 1; }
void kevent_reset(kevent_t *e) { e->signaled = 0; }
int kevent_wait(kevent_t *e, u64 ms)
{
    u64 end = tick_ms() + ms;
    while (!*(volatile int *)&e->signaled) { if (tick_ms() >= end) return 1; cpu_relax(); }
    if (!e->manual_reset) e->signaled = 0;
    return 0;
}

/* No threads here: the storage code's lock and flusher thread degrade to nothing. */
u32 current_tid(void) { return 1; }
void kthread_yield(void) { cpu_relax(); }
int kthread_create(const char *name, void (*fn)(void *), void *arg) { (void)name; (void)fn; (void)arg; return -1; }

/* ---- drivers: the KAPI_DRIVER table (sections .kdrv$a < .kdrv$m < .kdrv$z) ---- */
__attribute__((used, section(".kdrv$a"))) static driver_t *const kdrv_start = NULL;
__attribute__((used, section(".kdrv$z"))) static driver_t *const kdrv_end = NULL;

/* ---- block devices and file systems ------------------------------------------- */
static blockdev_t *bdevs[32];
static int n_bdevs;
int blockdev_register(blockdev_t *bd) { bdevs[n_bdevs] = bd; return n_bdevs++; }
void blockdev_remove(blockdev_t *bd) { for (int i = 0; i < n_bdevs; i++) if (bdevs[i] == bd) { while (++i < n_bdevs) bdevs[i - 1] = bdevs[i]; n_bdevs--; } }
int blockdev_count(void) { return n_bdevs; }
blockdev_t *blockdev_get(int i) { return i < n_bdevs ? bdevs[i] : NULL; }

static const filesystem_t *fss[4];
static int n_fss;
static volume_t vols[26];
int fs_register(const filesystem_t *fs) { fss[n_fss++] = fs; return 0; }
volume_t *fs_volume(char l) { l = (char)(l & ~32); return l >= 'A' && l <= 'Z' && vols[l - 'A'].fs ? &vols[l - 'A'] : NULL; }

static int try_mount(blockdev_t *bd, char letter)
{
    for (int i = 0; i < n_fss; i++) {
        void *vol;
        if (fss[i]->mount(bd, 0, &vol) == 0) { vols[letter - 'A'] = (volume_t){ letter, fss[i], vol, bd }; return 1; }
    }
    return 0;
}

/* C: is the partition we booted from, then D:, E:... (what core should do too). */
void fs_automount(void)
{
    int boot = -1;
    for (int i = 0; i < n_bdevs; i++) if (blk_is_boot(bdevs[i])) boot = i;
    char next = 'C';
    if (boot >= 0 && try_mount(bdevs[boot], next)) next++;
    for (int i = 0; i < n_bdevs && next <= 'Z'; i++)
        if (i != boot && try_mount(bdevs[i], next)) next++;
}

/* ---- UEFI entry ----------------------------------------------------------------- */
static void record_boot_partition(EFI_HANDLE image, EFI_BOOT_SERVICES *bs)
{
    EFI_GUID li_guid = LOADED_IMAGE_GUID, dp_guid = DEVICE_PATH_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li;
    u8 *dp;
    if (EFI_ERROR(bs->HandleProtocol(image, &li_guid, (void **)&li)) ||
        EFI_ERROR(bs->HandleProtocol(li->DeviceHandle, &dp_guid, (void **)&dp))) return;
    for (int guard = 0; guard < 64 && dp[0] != 0x7F; guard++) {           /* 0x7F: end of path */
        if (dp[0] == 4 && dp[1] == 1 && dp[41] == 2) {                    /* media / hard drive / GPT */
            memcpy(storage_boot_guid, dp + 24, 16);
            storage_boot_guid_valid = 1;
        }
        u16 len = (u16)(dp[2] | dp[3] << 8);
        if (len < 4) break;
        dp += len;
    }
}

static u64 days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = y / 400, yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (u64)((long long)era * 146097 + doe - 719468 + 134774);   /* since 1601 */
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_BOOT_SERVICES *bs = st->BootServices;
    bs->SetWatchdogTimer(0, 0, 0, NULL);
    record_boot_partition(image, bs);
    u64 t = rdtsc();
    bs->Stall(20000);
    tsc_khz = (rdtsc() - t) / 20;
    EFI_TIME now;
    if (!EFI_ERROR(st->RuntimeServices->GetTime(&now, NULL)))
        boot_filetime = (days_from_civil(now.Year, now.Month, now.Day) * 86400 + now.Hour * 3600u +
                         now.Minute * 60u + now.Second) * 10000000ull;
    EFI_PHYSICAL_ADDRESS mem = 0xFFFFFFFF;
    u64 pages = 96 * 256;                                                  /* 96 MB */
    if (EFI_ERROR(bs->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &mem))) return 1;
    pool = mem; pool_end = mem + pages * PAGE_SIZE;

    static u8 map[16384];
    UINTN size, key, dsize; UINT32 dver;
    for (int tries = 0; tries < 5; tries++) {                              /* leave the firmware */
        size = sizeof map;
        if (EFI_ERROR(bs->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR *)map, &key, &dsize, &dver))) continue;
        if (!EFI_ERROR(bs->ExitBootServices(image, key))) break;
    }
    __asm__ volatile("cli");
    tsc0 = rdtsc();
    kprintf("[kshim] ExitBootServices ok; TSC %llu kHz; boot partition GUID %s\n", tsc_khz,
            storage_boot_guid_valid ? "known" : "unknown");

    irq_init();
    __asm__ volatile("sti");
    pci_scan();
    kprintf("[kshim] %d PCI functions\n", n_pci);
    for (driver_t *const *d = &kdrv_start + 1; d < &kdrv_end; d++) if (*d && (*d)->init) (*d)->init();
    for (int i = 0; i < n_pci; i++)
        for (driver_t *const *d = &kdrv_start + 1; d < &kdrv_end; d++)
            if (*d && (*d)->probe && (*d)->probe(&pcis[i]) == 0) { pcis[i].driver = *d; break; }
    ktest_main();
    kprintf("[kshim] done, exiting QEMU\n");
    outb(0xF4, 0);                                                         /* isa-debug-exit */
    for (;;) __asm__ volatile("cli; hlt");
}

/* S3 (kapi.h KAPI v1.4): this test kernel never sleeps. */
void pm_register(pm_dev_t *p) { (void)p; }
