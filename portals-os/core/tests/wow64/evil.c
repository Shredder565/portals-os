/* evil.c - a 32-bit program that does to the kernel's ways in and out what no compiler does: other instructions for system
 * calls, foreign segments, strange flags, bad stacks, register sets nobody should be given. Each attempt runs in a process of
 * its own ("evil N"), 8 times on 4 threads; it may go on or end with an exception, but the next one must still run, and what
 * it did must not reach another process. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { unsigned lo, hi; } q;
static __attribute__((aligned(8))) q args[6];
static unsigned int2e(unsigned nr, void *a) { unsigned r, d = (unsigned)(ULONG_PTR)a; __asm__ volatile("int $0x2e" : "=a"(r), "+d"(d) : "0"(nr) : "memory", "cc"); return r; }
static void set_ctx(void (*edit)(CONTEXT *))
{
    CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL | CONTEXT_FLOATING_POINT | CONTEXT_EXTENDED_REGISTERS | CONTEXT_SEGMENTS | CONTEXT_DEBUG_REGISTERS;
    HANDLE h; DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    GetThreadContext(h, &c); edit(&c); SetThreadContext(h, &c);
}
static void e_cs(CONTEXT *c) { c->SegCs = 0x08; c->SegSs = 0x10; }
static void e_cs2(CONTEXT *c) { c->SegCs = 0xFFFF; c->SegSs = 0; }
static void e_ip(CONTEXT *c) { c->Eip = 0xFFFFFFF0; c->Esp = 0; }
static void e_fl(CONTEXT *c) { c->EFlags = 0xFFFFFFFF; }
static void e_fx(CONTEXT *c) { memset(c->ExtendedRegisters, 0xFF, sizeof c->ExtendedRegisters); memset(&c->FloatSave, 0xFF, sizeof c->FloatSave); }
static void e_dr(CONTEXT *c) { c->Dr0 = 0xFFFFFFFF; c->Dr7 = 0xFFFFFFFF; c->Dr6 = 0xFFFFFFFF; }
static void e_seg(CONTEXT *c) { c->SegDs = c->SegEs = c->SegFs = c->SegGs = 0x3333; }

static void go(int n)
{
    unsigned x = 0;
    switch (n) {
    case 0: __asm__ volatile("syscall" : "+a"(x) : : "ecx", "cc", "memory"); break;
    case 1: __asm__ volatile("sysenter" : "+a"(x) : : "ecx", "edx", "cc", "memory"); break;
    case 2: for (unsigned i = 0; i < 0x3000; i++) int2e(i % 0x2000 + 0x8000, (void *)0); break;                   /* no arguments there */
    case 3: int2e(1, (void *)0xFFFFFFF8u); int2e(1, (void *)0x7FFEFFFCu); int2e(0xFFFFFFFFu, args); int2e(0x80000000u, args); break;
    case 4: __asm__ volatile("mov %w0, %%ds; mov %w0, %%es; mov %w0, %%fs; mov %w0, %%gs; int $0x2e; push %%ss; pop %%ds; push %%ss; pop %%es" : : "r"(0), "a"(1), "d"(args) : "memory"); break;
    case 5: __asm__ volatile("mov %w0, %%gs; int $0x2e" : : "r"(0x2B), "a"(1), "d"(args) : "memory"); break;
    case 6: __asm__ volatile("mov %w0, %%ss" : : "r"(0x10)); break;
    case 7: __asm__ volatile("pushl $0x7FFFFFFF; popfl; int $0x2e; pushl $0x202; popfl" : : "a"(1), "d"(args) : "memory", "cc"); break;      /* NT, AC, IOPL, TF, VM */
    case 8: __asm__ volatile("pushl $0x4000; popfl; int $0x2e; iret" : : "a"(1), "d"(args) : "memory", "cc"); break;                          /* IRET with NT */
    case 9: __asm__ volatile("xorl %%esp, %%esp; int $0x2e; pushl $1" : : "a"(1), "d"(args) : "memory"); break;
    case 10: __asm__ volatile("movl $0xFFFFFFFC, %%esp; int $0x2e; pushl $1" : : "a"(1), "d"(args) : "memory"); break;
    case 11: __asm__ volatile("ljmp $0x08, $1f\n1:"); break;                                                   /* the kernel's code segment */
    case 12: __asm__ volatile("pushl $0x10; pushl $0x1000; pushfl; pushl $0x08; pushl $1f; iret\n1:" ::: "memory"); break;
    /* 64-bit code, segment 0x2B. rcx = a non-canonical or an odd address, then SYSCALL, whose way back is SYSRET elsewhere */
    case 13: __asm__ volatile("ljmp $0x2B, $1f\n1: .byte 0x49,0xBA,0,0,0,0,0,0x90,0,0, 0x31,0xC0, 0x0F,0x05\n"                /* mov r10, 0x0000900000000000; xor eax, eax; syscall */
                              ".byte 0x6A,0x23, 0x68,0,0,0,0, 0x48,0xCB" ::: "memory", "eax", "ecx", "edx"); break;            /* push 0x23; push 0; lretq */
    case 14: __asm__ volatile("ljmp $0x2B, $1f\n1: .byte 0x48,0xBC,0,0,0,0,0,0x80,0xFF,0xFF, 0xB8,1,0,0,0, 0x0F,0x05, 0x50" ::: "memory"); break;       /* rsp = a kernel address; syscall; push */
    case 15: __asm__ volatile("ljmp $0x2B, $1f\n1: .byte 0x48,0xB8,0,0,0,0,0,0x80,0xFF,0xFF, 0x48,0x8B,0x00" ::: "memory", "eax"); break;            /* read the direct map */
    case 16: __asm__ volatile("ljmp $0x2B, $1f\n1: .byte 0x48,0xB8,0,0,0,0,0,0x80,0,0, 0xFF,0xE0" ::: "memory", "eax"); break;                         /* jump to a non-canonical address */
    case 17: __asm__ volatile("ljmp $0x2B, $1f\n1: .byte 0xCD,0x2E, 0x0F,0x0B" ::: "memory"); break;             /* INT 0x2E and an invalid instruction in 64-bit code */
    case 18: { volatile unsigned *p = (volatile unsigned *)0xFFFF0000u; x = *p; break; }
    case 19: { volatile unsigned *p = (volatile unsigned *)0x00100000u; for (unsigned i = 0; i < 0x7F000000u; i += 0x10000) { MEMORY_BASIC_INFORMATION m; if (!VirtualQuery((void *)(0x10000 + i), &m, sizeof m)) break; } x = p != NULL; break; }
    case 20: set_ctx(e_cs); break;
    case 21: set_ctx(e_cs2); break;
    case 22: set_ctx(e_ip); break;
    case 23: set_ctx(e_fl); break;
    case 24: set_ctx(e_fx); { volatile double d = 2; x = (unsigned)(d * 3); } break;
    case 25: set_ctx(e_dr); break;
    case 26: set_ctx(e_seg); break;
    case 27: __asm__ volatile("int $0x20"); break;
    case 28: __asm__ volatile("int $0x02"); break;
    case 29: __asm__ volatile("int $0x0E"); break;
    case 30: __asm__ volatile("hlt"); break;
    case 31: { unsigned char gd[16] = { 0 }; __asm__ volatile("lgdt %0" : : "m"(gd)); break; }
    }
    (void)x;
}
#define N 32
static DWORD WINAPI worker(void *a) { for (int i = 0; i < 8; i++) go((int)(INT_PTR)a); return 0; }

int main(int argc, char **argv)
{
    if (argc > 1) {                                                              /* a victim beside it: numbers that must stay */
        const int n = atoi(argv[1]);
        HANDLE t[4];
        for (int i = 0; i < 4; i++) t[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)n, 0, NULL);
        WaitForMultipleObjects(4, t, TRUE, 10000);
        return 0;
    }
    int ran = 0, wrong = 0;
    volatile double keep = 1.0 / 3; unsigned mx = 0;
    __asm__ volatile("stmxcsr %0" : "=m"(mx));
    for (int n = 0; n < N; n++) {
        char cmd[40]; STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi; DWORD code = 0xDEAD;
        sprintf(cmd, "evil.exe %d", n);
        if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("%d did not start (%lu)\n", n, GetLastError()); wrong++; continue; }
        if (WaitForSingleObject(pi.hProcess, 20000)) { printf("%d hangs\n", n); wrong++; TerminateProcess(pi.hProcess, 1); }
        GetExitCodeProcess(pi.hProcess, &code);
        if (code && (code >> 28) != 0xC && code != 0x80000003u && code != 0x80000004u && code != 0x80000002u) { printf("%d: exit code 0x%lx\n", n, code); wrong++; }
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess); ran++;
        unsigned m2 = 0; __asm__ volatile("stmxcsr %0" : "=m"(m2));
        if (keep != 1.0 / 3 || m2 != mx) { printf("%d changed this process\n", n); wrong++; }
    }
    printf("RESULT evil %s %d attempts\n", wrong ? "FAIL" : "OK", ran);
    return wrong != 0;
}
