/*
 * cpu.c - GDT, TSS and IDT (one GDT/TSS per CPU), system call MSRs, and
 * what happens on an interrupt or CPU exception.
 *
 * GDT layout (the order SYSCALL/SYSRET need):
 *   0x00 null   0x08 kernel code   0x10 kernel data
 *   0x18 user code (32-bit)  0x20 user data  0x28 user code (64-bit)
 *   0x30 TSS (16 bytes)      0x40 the TEB of a 32-bit thread (FS)
 * The same numbers as on 32-bit Windows, except FS (0x43 here, 0x3B there).
 * Tables, stacks and entry code are named by addresses in the upper half once
 * mm.c has built it (cpu_high): a 32-bit process runs without the kernel's low
 * addresses (arch.S, "The entry section").
 * The TSS holds RSP0 (the running thread's kernel stack, loaded by the CPU
 * on an interrupt from ring 3) and IST1, the double-fault stack, so even a
 * kernel stack overflow ends in a readable panic.
 *
 * CPU exceptions in user mode go to syscall.c (exception_from_user), which
 * hands them to the program's own exception handling (SEH) or ends it.
 */
#include "core.h"

extern char __ImageBase;

percpu_t cpus[MAX_CPUS];
int n_cpus = 1;
static u64 gdts[MAX_CPUS][10] __attribute__((aligned(16)));
static u8  tsss[MAX_CPUS][104] __attribute__((aligned(16)));
static u8  idt[256 * 16] __attribute__((aligned(16)));
static u8  ist_df[MAX_CPUS][4096] __attribute__((aligned(16)));     /* double fault stacks */
static u8  ist_nmi[MAX_CPUS][4096] __attribute__((aligned(16)));

typedef struct __attribute__((packed)) { u16 limit; u64 base; } table_ptr;

u64 entry_delta;                                    /* KENTRY_BASE - where .entry was loaded; 0 until cpu_high() */
static u64 high(const void *p) { return entry_delta ? DMAP_BASE + (u64)p : (u64)p; }

static void set_gate(int v, int ist, int dpl)
{
    u64 a = (u64)(isr_stub_table + v * 16) + entry_delta;
    u8 *g = idt + v * 16;
    g[0] = (u8)a; g[1] = (u8)(a >> 8);
    g[2] = 0x08; g[3] = 0;                       /* kernel code selector */
    g[4] = (u8)ist;
    g[5] = (u8)(0x8E | (dpl << 5));              /* present, interrupt gate */
    g[6] = (u8)(a >> 16); g[7] = (u8)(a >> 24);
    *(u32 *)(g + 8) = (u32)(a >> 32);
    *(u32 *)(g + 12) = 0;
}

void cpu_set_rsp0(u64 top)
{
    *(u64 *)(this_cpu()->tss + 4) = DMAP_BASE + top;                /* (used only when ring 3 runs: isr_common takes DMAP_BASE off again) */
}

/* ---- extended state (AVX, AVX-512) ----------------------------------------------
 * What the CPU has and the kernel saves on a thread switch. The first CPU decides (cpu_load);
 * programs see it in CPUID.OSXSAVE + XGETBV and in KUSER_SHARED_DATA. Only x87, SSE, AVX and
 * AVX-512 are turned on: whatever is not in XCR0, a program cannot use (it gets #UD). The kernel
 * itself uses SSE only, so an interrupt saves just the FXSAVE part (arch.S) and the upper halves
 * stay in the registers. */
u32 xsave_mask, fpu_size = 512;
u32 xstate_off[8], xstate_len[8];
static int xstate_known;

static void cpuidx(u32 leaf, u32 sub, u32 r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static void xstate_enable(void)
{
    u32 r[4], max;
    if (!xstate_known) {
        xstate_known = 1;
        cpuidx(0, 0, r);
        max = r[0];
        cpuidx(1, 0, r);
        if (max >= 0xD && (r[2] & (1u << 26))) {                    /* XSAVE */
            int avx = (r[2] >> 28) & 1;
            cpuidx(0xD, 0, r);
            u32 can = r[0];
            if ((can & 3) == 3) {
                xsave_mask = 3 | (avx ? can & 4 : 0);
                u32 f[4];
                cpuidx(7, 0, f);
                if ((xsave_mask & 4) && (f[1] & (1u << 16)) && (can & 0xE0) == 0xE0) xsave_mask |= 0xE0;   /* AVX-512: all three parts or none */
            }
        }
    }
    if (!xsave_mask) return;
    u64 cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | (1ull << 18)));     /* OSXSAVE: before XSETBV */
    __asm__ volatile("xsetbv" : : "c"(0), "a"(xsave_mask), "d"(0));
    if (fpu_size == 512) {                                          /* the size for what XCR0 says now */
        cpuidx(0xD, 0, r);
        fpu_size = r[1] < 576 ? 576 : r[1];
        for (int i = 2; i < 8; i++) if (xsave_mask & (1u << i)) { cpuidx(0xD, (u32)i, r); xstate_len[i] = r[0]; xstate_off[i] = r[1]; }
    }
}

/* The state a new thread begins with: everything in its initial configuration. */
void fpu_init_state(u8 *area)
{
    memset(area, 0, fpu_size);
    *(u16 *)area = 0x37F;                                           /* FCW: exceptions masked, extended precision (our C runtime's math needs it) */
    *(u32 *)(area + 24) = 0x1F80;                                   /* MXCSR */
    if (xsave_mask) *(u64 *)(area + 512) = 3;                       /* XSTATE_BV: x87 and SSE from the area, the rest initial */
}

static int b1_sep(void) { u32 r[4]; cpuidx(1, 0, r); return (r[3] >> 11) & 1; }

/* Load this CPU's GDT, TSS, the shared IDT, and turn on what we use. */
static void cpu_load(int id)
{
    u64 *gdt = gdts[id];
    u8 *tss = tsss[id];
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFull;              /* kernel code, 64-bit */
    gdt[2] = 0x00CF92000000FFFFull;              /* kernel data */
    gdt[3] = 0x00CFFA000000FFFFull;              /* user code, 32-bit (placeholder) */
    gdt[4] = 0x00CFF2000000FFFFull;              /* user data */
    gdt[5] = 0x00AFFA000000FFFFull;              /* user code, 64-bit */
    gdt[8] = 0; gdt[9] = 0;                      /* FS of 32-bit threads: cpu_user32 */
    u64 t = high(tss);
    gdt[6] = (104 - 1) | ((t & 0xFFFFFF) << 16) | (0x89ull << 40) | (((t >> 24) & 0xFF) << 56);
    gdt[7] = t >> 32;
    memset(tss, 0, 104);
    *(u64 *)(tss + 36) = high(ist_df[id] + sizeof ist_df[id]);     /* IST1 */
    *(u64 *)(tss + 44) = high(ist_nmi[id] + sizeof ist_nmi[id]);   /* IST2 */
    *(u16 *)(tss + 102) = 104;                                      /* no I/O permission bitmap */

    table_ptr g = { 10 * 8 - 1, high(gdt) };
    gdt_load(&g, 0x08, 0x10);
    __asm__ volatile("ltr %w0" : : "r"(0x30));
    table_ptr i = { sizeof idt - 1, high(idt) };
    __asm__ volatile("lidt %0" : : "m"(i));

    percpu_t *c = &cpus[id];
    c->self = c;
    c->fs32 = 0;
    c->id = (u32)id;
    c->tss = tss;
    wrmsr(MSR_GS_BASE, high(c));
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    /* CR0.WP: honour read-only pages in ring 0 too. CR4: SSE (OSFXSR,
     * OSXMMEXCPT). EFER: no-execute (if the CPU has it) and SYSCALL. */
    u64 cr0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 | (1ull << 16) | (1ull << 1)) & ~((1ull << 2) | (1ull << 3));   /* WP, MP; no EM, no TS */
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | (1ull << 9) | (1ull << 10)));
    xstate_enable();
    u32 a, b, cc, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(cc), "=d"(d) : "a"(0x80000001), "c"(0));
    u64 efer = rdmsr(0xC0000080) | 1;                                /* SCE */
    if (d & (1u << 20)) efer |= 1ull << 11;                         /* NXE */
    wrmsr(0xC0000080, efer);
    /* STAR: sysret base 0x18 with RPL 3, syscall CS 0x08. The RPL matters: Intel forces it to 3 in both
     * selectors on SYSRET, AMD only in CS. With 0x18 an AMD CPU runs user code with SS = 0x20 (RPL 0), and
     * the next IRETQ back to that thread is a #GP in the kernel. */
    wrmsr(0xC0000081, (0x1Bull << 48) | (0x08ull << 32));
    wrmsr(0xC0000082, (u64)syscall_entry + entry_delta);            /* LSTAR */
    wrmsr(0xC0000083, (u64)syscall32_entry + entry_delta);          /* CSTAR: SYSCALL in 32-bit code (AMD) */
    if (b1_sep()) wrmsr(0x174, 0);                                  /* SYSENTER: no code segment, so it is a #GP */
    wrmsr(0xC0000084, 0x47700);                                     /* SFMASK: IF TF DF AC NT */
    c->online = 1;
}

void cpu_init(void)
{
    for (int v = 0; v < 256; v++) set_gate(v, v == 8 ? 1 : v == 2 || v == 18 ? 2 : 0, v == 3 || v == 4 || v == VEC_WOW ? 3 : 0);
    cpu_load(0);
}

/* The page tables with the upper half are in use (mm.c mapped .entry at KENTRY_BASE): the tables again, by their high addresses. */
void cpu_high(void)
{
    entry_delta = KENTRY_BASE - (u64)entry_text_start;
    u64 fl = irq_save();
    __asm__ volatile("mov %%cr3, %0" : "=r"(entry_cr3));
    cpu_init();
    irq_restore(fl);
}

/* Segment registers for the next thread of this CPU: teb32 = its 32-bit TEB, 0 = a 64-bit thread. The kernel does not use DS,
 * ES and FS, so whatever a program loads into them stays its own affair until its CPU gets another thread. */
void cpu_user32(u32 teb32)
{
    percpu_t *c = this_cpu();
    if (!teb32) {
        if (c->fs32) { __asm__ volatile("mov %w0, %%fs" : : "r"(0)); wrmsr(MSR_FS_BASE, 0); c->fs32 = 0; }
        return;
    }
    gdts[c->id][8] = 0x0040F30000000FFFull | (u64)(teb32 & 0xFFFFFF) << 16 | (u64)(teb32 >> 24) << 56;     /* data, 4 KB, ring 3 */
    __asm__ volatile("mov %w0, %%ds; mov %w0, %%es; mov %w1, %%fs" : : "r"(USER_SS), "r"(USER_FS32));
    c->fs32 = 1;
}

void cpu_init_ap(int id) { cpu_load(id); }

static const char *exc_name(int v)
{
    static const char *names[] = {
        "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
        "invalid opcode", "no FPU", "double fault", "?", "invalid TSS", "segment not present",
        "stack fault", "general protection", "page fault", "?", "x87 FP error",
        "alignment check", "machine check", "SIMD FP error", "virtualization", "control protection" };
    return v < 22 ? names[v] : "reserved";
}
const char *cpu_exception_name(int v) { return exc_name(v); }

static spinlock_t panic_lock = SPINLOCK_INIT;
int panicking;                               /* console.c: print without taking locks */

void panic(const char *fmt, ...)
{
    cli();
    spin_lock(&panic_lock);
    panicking = 1;
    char buf[256];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprintf("\n[portals] KERNEL PANIC: %s\n[portals] The machine is halted. Restart it to continue.\n", buf);
    for (int i = 0; i < n_cpus; i++)                       /* stop the other CPUs */
        if (cpus[i].online && i != (int)this_cpu()->id) lapic_send_ipi(cpus[i].apic_id, 0x4400);   /* NMI */
    for (;;) __asm__ volatile("cli; hlt");
}

/* A CPU exception in the kernel is a bug: register dump and stop. A page
 * fault on user memory from kernel code (copying arguments) is resolved
 * like a user page fault. */
static void exception(intr_frame *f, u8 *fx)
{
    u64 cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    if (f->cs & 3) { exception_from_user(f, cr2, fx); return; }
    if (f->rip == (u64)frame_iretq + entry_delta && current_process()) {      /* the way back to ring 3 was refused: nothing of the kernel's is wrong */
        kprintf("\n[portals] %s: the processor refused to continue it (exception %d, CS=%llx SS=%llx)\n", current_process()->name, (int)f->vector,
                ((u64 *)f->rsp)[1], ((u64 *)f->rsp)[4]);
        process_terminate(current_process(), 0xC0000005);
        sched_exit_current();
    }
    if (f->vector == 14 && cr2 >= user_min && cr2 < USER_TOP && current_process()) {
        int why;
        if (uvm_fault(current_process(), cr2, f->error, &why)) return;
        /* A system call touched user memory that another thread just freed:
         * end that process (Windows would fail the call), not the kernel. */
        process_t *p = current_process();
        kprintf("\n[portals] %s passed a bad address (0x%llx) to the kernel (at %llx)\n", p->name, cr2, f->rip - (u64)&__ImageBase);
        process_terminate(p, 0xC0000005);
        sched_exit_current();
    }
    if (f->vector == 2) {                        /* NMI: another CPU panicked, or hardware */
        if (panic_lock.locked) for (;;) __asm__ volatile("cli; hlt");
        kprintf("[portals] NMI received\n");
        return;
    }
    thread_t *t = current_thread();
    kprintf("\n[portals] CPU exception %d (%s) in the kernel, error code 0x%llx, CPU %u, thread %s\n",
            (int)f->vector, exc_name((int)f->vector), f->error, this_cpu()->id, t ? t->name : "?");
    kprintf("  RIP=%016llx RSP=%016llx RFLAGS=%llx CR2=%016llx\n", f->rip, f->rsp, f->rflags, cr2);
    kprintf("  RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  RSI=%016llx RDI=%016llx RBP=%016llx kernel at %llx\n", f->rsi, f->rdi, f->rbp, boot.image_base);
    if (f->rsp > 0x100000 && f->rsp < user_min)
        for (int i = 0; i < 8; i++) kprintf("  [rsp+%02x] %016llx\n", i * 8, ((u64 *)f->rsp)[i]);
    panic("unexpected CPU exception");
}

void isr_dispatch(intr_frame *f, u8 *fx)
{
    u64 v = f->vector;
    if (f->cs & 3) { thread_t *t = current_thread(); t->uframe = f; t->ufx = fx; }
    if (v < 32) exception(f, fx);
    else if (v == VEC_WOW && (f->cs & 3)) wow_syscall(f);
    else if (v == VEC_TIMER) { lapic_eoi(); timer_tick(); sched_tick(f); }
    else if (v == VEC_RESCHED) { lapic_eoi(); this_cpu()->need_resched = 1; }
    else if (v == VEC_SPURIOUS || (v >= 0x20 && v < 0x30)) { }   /* spurious: no EOI */
    else { irq_dispatch((int)v); lapic_eoi(); }
    if (f->cs & 3) user_return_work(f);
}
