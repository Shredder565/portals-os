/* kuser.c - reads KUSER_SHARED_DATA at 0x7FFE0000 directly, like the MSVC
 * runtime and ntdll do: version 10.0.22631, the clocks advance (tick count,
 * interrupt time, system time agree with GetTickCount / GetSystemTimeAsFileTime),
 * the CPU count matches GetSystemInfo, and the page is read-only. */
#include <windows.h>
#include <stdio.h>

#define KU ((volatile unsigned char *)0x7FFE0000)
#define U16(o) (*(volatile unsigned short *)(KU + (o)))
#define U32(o) (*(volatile unsigned int *)(KU + (o)))
#define U64(o) (*(volatile unsigned long long *)(KU + (o)))

static unsigned long long ksystime(int off)
{
    for (;;) {
        unsigned int h1 = U32(off + 4), lo = U32(off), h2 = U32(off + 8);
        if (h1 == h2) return ((unsigned long long)h1 << 32) | lo;
    }
}

/* writes into the page: must fault (access violation), caught by a vectored handler */
extern void kuser_write(void);
#ifdef _WIN64
#define IP Rip
#define SKIP 11                                          /* the length of the mov */
__asm__(".globl kuser_write\nkuser_write:\n movl $1, 0x7FFE0000\n ret\n");
#else
#define IP Eip
#define SKIP 10
__asm__(".globl _kuser_write\n_kuser_write:\n movl $1, 0x7FFE0000\n ret\n");
#endif
static volatile int faulted;
static LONG WINAPI veh(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ContextRecord->IP == (DWORD_PTR)kuser_write &&
        e->ExceptionRecord->ExceptionInformation[0] == 1 && e->ExceptionRecord->ExceptionInformation[1] == 0x7FFE0000) {
        faulted = 1;
        e->ContextRecord->IP += SKIP;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(void)
{
    int bad = 0;
    unsigned major = U32(0x26C), minor = U32(0x270), build = U32(0x260);
    printf("kuser: version %u.%u.%u, product type %u, arch %u, root %ls\n", major, minor, build, U32(0x264), U16(0x26A),
           (const wchar_t *)(KU + 0x30));
    if (major != 10 || minor != 0 || build != 22631) { printf("kuser: wrong version\n"); bad++; }
    if (U32(0x264) != 1 || U16(0x26A) != 9 || KU[0x268] != 1) { printf("kuser: wrong product type / architecture\n"); bad++; }

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms = { sizeof ms };
    GlobalMemoryStatusEx(&ms);
    printf("kuser: %u active CPUs (GetSystemInfo %lu), %u physical pages (%llu MB), safe boot %u\n", U32(0x3C0),
           si.dwNumberOfProcessors, U32(0x2E8), ms.ullTotalPhys >> 20, KU[0x2EC]);
    if (U32(0x3C0) != si.dwNumberOfProcessors || U32(0x2E8) != ms.ullTotalPhys / 4096 || KU[0x2EC] != 0) bad++;
    if (KU[0x274 + 10] != (IsProcessorFeaturePresent(PF_XMMI64_INSTRUCTIONS_AVAILABLE) != 0) || KU[0x274 + 8] != 1) {
        printf("kuser: processor features differ\n"); bad++;
    }

    unsigned long long it0 = ksystime(0x08), st0 = ksystime(0x14), tc0 = U64(0x320);
    unsigned long long tick_ms0 = (tc0 * U32(0x04)) >> 24;
    DWORD gt = GetTickCount();
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long now = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    Sleep(100);
    unsigned long long it1 = ksystime(0x08), st1 = ksystime(0x14), tc1 = U64(0x320);
    unsigned long long tick_ms1 = (tc1 * U32(0x04)) >> 24;
    long long dt_tick = (long long)(tick_ms1 - tick_ms0), dt_it = (long long)(it1 - it0) / 10000, dt_st = (long long)(st1 - st0) / 10000;
    long long skew_tick = (long long)tick_ms0 - (long long)gt, skew_st = ((long long)st0 - (long long)now) / 10000;
    printf("kuser: after Sleep(100): tick count +%lld ms, interrupt time +%lld ms, system time +%lld ms; "
           "skew vs GetTickCount %lld ms, vs GetSystemTimeAsFileTime %lld ms; time zone bias %lld\n",
           dt_tick, dt_it, dt_st, skew_tick, skew_st, (long long)ksystime(0x20));
    if (dt_tick < 95 || dt_tick > 400 || dt_it < 95 || dt_it > 400 || dt_st < 95 || dt_st > 400) { printf("kuser: clocks do not advance right\n"); bad++; }
    if (skew_tick < -20 || skew_tick > 20 || skew_st < -50 || skew_st > 50) { printf("kuser: clocks disagree with kernel32\n"); bad++; }

    AddVectoredExceptionHandler(1, veh);
    kuser_write();
    if (!faulted || U32(0) == 1) { printf("kuser: the page is writable from user mode!\n"); bad++; }

    if (bad) { printf("RESULT kuser FAILED (%d)\n", bad); return 1; }
    printf("RESULT kuser OK version=%u.%u.%u readonly=1\n", major, minor, build);
    return 0;
}
