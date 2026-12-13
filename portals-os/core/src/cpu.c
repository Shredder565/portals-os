/*
 * cpu.c - our own GDT, TSS and IDT, and what happens on an interrupt.
 *
 * GDT layout (the order syscall/sysret will need in milestone 3):
 *   0x00 null   0x08 kernel code   0x10 kernel data
 *   0x18 user code (32-bit, unused)  0x20 user data  0x28 user code (64-bit)
 *   0x30 TSS (16 bytes)
 * The TSS gives the double-fault and page-fault handlers their own stacks
 * (IST1, IST2), so even a program that overflows its stack cannot take the
 * kernel down with it. The ring-0 stack pointer (RSP0) is there for when
 * programs run in ring 3.
 *
 * Every interrupt enters through a stub in arch.S, which saves all
 * registers and the SSE state and calls isr_dispatch() below.
 */
#include "core.h"

static u64 gdt[8] __attribute__((aligned(16)));
static u8  tss[104] __attribute__((aligned(16)));
static u8  idt[64 * 16] __attribute__((aligned(16)));
static u8  ist_df[8192] __attribute__((aligned(16)));     /* double fault stack */
static u8  ist_pf[16384] __attribute__((aligned(16)));    /* page fault stack */
static u8  rsp0_stack[16384] __attribute__((aligned(16)));
static u8  recover_stack[16384] __attribute__((aligned(16)));   /* where a faulting program is ended */

typedef struct __attribute__((packed)) { u16 limit; u64 base; } table_ptr;

static void set_gate(int v, int ist)
{
    u64 a = (u64)(isr_stub_table + v * 16);
    u8 *g = idt + v * 16;
    g[0] = (u8)a; g[1] = (u8)(a >> 8);
    g[2] = 0x08; g[3] = 0;                       /* kernel code selector */
    g[4] = (u8)ist;
    g[5] = 0x8E;                                 /* present, ring 0, interrupt gate */
    g[6] = (u8)(a >> 16); g[7] = (u8)(a >> 24);
    *(u32 *)(g + 8) = (u32)(a >> 32);
    *(u32 *)(g + 12) = 0;
}

void cpu_init(void)
{
    /* Flat segments: base 0, limit 4 GB, long mode code has the L bit. */
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFull;              /* kernel code, 64-bit */
    gdt[2] = 0x00CF92000000FFFFull;              /* kernel data */
    gdt[3] = 0x00CFFA000000FFFFull;              /* user code, 32-bit (placeholder) */
    gdt[4] = 0x00CFF2000000FFFFull;              /* user data */
    gdt[5] = 0x00AFFA000000FFFFull;              /* user code, 64-bit */
    u64 t = (u64)tss;
    gdt[6] = (sizeof tss - 1) | ((t & 0xFFFFFF) << 16) | (0x89ull << 40) | (((t >> 24) & 0xFF) << 56);
    gdt[7] = t >> 32;
    memset(tss, 0, sizeof tss);
    *(u64 *)(tss + 4)  = (u64)(rsp0_stack + sizeof rsp0_stack);     /* RSP0 */
    *(u64 *)(tss + 36) = (u64)(ist_df + sizeof ist_df);             /* IST1 */
    *(u64 *)(tss + 44) = (u64)(ist_pf + sizeof ist_pf);             /* IST2 */
    *(u16 *)(tss + 102) = sizeof tss;                               /* no I/O permission bitmap */

    table_ptr g = { sizeof gdt - 1, (u64)gdt };
    gdt_load(&g, 0x08, 0x10);
    __asm__ volatile("ltr %w0" : : "r"(0x30));

    for (int v = 0; v < 64; v++) set_gate(v, v == 8 ? 1 : v == 14 ? 2 : 0);
    table_ptr i = { sizeof idt - 1, (u64)idt };
    __asm__ volatile("lidt %0" : : "m"(i));

    /* Let the CPU honour read-only pages in ring 0 too (CR0.WP), and turn on
     * the no-execute bit if the CPU has it (EFER.NXE). */
    u64 cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | (1ull << 16)));
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001), "c"(0));
    if (d & (1u << 20)) wrmsr(0xC0000080, rdmsr(0xC0000080) | (1ull << 11));
}

static const char *exc_name(int v)
{
    static const char *names[] = {
        "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
        "invalid opcode", "no FPU", "double fault", "?", "invalid TSS", "segment not present",
        "stack fault", "general protection", "page fault", "?", "x87 FP error",
        "alignment check", "machine check", "SIMD FP error", "virtualization", "control protection" };
    return v < 22 ? names[v] : "reserved";
}

void panic(const char *fmt, ...)
{
    cli();
    char buf[256];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprintf("\n[portals] KERNEL PANIC: %s\n[portals] The machine is halted. Restart it to continue.\n", buf);
    for (;;) __asm__ volatile("cli; hlt");
}

/* A CPU exception: if a program is running it ends (the kernel lives on);
 * otherwise it is a kernel bug and we stop with a register dump. */
static void exception(intr_frame *f)
{
    if (cur && cur->running && f->vector != 2 && f->vector != 18) {
        exc_program_fault(f);                    /* records what happened */
        f->rip = (u64)exc_recover;               /* "return" into the recovery code */
        f->rsp = (u64)(recover_stack + sizeof recover_stack);
        f->cs = 0x08;
        f->ss = 0x10;
        return;
    }
    u64 cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    kprintf("\n[portals] CPU exception %d (%s) in the kernel, error code 0x%llx\n",
            (int)f->vector, exc_name((int)f->vector), f->error);
    kprintf("  RIP=%016llx RSP=%016llx RFLAGS=%llx CR2=%016llx\n", f->rip, f->rsp, f->rflags, cr2);
    kprintf("  RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  RSI=%016llx RDI=%016llx RBP=%016llx kernel at %llx\n", f->rsi, f->rdi, f->rbp, boot.image_base);
    if (f->vector == 2) return;                  /* NMI: report and carry on */
    panic("unexpected CPU exception");
}

const char *cpu_exception_name(int v) { return exc_name(v); }

void isr_dispatch(intr_frame *f)
{
    u64 v = f->vector;
    if (v < 32) exception(f);
    else if (v == VEC_TIMER) { timer_tick(); lapic_eoi(); }
    else if (v == VEC_KEYBOARD) { kbd_irq(); lapic_eoi(); }
    /* 0x20..0x2F: the legacy PIC (masked) can still send spurious IRQ 7/15
     * there; VEC_SPURIOUS is the local APIC's. Neither needs an EOI. */
}
