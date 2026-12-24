/*
 * acpi_os.c - what the AML interpreter needs from the kernel: physical
 * memory and port access, PCI configuration space, time, its own stack and
 * lock, the FACS global lock, and the list of ACPI tables.
 */
#include "../../src/core.h"
#include "aml_int.h"
#include "acpi.h"

/* ---- tables --------------------------------------------------------------------------- */
#define MAX_TABLES 64
static const u8 *tables[MAX_TABLES];
static int n_tables;
static volatile u32 *facs_lock;

static const u8 *phys_ptr(u64 phys, u64 len)
{
    if (phys + len <= 0x100000000ull) return (const u8 *)phys;     /* identity mapped (ACPI memory is kept) */
    return map_mmio(phys, len);
}

int acpi_tables_init(void)
{
    const u8 *rsdp = (const u8 *)boot.rsdp;
    n_tables = 0;
    if (!rsdp || memcmp(rsdp, "RSD PTR ", 8)) return -1;
    int xsdt = rsdp[15] >= 2 && rd64(rsdp + 24);
    u64 root_phys = xsdt ? rd64(rsdp + 24) : rd32(rsdp + 16);
    const u8 *root = phys_ptr(root_phys, 36);
    u32 len = rd32(root + 4);
    root = phys_ptr(root_phys, len);
    int es = xsdt ? 8 : 4, n = (int)((len - 36) / (u32)es);
    for (int i = 0; i < n && n_tables < MAX_TABLES; i++) {
        u64 tp = xsdt ? rd64(root + 36 + i * 8) : rd32(root + 36 + i * 4);
        if (!tp) continue;
        const u8 *t = phys_ptr(tp, 36);
        tables[n_tables++] = phys_ptr(tp, rd32(t + 4));
    }
    return n_tables;
}

int acpi_table_count(void) { return n_tables; }
const u8 *acpi_table_at(int i) { return i >= 0 && i < n_tables ? tables[i] : NULL; }

const u8 *acpi_table(const char *sig, int index)
{
    for (int i = 0; i < n_tables; i++)
        if (!memcmp(tables[i], sig, 4) && index-- == 0) return tables[i];
    return NULL;
}

const u8 *acpi_map_table(u64 phys)
{
    if (!phys) return NULL;
    const u8 *t = phys_ptr(phys, 36);
    return phys_ptr(phys, rd32(t + 4));
}

void acpi_set_facs(u64 phys)
{
    if (!phys) return;
    const u8 *f = phys_ptr(phys, 64);
    if (!memcmp(f, "FACS", 4)) facs_lock = (volatile u32 *)(uintptr_t)(f + 16);
}

/* The firmware jumps there after S3 (16-bit real mode); 0 = none. */
int acpi_set_wake_vector(u32 phys)
{
    if (!facs_lock) return -1;
    volatile u8 *f = (volatile u8 *)facs_lock - 16;
    *(volatile u32 *)(f + 12) = phys;
    if (*(volatile u32 *)(f + 4) >= 32) *(volatile u64 *)(f + 24) = 0;   /* X_Firmware_Waking_Vector: we want the 16-bit one */
    return 0;
}

const void *aml_os_find_table(const char sig[4], const char *oem, const char *oem_table)
{
    for (int i = 0; i < n_tables; i++) {
        const u8 *t = tables[i];
        if (memcmp(t, sig, 4)) continue;
        if (oem && *oem && strncmp((const char *)t + 10, oem, strlen(oem) < 6 ? strlen(oem) : 6)) continue;
        if (oem_table && *oem_table && strncmp((const char *)t + 16, oem_table, strlen(oem_table) < 8 ? strlen(oem_table) : 8)) continue;
        return t;
    }
    return NULL;
}

/* ---- memory: one mapping per page, kept ------------------------------------------------- */
#define MAPC 256
static struct { u64 page; u8 *virt; } mapc[MAPC];
static spinlock_t map_lock = SPINLOCK_INIT;

static volatile u8 *mem_ptr(u64 phys, int bytes)
{
    u64 page = phys & ~0xFFFull;
    if ((phys & 0xFFF) + (u64)bytes > 0x1000) return map_mmio(phys, (size_t)bytes);     /* straddles pages: rare */
    u32 h = (u32)((page >> 12) * 2654435761u) % MAPC;
    u64 f = spin_lock_irqsave(&map_lock);
    u8 *v = mapc[h].page == page && mapc[h].virt ? mapc[h].virt : NULL;
    spin_unlock_irqrestore(&map_lock, f);
    if (!v) {
        v = map_mmio(page, 0x1000);
        if (!v) return NULL;
        f = spin_lock_irqsave(&map_lock);
        mapc[h].page = page; mapc[h].virt = v;
        spin_unlock_irqrestore(&map_lock, f);
    }
    return v + (phys & 0xFFF);
}

u64 aml_os_mem_read(u64 phys, int width)
{
    volatile u8 *p = mem_ptr(phys, width / 8);
    if (!p) return 0;
    switch (width) {
    case 8: return *p;
    case 16: return *(volatile u16 *)p;
    case 32: return *(volatile u32 *)p;
    default: return *(volatile u64 *)p;
    }
}

void aml_os_mem_write(u64 phys, int width, u64 v)
{
    volatile u8 *p = mem_ptr(phys, width / 8);
    if (!p) return;
    switch (width) {
    case 8: *p = (u8)v; break;
    case 16: *(volatile u16 *)p = (u16)v; break;
    case 32: *(volatile u32 *)p = (u32)v; break;
    default: *(volatile u64 *)p = v;
    }
}

u64 aml_os_io_read(u32 port, int width)
{
    switch (width) {
    case 8: return inb((u16)port);
    case 16: return inw((u16)port);
    case 32: return inl((u16)port);
    default: return inl((u16)port) | (u64)inl((u16)(port + 4)) << 32;
    }
}

void aml_os_io_write(u32 port, int width, u64 v)
{
    switch (width) {
    case 8: outb((u16)port, (u8)v); break;
    case 16: outw((u16)port, (u16)v); break;
    case 32: outl((u16)port, (u32)v); break;
    default: outl((u16)port, (u32)v); outl((u16)(port + 4), (u32)(v >> 32));
    }
}

u64 aml_os_pci_read(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width)
{
    if (seg) return ~0ull;
    pci_dev_t d;
    memset(&d, 0, sizeof d);
    d.bus = bus; d.dev = dev; d.fn = fn;
    switch (width) {
    case 8: return pci_read8(&d, off);
    case 16: return pci_read16(&d, off);
    case 32: return pci_read32(&d, off);
    default: return pci_read32(&d, off) | (u64)pci_read32(&d, (u16)(off + 4)) << 32;
    }
}

void aml_os_pci_write(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width, u64 v)
{
    if (seg) return;
    pci_dev_t d;
    memset(&d, 0, sizeof d);
    d.bus = bus; d.dev = dev; d.fn = fn;
    switch (width) {
    case 8: pci_write8(&d, off, (u8)v); break;
    case 16: pci_write16(&d, off, (u16)v); break;
    case 32: pci_write32(&d, off, (u32)v); break;
    default: pci_write32(&d, off, (u32)v); pci_write32(&d, (u16)(off + 4), (u32)(v >> 32));
    }
}

void aml_os_sleep(u32 ms) { if (ms) sleep_ms(ms); }
void aml_os_stall(u32 us) { udelay(us); }
u64  aml_os_ms(void) { return tick_ms(); }
u64  aml_os_timer100ns(void) { return g_tsc_hz ? rdtsc_() / (g_tsc_hz / 10000000ull ? g_tsc_hz / 10000000ull : 1) : tick_ms() * 10000; }

void aml_os_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    con_puts(buf);
}

/* ---- the interpreter lock and stack ------------------------------------------------------ */
static kevent_t aml_mutex;
static int aml_mutex_init;
static volatile u32 aml_owner;
static int aml_depth;
#define AML_STACK_PAGES 96                    /* 384 KB: AML recursion is deep, kernel thread stacks are 16 KB */
static u8 *aml_stack;
static int on_aml_stack;

void aml_os_lock(void)
{
    if (!aml_mutex_init) { kevent_init(&aml_mutex, 0, 1); aml_mutex_init = 1; }
    u32 me = current_tid();
    if (aml_owner == me && aml_depth) { aml_depth++; return; }
    kevent_wait(&aml_mutex, KWAIT_INFINITE);
    aml_owner = me; aml_depth = 1;
}

void aml_os_unlock(void)
{
    if (--aml_depth > 0) return;
    aml_owner = 0;
    kevent_set(&aml_mutex);
}

u64 aml_os_call(u64 (*fn)(void *arg), void *arg)
{
    if (on_aml_stack) return fn(arg);
    if (!aml_stack) {
        u64 top;
        aml_stack = kstack_alloc(AML_STACK_PAGES, &top);
        if (!aml_stack) return fn(arg);
    }
    on_aml_stack = 1;
    u64 r = call_on_stack((void *)fn, arg, aml_stack + AML_STACK_PAGES * PAGE_SIZE);
    on_aml_stack = 0;
    return r;
}

/* ---- the global lock (shared with the firmware's SMI code) ----------------------------------- */
int aml_os_global_lock(int acquire)
{
    if (!facs_lock) return 0;
    if (acquire) {
        for (int tries = 0; tries < 2000; tries++) {
            u32 old = *facs_lock;
            u32 nw = ((old & ~1u) | 2u) | ((old >> 1) & 1u);    /* owned; pending if it was owned */
            if (!__sync_bool_compare_and_swap(facs_lock, old, nw)) continue;
            if ((nw & 3) < 3) return 0;                         /* we own it */
            udelay(500);                                        /* the firmware has it: it releases soon */
        }
        return -1;
    }
    for (;;) {
        u32 old = *facs_lock;
        if (!__sync_bool_compare_and_swap(facs_lock, old, old & ~3u)) continue;
        if ((old & 1) && acpi_fadt.pm1a_cnt)                    /* someone waits: GBL_RLS tells the firmware */
            outw((u16)acpi_fadt.pm1a_cnt, (u16)(inw((u16)acpi_fadt.pm1a_cnt) | 4));
        return 0;
    }
}
