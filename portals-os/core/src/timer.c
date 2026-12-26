/*
 * timer.c - time: the local APIC timer, the I/O APIC, and clocks.
 *
 *   - The old 8259 PIC is remapped out of the way and fully masked.
 *   - The local APIC timer interrupts 1000 times a second (VEC_TIMER). Each
 *     tick counts one millisecond (GetTickCount, Sleep) and polls the serial
 *     port for input.
 *   - We measure how fast the APIC timer and the CPU time stamp counter
 *     (TSC, used for QueryPerformanceCounter) run against a clock of known
 *     speed: the ACPI power-management timer (3.579545 MHz) if the machine
 *     has one, else channel 2 of the old PIT (1.193182 MHz).
 *   - The I/O APIC delivers device interrupts (the PS/2 keyboard's IRQ 1).
 */
#include "core.h"

volatile u64 g_ticks;
u64 g_tsc_hz;
int timer_running;
static volatile u32 *lapic;
static int x2apic;
static u64 tsc0;
static u32 apic_counts_ms;
static volatile u32 *ioapic;

u64 rdtsc_(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((u64)hi << 32) | lo; }

/* Local APIC registers: memory-mapped (xAPIC) or MSRs (x2APIC mode). */
static u32 lapic_read(u32 reg) { return x2apic ? (u32)rdmsr(0x800 + (reg >> 4)) : lapic[reg / 4]; }
static void lapic_write(u32 reg, u32 v) { if (x2apic) wrmsr(0x800 + (reg >> 4), v); else lapic[reg / 4] = v; }
void lapic_eoi(void) { lapic_write(0xB0, 0); }
u32 lapic_id(void) { return x2apic ? lapic_read(0x20) : lapic_read(0x20) >> 24; }

/* Send an inter-processor interrupt (fixed vector, INIT, SIPI, NMI...). */
void lapic_send_ipi(u32 apic_id, u32 icr_low)
{
    if (!lapic && !x2apic) return;
    if (x2apic) { wrmsr(0x830, ((u64)apic_id << 32) | icr_low); return; }
    lapic_write(0x310, apic_id << 24);
    lapic_write(0x300, icr_low);
    for (int i = 0; i < 100000 && (lapic_read(0x300) & (1 << 12)); i++) cpu_relax();
}

#define LAPIC_ID      0x20
#define LAPIC_TPR     0x80
#define LAPIC_SVR     0xF0
#define LAPIC_LVT_TMR 0x320
#define LAPIC_TMR_INIT 0x380
#define LAPIC_TMR_CUR  0x390
#define LAPIC_TMR_DIV  0x3E0

static void pic_disable(void)
{
    /* Remap the PIC to vectors 0x20-0x2F (away from CPU exceptions), then mask it. */
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
}

/* ---- reference clocks for calibration ----------------------------------- */
static u32 pm_read(void) { return inl(acpi_pm_timer_port) & (acpi_pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu); }

/* Busy-wait about `ms` milliseconds on the ACPI PM timer or the PIT, and
 * report how much the TSC and the APIC timer advanced meanwhile. */
static const char *measure(u32 ms, u64 *tsc_delta, u32 *apic_delta)
{
    const char *src;
    lapic_write(LAPIC_TMR_INIT, 0xFFFFFFFF);
    u32 a0 = lapic_read(LAPIC_TMR_CUR);
    u64 t0 = rdtsc_();
    if (acpi_pm_timer_port) {
        src = "ACPI PM timer";
        u32 mask = acpi_pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
        u32 want = (u32)(3579545ull * ms / 1000), start = pm_read();
        while (((pm_read() - start) & mask) < want) ;
    } else {
        src = "PIT";
        u16 count = (u16)(1193182ull * ms / 1000);          /* ms <= 54 */
        outb(0x61, (inb(0x61) & ~0x02) | 0x01);              /* gate on, speaker off */
        outb(0x43, 0xB0);                                    /* channel 2, mode 0 */
        outb(0x42, (u8)count); outb(0x42, (u8)(count >> 8));
        u8 v = inb(0x61) & ~0x01;
        outb(0x61, v); outb(0x61, v | 1);                    /* restart counting */
        t0 = rdtsc_(); a0 = lapic_read(LAPIC_TMR_CUR);
        for (u32 i = 0; i < 100000000 && !(inb(0x61) & 0x20); i++) ;
    }
    *tsc_delta = rdtsc_() - t0;
    *apic_delta = a0 - lapic_read(LAPIC_TMR_CUR);
    return src;
}

void timer_init(void)
{
    pic_disable();

    u64 base = rdmsr(0x1B);                                  /* IA32_APIC_BASE */
    x2apic = (base & (1 << 10)) != 0;
    if (!(base & (1 << 11))) wrmsr(0x1B, base | (1 << 11));  /* enable the local APIC */
    lapic = (volatile u32 *)map_mmio(acpi_lapic_base ? acpi_lapic_base : (base & ~0xFFFull), 4096);
    if (acpi_ioapic_base) ioapic = (volatile u32 *)map_mmio(acpi_ioapic_base, 4096);
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    cpus[0].apic_id = lapic_id();
    lapic_write(LAPIC_TMR_DIV, 0x3);                         /* divide by 16 */
    lapic_write(LAPIC_LVT_TMR, 1 << 16);                     /* masked while we measure */

    u64 tsc_d; u32 apic_d;
    const char *src = measure(50, &tsc_d, &apic_d);
    g_tsc_hz = tsc_d * 20;
    u32 apic_per_ms = apic_d / 50;
    if (g_tsc_hz < 1000000) g_tsc_hz = 1000000;
    if (apic_per_ms < 10) apic_per_ms = 10000;               /* nonsense measurement: guess */
    tsc0 = rdtsc_();

    lapic_write(LAPIC_LVT_TMR, VEC_TIMER | (1 << 17));       /* periodic */
    lapic_write(LAPIC_TMR_INIT, apic_per_ms);
    apic_counts_ms = apic_per_ms;
    timer_running = 1;
    kprintf("[portals] timer: local APIC%s, 1000 Hz (%u counts/ms); TSC %llu MHz; calibrated with the %s\n",
            x2apic ? " (x2APIC mode)" : "", apic_per_ms, g_tsc_hz / 1000000, src);
}

/* The other CPUs: same timer setup, using the boot CPU's calibration. */
void timer_init_ap(void)
{
    u64 base = rdmsr(0x1B), want = base | (1 << 11) | (x2apic ? (1 << 10) : 0);
    if (base != want) wrmsr(0x1B, want);
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lapic_write(LAPIC_TMR_DIV, 0x3);
    lapic_write(LAPIC_LVT_TMR, VEC_TIMER | (1 << 17));
    lapic_write(LAPIC_TMR_INIT, apic_counts_ms);
}

/* ---- I/O APIC: route an interrupt to a vector on the boot CPU ------------ */
static u32 ioapic_read(u32 reg) { ioapic[0] = reg; return ioapic[4]; }
static void ioapic_write(u32 reg, u32 v) { ioapic[0] = reg; ioapic[4] = v; }

void ioapic_route_gsi(u32 gsi, u8 vector, int level, int low)
{
    if (!ioapic) return;
    u32 max = (ioapic_read(1) >> 16) & 0xFF;
    if (gsi < acpi_ioapic_gsi_base || gsi - acpi_ioapic_gsi_base > max) return;
    u32 idx = 0x10 + 2 * (gsi - acpi_ioapic_gsi_base);
    ioapic_write(idx + 1, cpus[0].apic_id << 24);
    ioapic_write(idx, vector | (low ? 1 << 13 : 0) | (level ? 1 << 15 : 0));
}

void ioapic_route(u32 isa_irq, u8 vector)
{
    int low, level;
    u32 gsi = acpi_isa_irq(isa_irq, &low, &level);
    ioapic_route_gsi(gsi, vector, level, low);
}

/* ---- S3 (suspend.c) ---------------------------------------------------- */
static u32 ioapic_save[2 * 256];

void timer_suspend(void)
{
    if (!ioapic) return;
    u32 max = (ioapic_read(1) >> 16) & 0xFF;
    for (u32 i = 0; i < 2 * (max + 1); i++) ioapic_save[i] = ioapic_read(0x10 + i);
}

/* Interrupt controllers and the tick, as timer_init left them (no new calibration). */
void timer_resume(void)
{
    pic_disable();
    timer_init_ap();                                         /* this CPU's local APIC */
    if (!ioapic) return;
    u32 max = (ioapic_read(1) >> 16) & 0xFF;
    for (u32 i = 0; i <= max; i++) {
        ioapic_write(0x11 + 2 * i, ioapic_save[2 * i + 1]);
        ioapic_write(0x10 + 2 * i, ioapic_save[2 * i] & ~(5u << 12));   /* (delivery status, remote IRR: read-only) */
    }
}

/* ---- the tick ---------------------------------------------------------- */
void timer_tick(void)
{
    if (this_cpu()->id != 0) return;          /* the clock counts on the boot CPU */
    /* Timer interrupts that could not be taken in time (interrupts off for over 1 ms, a busy host under a virtual
     * machine) are lost, not queued: the time-stamp counter says how many milliseconds really passed. Without this
     * GetTickCount runs slow then, and every Sleep takes too long. Seconds at once are a suspended machine: not counted. */
    static u64 at;                            /* the counter's value g_ticks stands for */
    u64 now = rdtsc_(), per = g_tsc_hz / 1000, n = 1;
    if (!per || !at || now < at - per || now > at + 2000 * per) at = now;
    else {
        n = now > at ? (now - at + per / 2) / per : 0;
        at += n * per;
    }
    g_ticks += n;
    kuser_tick();
    serial_poll();
    if (!kbd_use_irq) kbd_poll();
}

u64 tick_ms(void) { return g_ticks; }

/* Move this CPU's time-stamp counter. IA32_TSC_ADJUST does it exactly; without it, writing the counter loses the
 * moment between reading and writing. */
void tsc_shift(s64 by)
{
    u32 a = 0, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (a >= 7) { a = 7; c = 0; __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d)); } else b = 0;
    if (b & 2) wrmsr(0x3B, rdmsr(0x3B) + (u64)by);
    else wrmsr(0x10, rdtsc_() + (u64)by);
}


void udelay(u64 us)
{
    u64 hz = g_tsc_hz ? g_tsc_hz : 2000000000ull;
    u64 end = rdtsc_() + hz / 1000000 * us;
    while (rdtsc_() < end) __asm__ volatile("pause");
}

u64 filetime_now(void)
{
    u64 per = g_tsc_hz / 10000000;
    return boot.boot_filetime + (rdtsc_() - tsc0) / (per ? per : 1);
}
