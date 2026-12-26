/*
 * suspend.c - suspend to RAM (ACPI S3): everything that is not ACPI itself.
 * drivers/acpi/sleep.c decides, talks to the firmware and calls s3_run().
 *
 * In S3 only the memory keeps its power. The CPUs, the interrupt
 * controllers and every device come back as after a reset, and the firmware
 * jumps to our wake vector in 16-bit real mode. So:
 *
 *   1. quiesce   threads still run: each driver (pm_register, kapi.h)
 *                finishes what it is doing and takes nothing new
 *   2. freeze    only the suspending thread is scheduled from here on, on
 *                the boot CPU. The kernel is not preempted, so every other
 *                thread is in user mode or waiting, never inside a driver
 *   3. suspend   drivers stop their devices (DMA and interrupts off)
 *   4. the other CPUs stop for good; PCI configuration space, MSI-X tables,
 *      I/O APIC, MTRRs, clocks and this CPU's registers are saved
 *   5. enter()   the machine sleeps
 *   6. wake: the SMP trampoline (arch.S, at 0x8000) is also the wake vector:
 *      real mode -> long mode on our page tables -> s3_wake_c, which loads
 *      GDT, IDT, TSS and the MSRs with cpu.c's cpu_load, as at boot, and
 *      returns into the middle of 5.
 *   7. everything back in the opposite order; the other CPUs start as at boot.
 *
 * A device that a driver owns without having registered power management
 * makes s3_blocked() name it: then we do not even try.
 */
#include "core.h"

#define TRAMPOLINE 0x8000ull

extern int s3_save_and_enter(u64 *save_rsp, void (*enter)(void));
extern void s3_wake_return(u64 rsp) __attribute__((noreturn));

/* ---- drivers --------------------------------------------------------------------------- */
static pm_dev_t *pm_list;                      /* sorted by order: storage first, resumed first */

void pm_register(pm_dev_t *p)
{
    pm_dev_t **pp = &pm_list;
    while (*pp && (*pp)->order <= p->order) pp = &(*pp)->next;
    p->next = *pp;
    *pp = p;
}

/* Is the screen (of the text console at least) the firmware's framebuffer, on
 * an adapter no driver of ours can set up again? */
static int firmware_screen(void)
{
    const fb_info_t *f = fb_get();
    if (!f) return 0;
    for (int i = 0; i < display_count(); i++) { display_t *d = display_get(i); if (d && d->boot_display && strcmp(d->name, "gop0")) return 0; }
    for (int i = 0; i < pci_count(); i++) {                         /* e.g. virtio-vga: the driver knows its VGA half too */
        pci_dev_t *d = pci_get(i);
        for (int b = 0; b < 6; b++)
            if (d->driver && d->class_code == 3 && d->bar[b] && !(d->bar_flags[b] & PCI_BAR_IO) && f->phys >= d->bar[b] && f->phys < d->bar[b] + d->bar_size[b]) return 0;
    }
    return 1;
}

/* Why the machine cannot sleep (1: buf says it), or 0. */
int s3_blocked(char *buf, size_t size)
{
    if (!low_memory_ok) { fmt_snprintf(buf, size, "no memory below 1 MB for the wake-up code"); return 1; }
    if ((u64)kernel_pml4 >> 32) { fmt_snprintf(buf, size, "the page tables are above 4 GB"); return 1; }
    for (pm_dev_t *p = pm_list; p; p = p->next) {
        const char *w = p->blocked ? p->blocked(p->ctx) : NULL;
        if (w) { fmt_snprintf(buf, size, "%s: %s", p->name, w); return 1; }
    }
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *d = pci_get(i);
        int known = !d->driver;
        for (pm_dev_t *p = pm_list; p && !known; p = p->next) known = p->pci == d;
        if (!known) {
            fmt_snprintf(buf, size, "the %s driver (PCI %02x:%02x.%x) cannot restart its device after S3", d->driver->name, d->bus, d->dev, d->fn);
            return 1;
        }
    }
    if (firmware_screen()) {
        fmt_snprintf(buf, size, "the screen is the firmware's (GOP, no display driver of ours) and would stay dark after S3");
        return 1;
    }
    return 0;
}

/* ---- PCI configuration space ------------------------------------------------------------- */
typedef struct { u32 cfg[16]; u16 msi_ctl, msix_ctl, pcie_dev, pcie_dev2, pmcsr; u8 msi, msix, pcie, pm; u32 msi_r[5]; u32 route[3]; u32 *table; u32 n; } pci_save_t;
static pci_save_t *saved;
static u8 elcr[2];

static volatile u32 *msix_table(pci_dev_t *d, u8 cap, u32 n)
{
    u32 t = pci_read32(d, cap + 4);
    int bir = t & 7;
    if (bir > 5 || !d->bar[bir] || (d->bar_flags[bir] & PCI_BAR_IO)) return NULL;
    return map_mmio(d->bar[bir] + (t & ~7u), (size_t)n * 16);
}

static int is_isa_bridge(pci_dev_t *d) { return d->class_code == 6 && d->subclass == 1 && d->vendor_id == 0x8086; }

static int pci_save(void)
{
    if (!saved && !(saved = kzalloc(sizeof *saved * (size_t)pci_count()))) return -1;
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *d = pci_get(i);
        pci_save_t *s = &saved[i];
        for (int r = 0; r < 16; r++) s->cfg[r] = pci_read32(d, (u16)(4 * r));
        s->msi = (u8)pci_find_cap(d, 0x05); s->msix = (u8)pci_find_cap(d, 0x11);
        s->pcie = (u8)pci_find_cap(d, 0x10); s->pm = (u8)pci_find_cap(d, 0x01);
        if (s->msi) { s->msi_ctl = pci_read16(d, s->msi + 2); for (int r = 0; r < 5; r++) s->msi_r[r] = pci_read32(d, (u16)(s->msi + 4 + 4 * r)); }
        if (s->pcie) { s->pcie_dev = pci_read16(d, s->pcie + 8); if ((pci_read16(d, s->pcie + 2) & 15) >= 2) s->pcie_dev2 = pci_read16(d, s->pcie + 0x28); }
        if (is_isa_bridge(d)) { s->route[0] = pci_read32(d, 0x60); s->route[1] = pci_read32(d, 0x68); }   /* PIRQ routing */
        if (s->msix) {
            s->msix_ctl = pci_read16(d, s->msix + 2);
            u32 n = (s->msix_ctl & 0x7FFu) + 1;
            if (s->msix_ctl & 0x8000) {
                volatile u32 *t = msix_table(d, s->msix, n);
                if (!s->table) s->table = kzalloc((size_t)n * 16);
                if (!t || !s->table) return -1;
                s->n = n;
                for (u32 k = 0; k < n * 4; k++) s->table[k] = t[k];
            } else s->n = 0;
        }
    }
    elcr[0] = inb(0x4D0); elcr[1] = inb(0x4D1);
    return 0;
}

static void pci_restore(void)
{
    outb(0x4D0, elcr[0]); outb(0x4D1, elcr[1]);
    for (int i = 0; i < pci_count(); i++) {            /* bridges come before what is behind them */
        pci_dev_t *d = pci_get(i);
        pci_save_t *s = &saved[i];
        if (pci_read32(d, 0) != s->cfg[0]) { kprintf("[suspend] PCI %02x:%02x.%x does not answer after waking\n", d->bus, d->dev, d->fn); continue; }
        if (d->class_code == 6 && d->subclass == 0) continue;                       /* the host bridge is the firmware's */
        if (is_isa_bridge(d)) { pci_write32(d, 0x60, s->route[0]); pci_write32(d, 0x68, s->route[1]); }
        if (s->pm && (pci_read16(d, s->pm + 4) & 3)) { pci_write16(d, s->pm + 4, (u16)(pci_read16(d, s->pm + 4) & ~3)); udelay(10000); }   /* D0 */
        pci_write16(d, 4, 0);
        pci_write32(d, 0x0C, s->cfg[3]);
        int bars = d->header_type == 1 ? 2 : d->header_type == 0 ? 6 : 0;
        for (int b = 0; b < bars; b++) pci_write32(d, (u16)(0x10 + 4 * b), s->cfg[4 + b]);
        if (d->header_type == 1) {                                                  /* bus numbers, windows */
            pci_write32(d, 0x18, s->cfg[6]);
            pci_write16(d, 0x1C, (u16)s->cfg[7]);
            for (int r = 8; r < 13; r++) pci_write32(d, (u16)(4 * r), s->cfg[r]);
        } else pci_write32(d, 0x30, s->cfg[12]);
        pci_write32(d, 0x3C, s->cfg[15]);
        if (s->pcie) { pci_write16(d, s->pcie + 8, s->pcie_dev); if (s->pcie_dev2) pci_write16(d, s->pcie + 0x28, s->pcie_dev2); }
        if (s->msi) { for (int r = 0; r < ((s->msi_ctl & 0x100) ? 5 : (s->msi_ctl & 0x80) ? 3 : 2); r++) pci_write32(d, (u16)(s->msi + 4 + 4 * r), s->msi_r[r]); pci_write16(d, s->msi + 2, s->msi_ctl); }
        pci_write16(d, 4, (u16)s->cfg[1]);
        if (s->msix && s->n) {
            volatile u32 *t = msix_table(d, s->msix, s->n);
            pci_write16(d, s->msix + 2, (u16)(s->msix_ctl | 0x4000));                /* masked while the table is written */
            for (u32 k = 0; t && k < s->n * 4; k++) t[k] = s->table[k];
            pci_write16(d, s->msix + 2, s->msix_ctl);
        }
    }
}

/* ---- memory types (MTRR, PAT): the same on every CPU, as before ------------------------------- */
#define N_FIXED 11
static const u16 fixed_msr[N_FIXED] = { 0x250, 0x258, 0x259, 0x268, 0x269, 0x26A, 0x26B, 0x26C, 0x26D, 0x26E, 0x26F };
static u64 mtrr_def, mtrr_var[32], mtrr_fix[N_FIXED];
static int mtrr_n = -1, mtrr_has_fixed;

static void mtrr_save(void)
{
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 12))) return;
    u64 cap = rdmsr(0xFE);
    mtrr_n = (int)(cap & 0xFF) > 16 ? 16 : (int)(cap & 0xFF);
    mtrr_has_fixed = (cap >> 8) & 1;
    mtrr_def = rdmsr(0x2FF);
    for (int i = 0; i < 2 * mtrr_n; i++) mtrr_var[i] = rdmsr(0x200 + (u32)i);
    for (int i = 0; mtrr_has_fixed && i < N_FIXED; i++) mtrr_fix[i] = rdmsr(fixed_msr[i]);
}

static void mtrr_load(void)                                         /* interrupts off */
{
    if (mtrr_n < 0) return;
    int same = rdmsr(0x2FF) == mtrr_def;
    for (int i = 0; same && i < 2 * mtrr_n; i++) same = rdmsr(0x200 + (u32)i) == mtrr_var[i];
    for (int i = 0; same && mtrr_has_fixed && i < N_FIXED; i++) same = rdmsr(fixed_msr[i]) == mtrr_fix[i];
    if (same) return;                                               /* the firmware has done it */
    u64 cr0, cr3;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0; wbinvd" : : "r"((cr0 | (1ull << 30)) & ~(1ull << 29)) : "memory");   /* caches off */
    wrmsr(0x2FF, mtrr_def & ~0xC00ull);
    for (int i = 0; i < 2 * mtrr_n; i++) wrmsr(0x200 + (u32)i, mtrr_var[i]);
    for (int i = 0; mtrr_has_fixed && i < N_FIXED; i++) wrmsr(fixed_msr[i], mtrr_fix[i]);
    wrmsr(0x2FF, mtrr_def);
    __asm__ volatile("wbinvd; mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
}

/* ---- this CPU --------------------------------------------------------------------------------- */
static u64 wake_rsp, wake_cr0, wake_cr4;
static u64 tsc_at_sleep;
static u8 wake_fpu[512] __attribute__((aligned(16)));
static u8 wake_stack[8192] __attribute__((aligned(16)));

/* The time stamp counter may have been reset: it never runs backwards for
 * programs (QueryPerformanceCounter reads it directly). */
static void tsc_forward(void) { u64 now = rdtsc_(); if (now < tsc_at_sleep) tsc_shift((s64)(tsc_at_sleep - now)); }

/* From the trampoline: long mode, our page tables, a stack of its own; nothing else is ours yet. */
static void WINAPI s3_wake_c(u64 arg)
{
    (void)arg;
    mtrr_load();
    mm_load_pat();
    cpu_init_ap(0);                                                 /* GDT, IDT, TSS, GS base, EFER, STAR ... as at boot */
    cpus[0].online = 1;
    __asm__ volatile("mov %0, %%cr4" : : "r"(wake_cr4));
    __asm__ volatile("mov %0, %%cr0" : : "r"(wake_cr0));
    cpu_set_rsp0(current_thread()->kstack_top);
    wrmsr(MSR_KERNEL_GS_BASE, current_thread()->teb);
    __asm__ volatile("fninit; fxrstor %0" : : "m"(wake_fpu));
    tsc_forward();
    s3_wake_return(wake_rsp);
}

/* Any CPU after the first, at its start (smp.c ap_main) and after S3: memory types like the boot CPU (its clock: tsc_match). */
void cpu_match_boot(void) { mtrr_load(); mm_load_pat(); }

u32 s3_wake_vector(void) { return (u32)TRAMPOLINE; }

static void arm_wake_vector(void)
{
    size_t len = (size_t)(ap_trampoline_end - ap_trampoline_start);
    u8 *tr = (u8 *)TRAMPOLINE;
    memcpy(tr, ap_trampoline_start, len);
    u64 *data = (u64 *)(tr + len - 32);                             /* cr3, stack, entry, argument */
    data[0] = (u64)kernel_pml4;
    data[1] = (u64)(wake_stack + sizeof wake_stack);
    data[2] = (u64)s3_wake_c;
    data[3] = 0;
}

/* ---- the clock on the board ---------------------------------------------------------------------- */
static u8 cmos(u8 r) { outb(0x70, r | 0x80); return inb(0x71); }
u8   cmos_read(u8 r) { u64 f = irq_save(); u8 v = cmos(r); outb(0x70, 0x0D); irq_restore(f); return v; }
void cmos_write(u8 r, u8 v) { u64 f = irq_save(); outb(0x70, r | 0x80); outb(0x71, v); outb(0x70, 0x0D); irq_restore(f); }

/* Seconds since 1970 by the RTC (only differences are used). */
u64 rtc_seconds(void)
{
    u8 a[7], b[7];
    static const u8 reg[7] = { 0, 2, 4, 7, 8, 9, 0x0B };
    for (int tries = 0; tries < 50; tries++) {
        for (int i = 0; i < 100000 && (cmos_read(0x0A) & 0x80); i++) cpu_relax();      /* being updated */
        for (int i = 0; i < 7; i++) a[i] = cmos_read(reg[i]);
        for (int i = 0; i < 7; i++) b[i] = cmos_read(reg[i]);
        if (!memcmp(a, b, 7)) break;
    }
    int pm = a[2] & 0x80;
    a[2] &= 0x7F;
    if (!(a[6] & 4)) for (int i = 0; i < 6; i++) a[i] = (u8)((a[i] >> 4) * 10 + (a[i] & 15));   /* BCD */
    if (!(a[6] & 2)) a[2] = (u8)(a[2] % 12 + (pm ? 12 : 0));
    int y = 2000 + a[5], m = a[4], d = a[3];
    y -= m <= 2;
    int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (u64)(era * 146097 + doe - 719468) * 86400 + (u64)a[2] * 3600 + (u64)a[1] * 60 + a[0];
}

/* ---- all of it --------------------------------------------------------------------------------------- */
/* A driver refused: it and those before it go on as if nothing had been. */
static void undo(int stage)
{
    if (stage == 2)
        for (pm_dev_t *p = pm_list; p; p = p->next) if (p->stage == 2) { if (p->resume) p->resume(p->ctx); p->stage = 1; }
    if (stage == 2) sched_thaw();
    for (pm_dev_t *p = pm_list; p; p = p->next) if (p->stage == 1) { if (p->thaw) p->thaw(p->ctx); p->stage = 0; }
}

/* Drivers from the last order to the first (the disks stay longest). */
static pm_dev_t *last_with_stage(int stage)
{
    pm_dev_t *r = NULL;
    for (pm_dev_t *p = pm_list; p; p = p->next) if (p->stage == stage) r = p;
    return r;
}

/* Sleep. prepare() runs last with interrupts on, enter() with everything
 * off (it returns if the machine did not fall asleep), woke() first when it is
 * back, awake() with interrupts on again but before the devices. Returns 0 after a sleep, -1 if the machine never slept (buf: why). */
int s3_run(int (*prepare)(void), void (*enter)(void), void (*woke)(int slept), void (*awake)(int slept), char *buf, size_t size)
{
    for (pm_dev_t *p = pm_list; p; p = p->next) p->stage = 0;
    /* 1. threads run: finish, take nothing new */
    for (pm_dev_t *p; (p = last_with_stage(0)); p->stage = 1)
        if (p->quiesce && p->quiesce(p->ctx)) { fmt_snprintf(buf, size, "%s is busy", p->name); p->stage = 1; undo(1); return -1; }
    /* 2. nobody but us, on the boot CPU */
    if (sched_freeze()) { fmt_snprintf(buf, size, "a CPU did not become idle"); sched_thaw(); undo(1); return -1; }
    /* 3. devices */
    for (pm_dev_t *p; (p = last_with_stage(1)); p->stage = 2)
        if (p->suspend && p->suspend(p->ctx)) { fmt_snprintf(buf, size, "%s could not be stopped", p->name); p->stage = 2; undo(2); return -1; }
    if (pci_save() || prepare()) { fmt_snprintf(buf, size, "the firmware's preparation failed"); awake(0); undo(2); return -1; }
    /* 4. the other CPUs, then ours */
    mtrr_save();
    smp_park();
    u64 rtc0 = rtc_seconds(), ft0 = filetime_now(), fl = irq_save();
    timer_suspend();
    arm_wake_vector();
    __asm__ volatile("mov %%cr0, %0" : "=r"(wake_cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(wake_cr4));
    __asm__ volatile("fxsave %0" : "=m"(wake_fpu));
    tsc_at_sleep = rdtsc_();
    /* 5. */
    int slept = s3_save_and_enter(&wake_rsp, enter);
    /* 7. */
    serial_init();
    woke(slept);
    timer_resume();
    if (slept) pci_restore();
    irq_restore(fl);
    awake(slept);
    /* the clock: what the board's clock counted, if ours missed it */
    s64 secs = (s64)(rtc_seconds() - rtc0), ours = (s64)((filetime_now() - ft0) / 10000000ull);
    if (secs >= 0 && (secs - ours > 2 || ours - secs > 2)) boot.boot_filetime += (u64)((secs - ours) * 10000000ll);
    smp_unpark();
    for (pm_dev_t *p = pm_list; p; p = p->next) {
        if (p->resume && p->resume(p->ctx)) kprintf("[suspend] %s did not come back\n", p->name);
        p->stage = 1;
    }
    sched_thaw();
    for (pm_dev_t *p = pm_list; p; p = p->next) { if (p->thaw) p->thaw(p->ctx); p->stage = 0; }
    if (!slept) { fmt_snprintf(buf, size, "the machine did not enter S3"); return -1; }
    return 0;
}
