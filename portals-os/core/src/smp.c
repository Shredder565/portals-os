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
static volatile u32 tlb_acks;

void sched_start_ap(void);

static void tlb_ipi(int v, void *ctx)
{
    (void)v; (void)ctx;
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    __atomic_add_fetch(&tlb_acks, 1, __ATOMIC_SEQ_CST);
}

/* Flush the TLB of every other CPU that may run process p (p NULL: all).
 * Call without spinlocks held and with interrupts on. */
void tlb_shootdown(process_t *p)
{
    if (n_cpus < 2) return;
    percpu_t *me = this_cpu();
    u32 want = 0;
    tlb_acks = 0;
    for (int i = 0; i < n_cpus; i++) {
        percpu_t *c = &cpus[i];
        if (!c->online || c == me) continue;
        thread_t *t = c->current;
        if (p && (!t || t->proc != p)) continue;
        want++;
        lapic_send_ipi(c->apic_id, 0x4000 | VEC_TLB);
    }
    for (u64 end = rdtsc_() + g_tsc_hz / 10; tlb_acks < want && rdtsc_() < end; ) cpu_relax();
}

/* 64-bit entry of an application processor (from the trampoline). */
static void WINAPI ap_main(u64 id)
{
    cpu_init_ap((int)id);
    cpus[id].apic_id = lapic_id();
    timer_init_ap();
    __asm__ volatile("fninit");
    u32 mxcsr = 0x1F80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
    ap_ready = 1;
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

void smp_init(void)
{
    if (acpi_n_cpus < 2) return;
    if (!low_page_free(TRAMPOLINE)) { kprintf("[portals] SMP: no free memory at 0x8000; using one CPU\n"); return; }
    irq_register(VEC_TLB, tlb_ipi, NULL);
    size_t len = (size_t)(ap_trampoline_end - ap_trampoline_start);
    u8 *tr = (u8 *)TRAMPOLINE;
    u32 bsp = cpus[0].apic_id;
    int next = 1;
    for (int i = 0; i < acpi_n_cpus && next < MAX_CPUS; i++) {
        u32 apic = acpi_cpu_apic_ids[i];
        if (apic == bsp) continue;
        u64 top;
        if (!kstack_alloc(4, &top)) break;
        memcpy(tr, ap_trampoline_start, len);
        u64 *data = (u64 *)(tr + len - 32);        /* cr3, stack, entry, argument */
        data[0] = (u64)kernel_pml4;
        data[1] = top;
        data[2] = (u64)ap_main;
        data[3] = (u64)next;
        ap_ready = 0;
        lapic_send_ipi(apic, 0x4500);              /* INIT */
        udelay(10000);
        for (int k = 0; k < 2 && !ap_ready; k++) {
            lapic_send_ipi(apic, 0x4600 | (u32)(TRAMPOLINE >> 12));   /* STARTUP at 0x8000 */
            for (int w = 0; w < 200 && !ap_ready; w++) udelay(1000);
        }
        if (!ap_ready) { kprintf("[portals] SMP: CPU with APIC id %u did not start\n", apic); continue; }
        next++;
        n_cpus = next;
    }
    kprintf("[portals] SMP: %d CPUs running (INIT-SIPI-SIPI, trampoline at 0x%llx)\n", n_cpus, TRAMPOLINE);
}
