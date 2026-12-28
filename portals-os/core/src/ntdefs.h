/*
 * ntdefs.h - what the kernel and portals.dll (user mode) must agree on:
 * system call numbers and the Windows x64 exception structures.
 * Included by both; uses only fixed-size types.
 */
#ifndef PORTALS_NTDEFS_H
#define PORTALS_NTDEFS_H

/* ---- system calls: mov r10, rcx; mov eax, NR; syscall ----------------------
 * Arguments 1-4 in r10 (rcx), rdx, r8, r9; 5 and 6 on the user stack at
 * [rsp+0x28] and [rsp+0x30] like a normal Windows x64 call.
 * 32-bit programs: eax = NR, edx = the address of six 64-bit arguments, int 0x2E; the result in edx:eax.
 * An address a of theirs is passed as WOW_HIGH << 32 | a (wow.c); what the kernel returns or writes into its
 * structures (all of them have fixed-size fields) is of that kind too, so its lower half is the program's address. */
#define WOW_HIGH 0x1000
#define SYS_EXIT_THREAD     0   /* (code) */
#define SYS_EXIT_PROCESS    1   /* (code) */
#define SYS_WRITE           2   /* (fd 1/2, buf, len) */
#define SYS_READLINE        3   /* (buf, size) -> length, -1 = no input */
#define SYS_CONSOLE         4   /* (op, arg, out) 0 set attr, 1 get attr, 2 size -> int[4], 3 clear */
#define SYS_VM_ALLOC        5   /* (addr, size, type, prot) -> base or 0 */
#define SYS_VM_FREE         6   /* (addr, size, type) -> 0 / -1 */
#define SYS_VM_PROTECT      7   /* (addr, size, prot, u32 *old) -> 0 / -1 */
#define SYS_VM_QUERY        8   /* (addr, MEMORY_BASIC_INFORMATION *) -> 0 / -1 */
#define SYS_TIME            9   /* (op) 0 ticks ms, 1 FILETIME now, 2 TSC Hz */
#define SYS_SLEEP          10   /* (ms) 0 = yield */
#define SYS_CREATE_EVENT   11   /* (manual, initial) -> handle */
#define SYS_EVENT_OP       12   /* (h, op) 0 set, 1 reset, 2 pulse */
#define SYS_CREATE_MUTEX   13   /* (initially owned) -> handle */
#define SYS_RELEASE_MUTEX  14   /* (h) */
#define SYS_CREATE_SEM     15   /* (initial, max) -> handle */
#define SYS_RELEASE_SEM    16   /* (h, n, s32 *prev) */
#define SYS_WAIT           17   /* (n, u64 *handles, all, timeout ms) -> WAIT_* */
#define SYS_CLOSE          18   /* (h) */
#define SYS_DUPLICATE      19   /* (src process h, h, dst process h, u64 *out, options) */
#define SYS_CREATE_THREAD  20   /* (start, param, stack size, flags, u32 *tid) -> handle */
#define SYS_CREATE_PROCESS 21   /* (cmdline utf-8, env utf-16 or 0, flags, u64 out[4]) -> 0 or error */
#define SYS_EXIT_CODE      22   /* (h, u32 *code) */
#define SYS_TERMINATE      23   /* (h, code): process or thread */
#define SYS_FUTEX_WAIT     24   /* (addr, expected value, size, timeout ms) -> 1 woken, 0 timeout */
#define SYS_FUTEX_WAKE     25   /* (addr, all) */
#define SYS_FATAL          26   /* (EXCEPTION_RECORD *, CONTEXT *): unhandled exception, ends the process */
#define SYS_SET_ENTRIES    27   /* (thread start, KiUserExceptionDispatcher, unused) */
#define SYS_DEBUG          28   /* (string) */
#define SYS_GET_ID         29   /* (h) -> pid or tid of the object */
#define SYS_SUSPEND        30   /* (h, resume) -> previous suspend count */
#define SYS_PRIORITY       31   /* (h, set, prio) -> priority */
#define SYS_PROC_INFO      32   /* (op) 0 number of CPUs, 1 current CPU, 2 RAM pages, 3 free pages, 4 idle ms (all CPUs), 5 (out, max) process snapshot */
#define SYS_MAP_IMAGE      33   /* (path utf-8, u64 out[2] = base, size, 1 = for its resources: 32 and 64 bit alike) -> 0 or Win32 error: map a DLL/EXE file */
/* SYS_PROC_INFO 5: one process of the snapshot (sizes in 4 KB pages, times in ms since boot) */
#ifndef __ASSEMBLER__
typedef struct kproc_info { unsigned int pid, parent_pid, threads, prio; unsigned long long cpu_ms, start_ms, ws_pages, commit_pages, handles;
                 char name[64]; char path[260]; unsigned int wow; } kproc_info;     /* wow: a 32-bit program */
#endif
#define SYS_COUNT          34

#ifndef __ASSEMBLER__
/* ---- exceptions --------------------------------------------------------------- */
#define EXCEPTION_NONCONTINUABLE 0x01
#define EXCEPTION_UNWINDING      0x02
#define EXCEPTION_EXIT_UNWIND    0x04
#define EXCEPTION_STACK_INVALID  0x08
#define EXCEPTION_NESTED_CALL    0x10
#define EXCEPTION_TARGET_UNWIND  0x20
#define EXCEPTION_COLLIDED_UNWIND 0x40
#define EXCEPTION_UNWIND (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)

#define STATUS_ACCESS_VIOLATION       0xC0000005u
#define STATUS_IN_PAGE_ERROR          0xC0000006u
#define STATUS_COMMITMENT_LIMIT       0xC000012Du
#define STATUS_ILLEGAL_INSTRUCTION    0xC000001Du
#define STATUS_INTEGER_DIVIDE_BY_ZERO 0xC0000094u
#define STATUS_INTEGER_OVERFLOW       0xC0000095u
#define STATUS_PRIVILEGED_INSTRUCTION 0xC0000096u
#define STATUS_STACK_OVERFLOW         0xC00000FDu
#define STATUS_BREAKPOINT             0x80000003u
#define STATUS_SINGLE_STEP            0x80000004u
#define STATUS_GUARD_PAGE_VIOLATION   0x80000001u
#define STATUS_DATATYPE_MISALIGNMENT  0x80000002u
#define STATUS_FLOAT_INVALID_OPERATION 0xC0000090u
#define STATUS_FLOAT_MULTIPLE_TRAPS   0xC00002B5u
#define STATUS_ARRAY_BOUNDS_EXCEEDED  0xC000008Cu
#define STATUS_CONTROL_C_EXIT         0xC000013Au
#define STATUS_ENTRYPOINT_NOT_FOUND   0xC0000139u
#define STATUS_NONCONTINUABLE_EXCEPTION 0xC0000025u
#define STATUS_INVALID_DISPOSITION    0xC0000026u
#define STATUS_UNWIND                 0xC0000027u
#define STATUS_INVALID_UNWIND_TARGET  0xC0000029u

/* The structures of 32-bit programs, which the kernel writes and reads for them (wow.c). */
typedef struct {
    u32 ExceptionCode, ExceptionFlags, ExceptionRecord, ExceptionAddress, NumberParameters, ExceptionInformation[15];
} EXCEPTION_RECORD32;                      /* 80 bytes */
typedef struct {
    u32 ContextFlags, Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    struct { u32 ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector, DataOffset, DataSelector; u8 RegisterArea[80]; u32 Spare0; } FloatSave;    /* FSAVE */
    u32 SegGs, SegFs, SegEs, SegDs, Edi, Esi, Ebx, Edx, Ecx, Eax, Ebp, Eip, SegCs, EFlags, Esp, SegSs;
    u8  ExtendedRegisters[512];            /* FXSAVE */
} CONTEXT32;                               /* 716 bytes */
#define CONTEXT_I386_FULL 0x10007
#define CONTEXT_I386_ALL  0x1003F
/* What KiUserExceptionDispatcher of a 32-bit program finds at ESP. */
typedef struct { u32 rec_at, ctx_at; EXCEPTION_RECORD32 rec; CONTEXT32 ctx; } EXC_STACK_LAYOUT32;
_Static_assert(sizeof(EXCEPTION_RECORD32) == 80 && sizeof(CONTEXT32) == 716, "32-bit exception structures");

#ifdef __i386__
/* portals.dll for 32-bit programs: the same names, their layouts */
typedef struct EXCEPTION_RECORD_ {
    u32 ExceptionCode;
    u32 ExceptionFlags;
    struct EXCEPTION_RECORD_ *ExceptionRecord;
    u32 ExceptionAddress;
    u32 NumberParameters;
    u32 ExceptionInformation[15];
} EXCEPTION_RECORD_;
typedef CONTEXT32 CONTEXT_;
_Static_assert(sizeof(EXCEPTION_RECORD_) == 80, "EXCEPTION_RECORD size");
#else
typedef struct EXCEPTION_RECORD_ {
    u32 ExceptionCode;
    u32 ExceptionFlags;
    struct EXCEPTION_RECORD_ *ExceptionRecord;
    u64 ExceptionAddress;
    u32 NumberParameters;
    u32 pad;
    u64 ExceptionInformation[15];
} EXCEPTION_RECORD_;                       /* 152 bytes, the Windows x64 layout */

typedef struct __attribute__((aligned(16))) CONTEXT_ {
    u64 P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
    u32 ContextFlags;
    u32 MxCsr;
    u16 SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
    u32 EFlags;
    u64 Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    u64 Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15;   /* 0x78 */
    u64 Rip;                                /* 0xF8 */
    u8  FltSave[512];                       /* 0x100: FXSAVE format; Xmm0 at 0x1A0 */
    u8  VectorRegister[26 * 16];
    u64 VectorControl;
    u64 DebugControl, LastBranchToRip, LastBranchFromRip, LastExceptionToRip, LastExceptionFromRip;
} CONTEXT_;                                 /* 1232 bytes */
#define CONTEXT_AMD64_FULL 0x10000B
#define CONTEXT_AMD64_ALL  0x10001F

/* What the kernel puts on the user stack for KiUserExceptionDispatcher
 * (the Windows x64 layout): RSP points at the CONTEXT; the machine frame
 * lets the unwinder step from the dispatcher back to the faulting code
 * (UWOP_PUSH_MACHFRAME in its unwind info). */
typedef struct {
    CONTEXT_ context;                       /* 0x000 */
    u8  context_ex[0x20];                   /* 0x4D0 */
    EXCEPTION_RECORD_ rec;                  /* 0x4F0 */
    u64 align;                              /* 0x588 */
    u64 mf_rip, mf_cs, mf_eflags, mf_rsp, mf_ss;   /* 0x590: machine frame */
    u64 align2;                             /* 0x5B8 */
} EXC_STACK_LAYOUT_;
#define EXC_STACK_SIZE 0x5C0

_Static_assert(sizeof(EXCEPTION_RECORD_) == 152, "EXCEPTION_RECORD size");
_Static_assert(sizeof(CONTEXT_) == 1232, "CONTEXT size");
_Static_assert(__builtin_offsetof(CONTEXT_, Rip) == 0xF8, "CONTEXT.Rip");
_Static_assert(__builtin_offsetof(CONTEXT_, FltSave) == 0x100, "CONTEXT.FltSave");
_Static_assert(sizeof(EXC_STACK_LAYOUT_) == EXC_STACK_SIZE, "exception stack layout");
_Static_assert(__builtin_offsetof(EXC_STACK_LAYOUT_, rec) == 0x4F0, "layout.rec");
_Static_assert(__builtin_offsetof(EXC_STACK_LAYOUT_, mf_rip) == 0x590, "layout.machine frame");

#endif /* __i386__ */

#endif /* __ASSEMBLER__ */
#endif
