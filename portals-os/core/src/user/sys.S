/*
 * sys.S - portals.dll's way into the kernel, and saving/restoring a CONTEXT.
 *
 * System call stubs follow the Windows x64 convention (like ntdll's Nt*
 * functions): mov r10, rcx; mov eax, NR; syscall; ret. Arguments 5 and 6
 * stay on the caller's stack where the kernel reads them.
 */
#include "../ntdefs.h"
    .intel_syntax noprefix
    .text

    .macro SCSTUB name, nr
    .globl \name
\name:
    mov r10, rcx
    mov eax, \nr
    syscall
    ret
    .endm

    SCSTUB sys_exit_thread, SYS_EXIT_THREAD
    SCSTUB sys_exit_process, SYS_EXIT_PROCESS
    SCSTUB sys_write, SYS_WRITE
    SCSTUB sys_readline, SYS_READLINE
    SCSTUB sys_console, SYS_CONSOLE
    SCSTUB sys_vm_alloc, SYS_VM_ALLOC
    SCSTUB sys_vm_free, SYS_VM_FREE
    SCSTUB sys_vm_protect, SYS_VM_PROTECT
    SCSTUB sys_vm_query, SYS_VM_QUERY
    SCSTUB sys_time, SYS_TIME
    SCSTUB sys_sleep, SYS_SLEEP
    SCSTUB sys_create_event, SYS_CREATE_EVENT
    SCSTUB sys_event_op, SYS_EVENT_OP
    SCSTUB sys_create_mutex, SYS_CREATE_MUTEX
    SCSTUB sys_release_mutex, SYS_RELEASE_MUTEX
    SCSTUB sys_create_sem, SYS_CREATE_SEM
    SCSTUB sys_release_sem, SYS_RELEASE_SEM
    SCSTUB sys_wait, SYS_WAIT
    SCSTUB sys_close, SYS_CLOSE
    SCSTUB sys_duplicate, SYS_DUPLICATE
    SCSTUB sys_create_thread, SYS_CREATE_THREAD
    SCSTUB sys_create_process, SYS_CREATE_PROCESS
    SCSTUB sys_exit_code, SYS_EXIT_CODE
    SCSTUB sys_terminate, SYS_TERMINATE
    SCSTUB sys_futex_wait, SYS_FUTEX_WAIT
    SCSTUB sys_futex_wake, SYS_FUTEX_WAKE
    SCSTUB sys_fatal, SYS_FATAL
    SCSTUB sys_set_entries, SYS_SET_ENTRIES
    SCSTUB sys_debug, SYS_DEBUG
    SCSTUB sys_get_id, SYS_GET_ID
    SCSTUB sys_suspend, SYS_SUSPEND
    SCSTUB sys_priority, SYS_PRIORITY
    SCSTUB sys_proc_info, SYS_PROC_INFO
    SCSTUB sys_map_image, SYS_MAP_IMAGE

/* void RtlCaptureContext(CONTEXT *ctx): the caller's registers, as if this
 * call had just returned (RIP = return address, RSP = caller's RSP). */
    .globl RtlCaptureContext
RtlCaptureContext:
    mov [rcx + 0x78], rax
    mov [rcx + 0x80], rcx
    mov [rcx + 0x88], rdx
    mov [rcx + 0x90], rbx
    lea rax, [rsp + 8]
    mov [rcx + 0x98], rax
    mov [rcx + 0xA0], rbp
    mov [rcx + 0xA8], rsi
    mov [rcx + 0xB0], rdi
    mov [rcx + 0xB8], r8
    mov [rcx + 0xC0], r9
    mov [rcx + 0xC8], r10
    mov [rcx + 0xD0], r11
    mov [rcx + 0xD8], r12
    mov [rcx + 0xE0], r13
    mov [rcx + 0xE8], r14
    mov [rcx + 0xF0], r15
    mov rax, [rsp]
    mov [rcx + 0xF8], rax
    pushfq
    pop rax
    mov [rcx + 0x44], eax
    mov word ptr [rcx + 0x38], 0x2B     /* CS */
    mov word ptr [rcx + 0x3A], 0x23     /* DS ES FS GS SS */
    mov word ptr [rcx + 0x3C], 0x23
    mov word ptr [rcx + 0x3E], 0x23
    mov word ptr [rcx + 0x40], 0x23
    mov word ptr [rcx + 0x42], 0x23
    fxsave [rcx + 0x100]
    stmxcsr [rcx + 0x34]
    mov dword ptr [rcx + 0x30], 0x10000F   /* CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS | FLOATING_POINT */
    mov rax, [rcx + 0x78]
    ret

/* void RtlRestoreContext(CONTEXT *ctx, EXCEPTION_RECORD *rec): continue at
 * ctx (all registers). IRETQ works from ring 3 to ring 3 and loads RIP,
 * RSP and RFLAGS at once. */
    .globl RtlRestoreContext
RtlRestoreContext:
    fxrstor [rcx + 0x100]
    push 0x23                           /* SS */
    push qword ptr [rcx + 0x98]         /* RSP */
    mov eax, [rcx + 0x44]
    push rax                            /* RFLAGS */
    push 0x2B                           /* CS */
    push qword ptr [rcx + 0xF8]         /* RIP */
    mov rax, [rcx + 0x78]
    mov rdx, [rcx + 0x88]
    mov rbx, [rcx + 0x90]
    mov rbp, [rcx + 0xA0]
    mov rsi, [rcx + 0xA8]
    mov rdi, [rcx + 0xB0]
    mov r8,  [rcx + 0xB8]
    mov r9,  [rcx + 0xC0]
    mov r10, [rcx + 0xC8]
    mov r11, [rcx + 0xD0]
    mov r12, [rcx + 0xD8]
    mov r13, [rcx + 0xE0]
    mov r14, [rcx + 0xE8]
    mov r15, [rcx + 0xF0]
    mov rcx, [rcx + 0x80]
    iretq

/* KiUserExceptionDispatcher: the kernel continues a thread here after a CPU
 * exception in user mode, with RSP pointing at the CONTEXT of the faulting
 * instruction, the EXCEPTION_RECORD at +0x4F0 and a machine frame (RIP, CS,
 * EFLAGS, RSP, SS of the fault) at +0x590 (EXC_STACK_LAYOUT_ in ntdefs.h).
 * Its unwind info says exactly that (UWOP_ALLOC_LARGE 0x590, then
 * UWOP_PUSH_MACHFRAME), so RtlVirtualUnwind steps from here straight back
 * into the faulting function - no special case in the unwinder. The callee
 * uses the CONTEXT's P1Home..P4Home as its home space, like on Windows. */
    .globl KiUserExceptionDispatcher
    .def KiUserExceptionDispatcher; .scl 2; .type 32; .endef
    .seh_proc KiUserExceptionDispatcher
KiUserExceptionDispatcher:
    .seh_pushframe
    .seh_stackalloc 0x590
    .seh_endprologue
    cld
    lea rcx, [rsp + 0x4F0]
    mov rdx, rsp
    call ki_dispatch_exception
    int3
    .seh_endproc
