/*
 * arch.S - the few things C cannot do on its own (x86-64, Microsoft ABI).
 *
 *   call_on_stack        call fn(arg) on a different stack.
 *   gdt_load             load a GDT and reload the segment registers.
 *   isr_stub_table       256 interrupt entry stubs (16 bytes apart). They
 *                        save the registers (an intr_frame, see core.h) and
 *                        the SSE state and call isr_dispatch(frame, fxarea).
 *                        Coming from ring 3 they also swap GS (swapgs): in
 *                        the kernel GS points to this CPU's percpu_t, in
 *                        user mode to the thread's TEB, like on Windows.
 *   syscall_entry        the SYSCALL instruction lands here (LSTAR). It
 *                        switches to the thread's kernel stack, builds the
 *                        same intr_frame and calls syscall_dispatch(frame).
 *                        Every return to ring 3 goes through IRETQ, so the
 *                        kernel may change any register (exceptions, APCs).
 *   switch_context       save callee-saved registers + FPU/SSE/AVX state of
 *                        one thread, load another's (XSAVE, else FXSAVE).
 *   thread_entry_stub    where a new thread starts after its first switch.
 *   ap_trampoline        16-bit start code for the other CPUs (SMP).
 */
    .intel_syntax noprefix
    .text

/* u64 call_on_stack(void *fn, void *arg, void *stack_top) */
    .globl call_on_stack
call_on_stack:
    push rbp
    mov rbp, rsp
    mov rsp, r8
    sub rsp, 32
    mov rax, rcx
    mov rcx, rdx
    call rax
    mov rsp, rbp
    pop rbp
    ret

/* int s3_save_and_enter(u64 *save_rsp, void (*enter)(void)): suspend.c.
 * Saves what a call must keep, then calls enter(). 0: enter() returned;
 * 1: the machine slept, and s3_wake_return(*save_rsp) brought us back here. */
    .globl s3_save_and_enter, s3_wake_return
s3_save_and_enter:
    push rbx
    push rbp
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    pushfq
    mov [rcx], rsp
    mov rbx, rsp
    and rsp, -16
    sub rsp, 32
    call rdx
    mov rsp, rbx
    xor eax, eax
    jmp 1f
s3_wake_return:
    mov rsp, rcx
    mov eax, 1
1:  popfq
    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbp
    pop rbx
    ret

/* void gdt_load(void *gdtr, u64 code_sel, u64 data_sel) */
    .globl gdt_load
gdt_load:
    lgdt [rcx]
    mov ax, r8w
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax                      /* note: clears GS base on some CPUs; cpu.c sets it after */
    pop rax
    push rdx
    push rax
    retfq

/* ---- interrupt entry stubs ---------------------------------------------- */
    .macro STUB n
    .balign 16
    .if (\n == 8) || (\n >= 10 && \n <= 14) || (\n == 17) || (\n == 21) || (\n == 29) || (\n == 30)
    .else
    push 0
    .endif
    push \n
    jmp isr_common
    .endm

    .balign 16
    .globl isr_stub_table
isr_stub_table:
    .altmacro
    .set i, 0
    .rept 256
    STUB %i
    .set i, i + 1
    .endr
    .noaltmacro

/* [rsp] vector, [rsp+8] error code, then the CPU frame (RIP, CS, RFLAGS, RSP, SS). */
isr_common:
    cld
    test byte ptr [rsp + 24], 3
    jnz 3f
    /* An IRETQ to ring 3 that faults (a bad frame) arrives from ring 0 but with the
     * user's GS already swapped in: swap back, so the panic can be printed. */
    push rax
    lea rax, [rip + frame_iretq]
    cmp rax, [rsp + 24]
    pop rax
    jne 1f
3:  swapgs
1:  push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rbx, rsp                    /* rbx = the frame (callee-saved) */
    sub rsp, 512 + 32
    and rsp, -16
    fxsave [rsp + 32]
    mov rcx, rbx
    lea rdx, [rsp + 32]
    call isr_dispatch
    fxrstor [rsp + 32]
    jmp frame_return

/* Pop an intr_frame at rbx and return to where it says (IRETQ). */
    .globl frame_return
frame_return:
    mov rsp, rbx
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                     /* vector and error code */
    test byte ptr [rsp + 8], 3
    jz 2f
    swapgs
    .globl frame_iretq
frame_iretq:
2:  iretq

/* SYSCALL: RCX = user RIP, R11 = user RFLAGS, interrupts off (SFMASK).
 * Arguments: RAX = number, R10, RDX, R8, R9, then the user stack. */
    .globl syscall_entry
syscall_entry:
    swapgs
    mov gs:[8], rsp                 /* percpu.user_rsp */
    mov rsp, gs:[16]                /* percpu.kstack_top */
    push 0x23                       /* SS */
    push qword ptr gs:[8]           /* RSP */
    push r11                        /* RFLAGS */
    push 0x2B                       /* CS */
    push rcx                        /* RIP */
    push 0                          /* error code */
    push 0x100                      /* "vector": a system call */
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rbx, rsp
    sti
    and rsp, -16
    sub rsp, 32
    mov rcx, rbx
    call syscall_dispatch
    cli
    /* Fast way back: SYSRET (RIP from RCX, RFLAGS from R11; both are
     * volatile registers in the Windows ABI, as after a real syscall). Only
     * for a canonical user RIP - SYSRET to a non-canonical address faults in
     * ring 0 - otherwise the general IRETQ path. */
    cmp qword ptr [rbx + 120], 0x100    /* frame->vector: SetThreadContext changed it? then every register counts */
    jne frame_return
    mov rcx, [rbx + 136]            /* frame->rip */
    mov rax, rcx
    shr rax, 47
    jnz frame_return
    mov r11, [rbx + 152]            /* frame->rflags */
    and r11, 0xFFFFFFFFFFFFCEFF     /* no IOPL, no TF */
    or r11, 0x202                   /* IF on */
    mov r15, [rbx + 0]
    mov r14, [rbx + 8]
    mov r13, [rbx + 16]
    mov r12, [rbx + 24]
    mov r10, [rbx + 40]
    mov r9,  [rbx + 48]
    mov r8,  [rbx + 56]
    mov rbp, [rbx + 64]
    mov rdi, [rbx + 72]
    mov rsi, [rbx + 80]
    mov rdx, [rbx + 88]
    mov rax, [rbx + 160]            /* user RSP, through the per-CPU scratch slot */
    mov gs:[8], rax
    mov rax, [rbx + 112]
    mov rbx, [rbx + 104]
    mov rsp, gs:[8]
    swapgs
    sysretq

/* Start ring-3 code (or any frame): rcx = intr_frame on the kernel stack. */
    .globl enter_frame
enter_frame:
    cli
    mov rbx, rcx
    jmp frame_return

/* void switch_context(u64 *save_rsp, u64 new_rsp, u8 *save_fpu, u8 *load_fpu) */
    .globl switch_context
switch_context:
    push rbx
    push rbp
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    mov r10, rdx                    /* the new stack (EDX:EAX is the XSAVE mask) */
    xor edx, edx
    mov eax, [rip + xsave_mask]
    test eax, eax
    jz 1f
    xsave [r8]
    mov [rcx], rsp
    mov rsp, r10
    xrstor [r9]
    jmp 2f
1:  fxsave [r8]
    mov [rcx], rsp
    mov rsp, r10
    fxrstor [r9]
2:  pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbp
    pop rbx
    ret

/* A new thread's stack is built so that switch_context "returns" here. */
    .globl thread_entry_stub
thread_entry_stub:
    and rsp, -16
    sub rsp, 32
    call thread_first_run           /* never returns */
3:  hlt
    jmp 3b

/* ---- SMP: the other CPUs start here in 16-bit real mode -----------------
 * The block is copied to 0x8000 (below 1 MB). smp.c fills in the data area
 * at its end: the CR3 to use, the 64-bit entry point, its stack, the GDT. */
    .globl ap_trampoline_start, ap_trampoline_end
    .att_syntax prefix
    .code16
ap_trampoline_start:
    cli
    cld
    xorw %ax, %ax
    movw %ax, %ds
    lgdtl 0x8000 + (ap_gdtr - ap_trampoline_start)
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x18, $(0x8000 + (ap_pm32 - ap_trampoline_start))
    .code32
ap_pm32:
    movw $0x20, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl %cr4, %eax
    orl $0x6A0, %eax                /* PAE, PGE, OSFXSR, OSXMMEXCPT (OSXSAVE: cpu.c) */
    movl %eax, %cr4
    movl 0x8000 + (ap_cr3 - ap_trampoline_start), %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx          /* EFER: long mode, NX, SYSCALL */
    rdmsr
    orl $0x901, %eax
    wrmsr
    movl %cr0, %eax
    orl $0x80010001, %eax           /* paging, write protect */
    movl %eax, %cr0
    ljmpl $0x08, $(0x8000 + (ap_lm64 - ap_trampoline_start))
    .code64
ap_lm64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq 0x8000 + (ap_stack - ap_trampoline_start), %rsp
    movq 0x8000 + (ap_arg - ap_trampoline_start), %rcx
    movq 0x8000 + (ap_entry - ap_trampoline_start), %rax
    subq $40, %rsp
    call *%rax
4:  hlt
    jmp 4b
    .balign 16
ap_gdt:
    .quad 0
    .quad 0x00AF9A000000FFFF        /* 0x08 64-bit code */
    .quad 0x00CF92000000FFFF        /* 0x10 data */
    .quad 0x00CF9A000000FFFF        /* 0x18 32-bit code */
    .quad 0x00CF92000000FFFF        /* 0x20 32-bit data */
ap_gdtr:
    .word 5 * 8 - 1
    .long 0x8000 + (ap_gdt - ap_trampoline_start)
    .balign 8
ap_cr3:   .quad 0
ap_stack: .quad 0
ap_entry: .quad 0
ap_arg:   .quad 0
ap_trampoline_end:
