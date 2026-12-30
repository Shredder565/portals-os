/*
 * smp.c - starting the other CPUs (application processors).
 *
 * ACPI's MADT lists the enabled CPUs by local APIC id. For each one we copy
 * the 16-bit start code (arch.S ap_trampoline) to 0x8000, below 1 MB where a
 * CPU coming out of reset can run it, fill in its data block (our page
 * tables, a stack, the 64-bit entry point) and send the INIT - SIPI - SIPI
 * sequence. The CPU switches to protected mode, then long mode on our page
 * tables, and calls ap_main(): its own GDT/TSS, the shared IDT, SYSCALL
 * MSRs, its local APIC timer, and finally its idle thread. From then on it
 * takes threads from the shared run queue like the boot CPU.
 *
 * TLB shootdown: when the page tables of a process change in a way that
 * removes or reduces access, the other CPUs running that process reload
 * their TLB (an IPI) before the freed pages can be reused.
 */
#include "core.h"

#define TRAMPOLINE 0x8000ull
#define VEC_TLB 0x33

static volatile int ap_ready;
static volatile u64 tlb_seq;                   /* the newest request */

void sched_start_ap(void);

static void tlb_ipi(int v, void *ctx)
{
    (void)v; (void)ctx;
    u64 seq = __atomic_load_n(&tlb_seq, __ATOMIC_SEQ_CST);      /* read before the flush: it covers everything up to here */
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    __atomic_store_n(&this_cpu()->tlb_done, seq, __ATOMIC_SEQ_CST);
}

/* Flush the TLB of every other CPU that may run process p (p NULL: all).
 * Call without spinlocks held and with interrupts on. One at a time: a CPU
 * that waits for its turn still answers the others' requests. There is no
 * giving up: the pages are reused afterwards, and a CPU that still has the
 * old translation would read and write someone else's memory. (There was a
 * limit of a second once. A virtual machine whose host stops it for that
 * long ran into it, and late answers counted for the next request.) */
void tlb_shootdown(process_t *p)
{
    static volatile u32 busy;
    if (n_cpus < 2) return;
    while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) while (busy) cpu_relax();
    percpu_t *me = this_cpu();
    u64 seq = __atomic_add_fetch(&tlb_seq, 1, __ATOMIC_SEQ_CST);
    u32 asked = 0;
    for (int i = 0; i < n_cpus; i++) {
        percpu_t *c = &cpus[i];
        if (!c->online || c == me) continue;
        thread_t *t = c->current;
        if (p && (!t || t->proc != p)) continue;
        asked |= 1u << i;
        lapic_send_ipi(c->apic_id, 0x4000 | VEC_TLB);
    }
    for (int i = 0; i < n_cpus; i++) {
        if (!(asked & 1u << i)) continue;
        for (u64 spins = 1; cpus[i].tlb_done < seq; spins++) {
            extern int panicking;
            if (panicking || !cpus[i].online) break;                       /* stopped for good, or parked (it flushes when it comes back) */
            if (!(spins & 0xFFFFFF)) lapic_send_ipi(cpus[i].apic_id, 0x4000 | VEC_TLB);     /* lost? ask again */
            cpu_relax();
        }
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

/* 64-bit entry of an application processor (from the trampoline). */
static u64 ap_tops[MAX_CPUS];                      /* their boot stacks: the idle threads live there */
static u8 ap_started[MAX_CPUS];
int low_memory_ok;

/* The time-stamp counters of all CPUs must agree: programs read them directly (QueryPerformanceCounter), and a thread
 * that changes the CPU must not see time go back. While a CPU starts, the boot CPU keeps writing its counter to
 * bsp_tsc (start_cpu); the new one compares. What it reads is always a little old, so our counter must be ahead by the
 * time the value took to arrive: the smallest difference is that time plus what the counters really differ. Firmware
 * or a wake-up from S3 (counters start at 0, the boot CPU's is set forward first) can leave them far apart. */
static volatile u64 bsp_tsc;
static s64 tsc_moved[MAX_CPUS];
static void tsc_match(int id)
{
    tsc_moved[id] = 0;
    for (int round = 0; round < 4; round++) {
        s64 least = 0;
        u64 last = 0;
        int seen = 0;
        for (u32 spins = 0; seen < 500 && spins < 5000000; spins++) {
            u64 theirs = bsp_tsc;
            __asm__ volatile("lfence" ::: "memory");
            u64 ours = rdtsc_();
            if (!theirs || theirs == last) { cpu_relax(); continue; }
            last = theirs;
            s64 diff = (s64)(ours - theirs);
            if (!seen++ || diff < least) least = diff;
        }
        if (seen < 500 || (least >= 0 && least < (s64)(g_tsc_hz / 50000))) return;       /* (20 us: a slow way, not a wrong clock) */
        tsc_shift(-least);
        tsc_moved[id] -= least;
    }
}

/* The slot (cpus[id], its stack) belongs to the CPU that takes it here, before anything else. One that comes after we gave
 * it up finds the slot closed and stops: two CPUs in one slot would be the end of everything. */
static volatile u32 ap_slot;                       /* 0 closed, 1 open, 2 taken */
static int slot_from(u32 from, u32 to) { return __atomic_compare_exchange_n(&ap_slot, &from, to, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }

static void WINAPI ap_main(u64 id)
{
    if (!slot_from(1, 2)) for (;;) __asm__ volatile("cli; hlt");
    cpu_match_boot();                              /* memory types (PAT, MTRR after S3) */
    tsc_match((int)id);
    cpu_init_ap((int)id);
    cpus[id].apic_id = lapic_id();
    timer_init_ap();
    __asm__ volatile("fninit");
    u32 mxcsr = 0x1F80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
    ap_ready = 1;
    if (ap_started[id]) sched_restart_ap();        /* after S3: its idle thread exists */
    ap_started[id] = 1;
    sched_start_ap();                              /* becomes this CPU's idle thread */
}

static int low_page_free(u64 addr)
{
    for (u8 *p = boot.mmap; p + boot.desc_size <= boot.mmap + boot.mmap_size; p += boot.desc_size) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)p;
        if (addr >= d->PhysicalStart && addr < d->PhysicalStart + d->NumberOfPages * PAGE_SIZE)
            return d->Type == EfiConventionalMemory || d->Type == EfiBootServicesCode ||
                   d->Type == EfiBootServicesData || d->Type == EfiLoaderData || d->Type == EfiLoaderCode;
    }
    return 0;
}

/* Copy the start code to 0x8000 for CPU number id and send INIT - SIPI - SIPI. */
static int start_cpu(u32 apic, int id)
{
    size_t len = (size_t)(ap_trampoline_end - ap_trampoline_start);
    u8 *tr = (u8 *)TRAMPOLINE;
    memcpy(tr, ap_trampoline_start, len);
    u64 *data = (u64 *)(tr + len - 32);        /* cr3, stack, entry, argument */
    data[0] = (u64)kernel_pml4;
    data[1] = ap_tops[id];
    data[2] = (u64)ap_main;
    data[3] = (u64)id;
    ap_ready = 0;
    ap_slot = 1;
    lapic_send_ipi(apic, 0x4500);              /* INIT */
    udelay(10000);
    for (int k = 0; k < 2 && !ap_ready; k++) {
        lapic_send_ipi(apic, 0x4600 | (u32)(TRAMPOLINE >> 12));   /* STARTUP at 0x8000 */
        for (u64 end = rdtsc_() + g_tsc_hz / 5; !ap_ready && rdtsc_() < end; ) bsp_tsc = rdtsc_();      /* 200 ms; tsc_match reads it */
        if (ap_slot == 2) break;                   /* it is on its way: no second STARTUP */
    }
    if (!ap_ready && !slot_from(1, 0))             /* it has begun: it will get there (a busy host under a virtual machine) */
        for (u64 end = rdtsc_() + 10 * g_tsc_hz; !ap_ready && rdtsc_() < end; ) bsp_tsc = rdtsc_();
    if (!ap_ready) {
        lapic_send_ipi(apic, 0x4500);              /* back to waiting for a STARTUP, wherever it is */
        udelay(10000);
    }
    bsp_tsc = 0;
    if (ap_ready && tsc_moved[id]) kprintf("[portals] SMP: CPU %d's time-stamp counter moved by %lld to match\n", id, tsc_moved[id]);
    return ap_ready ? 0 : -1;
}

/* ---- S3 (suspend.c): the others stop where they are idle ... ---- */
#define VEC_PARK 0x34
static volatile u32 parked;
static void park_ipi(int v, void *ctx)
{
    (void)v; (void)ctx;
    this_cpu()->online = 0;
    __asm__ volatile("wbinvd" ::: "memory");
    __atomic_add_fetch(&parked, 1, __ATOMIC_SEQ_CST);
    for (;;) __asm__ volatile("cli; hlt");         /* until INIT, or the power goes */
}

void smp_park(void)
{
    u32 want = 0;
    parked = 0;
    for (int i = 1; i < n_cpus; i++) if (cpus[i].online) { want++; lapic_send_ipi(cpus[i].apic_id, 0x4000 | VEC_PARK); }
    for (u64 end = tick_ms() + 1000; parked < want && tick_ms() < end; ) cpu_relax();
}

/* ... and start again as after a reset. */
void smp_unpark(void)
{
    for (int i = 1; i < n_cpus; i++)
        if (start_cpu(cpus[i].apic_id, i)) kprintf("[portals] SMP: CPU %d did not come back\n", i);
}

void smp_init(void)
{
    low_memory_ok = low_page_free(TRAMPOLINE);
    if (acpi_n_cpus < 2) return;
    if (!low_memory_ok) { kprintf("[portals] SMP: no free memory at 0x8000; using one CPU\n"); return; }
    irq_register(VEC_TLB, tlb_ipi, NULL);
    irq_register(VEC_PARK, park_ipi, NULL);
    u32 bsp = cpus[0].apic_id;
    int next = 1;
    for (int i = 0; i < acpi_n_cpus && next < MAX_CPUS; i++) {
        u32 apic = acpi_cpu_apic_ids[i];
        if (apic == bsp) continue;
        u64 top;
        if (!kstack_alloc(4, &top)) break;
        ap_tops[next] = top;
        if (start_cpu(apic, next)) { kprintf("[portals] SMP: CPU with APIC id %u did not start\n", apic); continue; }
        next++;
        n_cpus = next;
    }
    kprintf("[portals] SMP: %d CPUs running (INIT-SIPI-SIPI, trampoline at 0x%llx)\n", n_cpus, TRAMPOLINE);
}
