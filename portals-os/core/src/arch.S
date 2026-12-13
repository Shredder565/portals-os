/*
 * arch.S - the few things C cannot do on its own (x86-64, Microsoft ABI).
 *
 *   core_setjmp / core_longjmp  save and restore callee-saved registers, so
 *                               ExitProcess can return to the loader from
 *                               anywhere inside a program.
 *   call_on_stack               call fn(arg) on a different stack.
 *   gdt_load                    load our GDT and reload the segment registers.
 *   isr_stub_table              64 interrupt entry stubs (CPU exceptions 0-31,
 *                               the legacy PIC range 32-47, our APIC vectors
 *                               48-63). All of them save the registers and the
 *                               SSE state and call isr_dispatch() in cpu.c.
 *   exc_recover                 where a program that caused a CPU exception
 *                               "resumes": it calls exc_recover_c(), which
 *                               ends the program and returns to the shell.
 */
    .intel_syntax noprefix
    .text

/* int core_setjmp(jmp_buf_t *jb)   rcx = jb */
    .globl core_setjmp
core_setjmp:
    mov [rcx + 0], rbx
    mov [rcx + 8], rbp
    mov [rcx + 16], rdi
    mov [rcx + 24], rsi
    mov [rcx + 32], r12
    mov [rcx + 40], r13
    mov [rcx + 48], r14
    mov [rcx + 56], r15
    lea rdx, [rsp + 8]              /* stack pointer after we return */
    mov [rcx + 64], rdx
    mov rdx, [rsp]                  /* return address */
    mov [rcx + 72], rdx
    movdqu [rcx + 80], xmm6
    movdqu [rcx + 96], xmm7
    movdqu [rcx + 112], xmm8
    movdqu [rcx + 128], xmm9
    movdqu [rcx + 144], xmm10
    movdqu [rcx + 160], xmm11
    movdqu [rcx + 176], xmm12
    movdqu [rcx + 192], xmm13
    movdqu [rcx + 208], xmm14
    movdqu [rcx + 224], xmm15
    stmxcsr [rcx + 240]
    fnstcw [rcx + 244]
    xor eax, eax
    ret

/* void core_longjmp(jmp_buf_t *jb, int val)   rcx = jb, edx = val */
    .globl core_longjmp
core_longjmp:
    mov rbx, [rcx + 0]
    mov rbp, [rcx + 8]
    mov rdi, [rcx + 16]
    mov rsi, [rcx + 24]
    mov r12, [rcx + 32]
    mov r13, [rcx + 40]
    mov r14, [rcx + 48]
    mov r15, [rcx + 56]
    movdqu xmm6, [rcx + 80]
    movdqu xmm7, [rcx + 96]
    movdqu xmm8, [rcx + 112]
    movdqu xmm9, [rcx + 128]
    movdqu xmm10, [rcx + 144]
    movdqu xmm11, [rcx + 160]
    movdqu xmm12, [rcx + 176]
    movdqu xmm13, [rcx + 192]
    movdqu xmm14, [rcx + 208]
    movdqu xmm15, [rcx + 224]
    ldmxcsr [rcx + 240]
    fninit
    fldcw [rcx + 244]
    mov eax, edx
    test eax, eax
    jnz 1f
    inc eax                         /* longjmp(jb, 0) returns 1 */
1:  mov rsp, [rcx + 64]
    jmp qword ptr [rcx + 72]

/* u64 call_on_stack(void *fn, void *arg, void *stack_top)
 * rcx = fn, rdx = arg, r8 = top of the new stack (16-byte aligned) */
    .globl call_on_stack
call_on_stack:
    push rbp
    mov rbp, rsp
    mov rsp, r8
    sub rsp, 32                     /* shadow space the callee may use */
    mov rax, rcx
    mov rcx, rdx
    call rax
    mov rsp, rbp
    pop rbp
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
    mov gs, ax
    pop rax                         /* our return address */
    push rdx                        /* new CS */
    push rax
    retfq                           /* far return reloads CS */

/* ---- interrupt entry stubs ----------------------------------------------
 * The CPU pushes an error code only for some exceptions; for the others we
 * push a 0 so every stub leaves the same layout for isr_common. */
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
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    STUB \n
    .endr
    .irp n, 32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
    STUB \n
    .endr

/* Stack: [rsp] vector, [rsp+8] error code, then the CPU frame (RIP, CS,
 * RFLAGS, RSP, SS). We push the general registers to complete an
 * intr_frame (see core.h), save SSE/x87 state, and call the C dispatcher. */
isr_common:
    cld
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
    mov rbx, rsp                    /* rbx = the frame; callee-saved, so it survives the call */
    sub rsp, 512 + 32
    and rsp, -16
    fxsave [rsp + 32]
    mov rcx, rbx
    call isr_dispatch
    fxrstor [rsp + 32]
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
    iretq

/* A program caused a CPU exception; isr_dispatch pointed the return frame
 * here, on a private stack. */
    .globl exc_recover
exc_recover:
    and rsp, -16
    sub rsp, 32
    call exc_recover_c              /* C code: ends the program, never returns */
1:  hlt
    jmp 1b
