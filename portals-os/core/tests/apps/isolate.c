/* isolate.c - memory protection between programs and the kernel.
 *   isolate          starts "isolate victim" and "isolate attack" and checks:
 *   isolate victim   its own copy of a global variable is untouched by the
 *                    parent (separate address spaces);
 *   isolate attack   tries to read and write kernel memory and run
 *                    privileged instructions: every attempt must raise an
 *                    exception (caught by a vectored handler), and the last,
 *                    unhandled one ends only this process. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

static volatile int shared = 0x5555;           /* same address in every process */
static void *jb[5];
static DWORD codes[8];
static int ncodes;

static LONG WINAPI veh(EXCEPTION_POINTERS *ep) {
    if (ncodes < 8) codes[ncodes++] = ep->ExceptionRecord->ExceptionCode;
    __builtin_longjmp(jb, 1);
}

static int try_access(void (*fn)(void)) {
    if (__builtin_setjmp(jb) == 0) { fn(); return 0; }
    return 1;                                  /* the handler jumped back: it faulted */
}
#ifdef _WIN64
#define LOW 0x100000                           /* the kernel's identity map */
#define LOW2 0x200000
#else
#define LOW 0x1000                             /* (above 64 KB is the program's) */
#define LOW2 0x2000
#endif
static void rd_low(void)    { (void)*(volatile char *)LOW; }
#ifdef _WIN64
static void wr_dmap(void)   { *(volatile char *)0xFFFF800000100000ull = 1; }   /* kernel direct map */
#else
static void wr_dmap(void)   { *(volatile char *)0xFFFF1000 = 1; }              /* the end of the 4 GB */
#endif
static void rd_kimg(void)   { (void)*(volatile long long *)0x80000000ull; }      /* framebuffer / below user space */
static void do_cli(void)    { __asm__ volatile("cli"); }
static void do_hlt(void)    { __asm__ volatile("hlt"); }
static void do_wrmsr(void)  { __asm__ volatile("wrmsr" : : "c"(0x1B), "a"(0), "d"(0)); }
#ifdef _WIN64
static void do_mov_cr3(void){ __asm__ volatile("mov %%cr3, %%rax" ::: "rax"); }
#else
static void do_mov_cr3(void){ __asm__ volatile("mov %%cr3, %%eax" ::: "eax"); }
#endif

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "victim")) {
        Sleep(100);                            /* the parent writes its own copy meanwhile */
        printf("victim: shared=0x%x at %p\n", shared, (void *)&shared);
        return shared == 0x5555 ? 0 : 1;
    }
    if (argc > 1 && !strcmp(argv[1], "attack")) {
        void *handle = AddVectoredExceptionHandler(1, veh);
        int faults = try_access(rd_low) + try_access(wr_dmap) + try_access(rd_kimg) + try_access(do_cli) +
                     try_access(do_hlt) + try_access(do_wrmsr) + try_access(do_mov_cr3);
        printf("attack: %d of 7 attempts faulted; codes", faults);
        for (int i = 0; i < ncodes; i++) printf(" %lx", codes[i]);
        printf("\n");
        fflush(stdout);
        RemoveVectoredExceptionHandler(handle);
        if (faults != 7) return 3;
        *(volatile int *)LOW2 = 0xBAD;     /* unhandled: only this process ends */
        return 4;
    }
    shared = 0x1234;
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION v, a;
    char c1[] = "isolate victim", c2[] = "isolate attack";
    if (!CreateProcessA(NULL, c1, NULL, NULL, FALSE, 0, NULL, NULL, &si, &v) ||
        !CreateProcessA(NULL, c2, NULL, NULL, FALSE, 0, NULL, NULL, &si, &a)) {
        printf("RESULT isolate FAIL CreateProcess\n");
        return 1;
    }
    HANDLE both[2] = { v.hProcess, a.hProcess };
    WaitForMultipleObjects(2, both, TRUE, 20000);
    DWORD vc = 99, ac = 99;
    GetExitCodeProcess(v.hProcess, &vc);
    GetExitCodeProcess(a.hProcess, &ac);
    int ok = vc == 0 && ac == 0xC0000005 && shared == 0x1234;
    printf("RESULT isolate %s victim=%lu attacker=0x%lx parent shared=0x%x\n", ok ? "OK" : "FAIL", vc, ac, shared);
    return ok ? 0 : 1;
}
