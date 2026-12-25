/*
 * kuser.c - KUSER_SHARED_DATA: the page every Windows process can read at
 * 0x7FFE0000 (read-only), kept up to date by the kernel. Programs, the
 * MSVC runtime and copies of ntdll read it directly instead of making a
 * system call: the tick count, the interrupt time, the system time, the
 * time zone bias, the Windows version and build, processor features, the
 * number of CPUs and of physical pages, safe boot mode...
 *
 * mm.c maps the page into every address space (see kuser_map_init there);
 * this file fills it (kuser_init, after the other CPUs started) and updates
 * the clocks on every timer tick of CPU 0 (kuser_tick, 1000 Hz, interrupt
 * context). The layout is the Windows 10/11 x64 one.
 *
 * The clocks are KSYSTEM_TIME triples { LowPart, High1Time, High2Time }:
 * we write High2Time, then LowPart, then High1Time; a reader takes High1,
 * Low, High2 and retries while High1 != High2 (like Windows).
 */
#include "core.h"

#define KU_TICKCOUNT_LOW   0x000
#define KU_TICK_MULT       0x004
#define KU_INTERRUPT_TIME  0x008
#define KU_SYSTEM_TIME     0x014
#define KU_TZ_BIAS         0x020
#define KU_IMAGE_LOW       0x02C
#define KU_IMAGE_HIGH      0x02E
#define KU_SYSTEM_ROOT     0x030
#define KU_TZ_ID           0x240
#define KU_LARGE_PAGE_MIN  0x244
#define KU_BUILD           0x260
#define KU_PRODUCT_TYPE    0x264
#define KU_PRODUCT_VALID   0x268
#define KU_NATIVE_ARCH     0x26A
#define KU_MAJOR           0x26C
#define KU_MINOR           0x270
#define KU_FEATURES        0x274     /* BOOLEAN[64], PF_* */
#define KU_BOOT_ID         0x2C4
#define KU_SUITE_MASK      0x2D0
#define KU_CONSOLE_ID      0x2D8
#define KU_PHYS_PAGES      0x2E8
#define KU_SAFE_BOOT       0x2EC
#define KU_TEST_RET        0x2F8
#define KU_QPC_FREQ        0x300
#define KU_SYSCALL         0x308
#define KU_FULL_PHYS_PAGES 0x310
#define KU_TICKCOUNT       0x320     /* KSYSTEM_TIME / TickCountQuad */
#define KU_COOKIE          0x330
#define KU_UNPARKED_CPUS   0x36A
#define KU_ACTIVE_CPUS     0x3C0
#define KU_ACTIVE_GROUPS   0x3C4
#define KU_XSTATE_ENABLED  0x3D8
#define KU_XSTATE_VOLATILE 0x3E0
#define KU_XSTATE_SIZE     0x3E8
#define KU_XSTATE_FEATURES 0x3F0

#define U8(o)  (*(volatile u8 *)(kuser_page + (o)))
#define U16(o) (*(volatile u16 *)(kuser_page + (o)))
#define U32(o) (*(volatile u32 *)(kuser_page + (o)))
#define U64(o) (*(volatile u64 *)(kuser_page + (o)))

static void set_ksystem_time(u32 off, u64 v)
{
    U32(off + 8) = (u32)(v >> 32);                 /* High2Time */
    __asm__ volatile("" ::: "memory");
    U32(off) = (u32)v;                             /* LowPart */
    __asm__ volatile("" ::: "memory");
    U32(off + 4) = (u32)(v >> 32);                 /* High1Time */
}

/* The time zone (win32/nls/kernel/time_sys.c): TimeZoneBias, in 100 ns units (UTC = local time + bias), daylight saving included */
void kuser_set_timezone(s64 bias_100ns, u32 id)             /* id: 0 no daylight saving, 1 standard time, 2 daylight time */
{
    if (!kuser_page) return;
    set_ksystem_time(KU_TZ_BIAS, (u64)bias_100ns);
    U32(KU_TZ_ID) = id;
}

void kuser_tick(void)
{
    if (!kuser_page) return;
    u64 ms = g_ticks;
    set_ksystem_time(KU_INTERRUPT_TIME, ms * 10000);        /* 100 ns units since boot */
    set_ksystem_time(KU_SYSTEM_TIME, filetime_now());       /* UTC FILETIME */
    U32(KU_TICKCOUNT + 8) = (u32)(ms >> 32);
    __asm__ volatile("" ::: "memory");
    U64(KU_TICKCOUNT) = ms;                                 /* TickCountQuad: one 64-bit store */
    U32(KU_TICKCOUNT_LOW) = (u32)ms;
}

static void cpuid(u32 leaf, u32 r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

void kuser_init(void)
{
    if (!kuser_page) return;
    U32(KU_TICK_MULT) = 1u << 24;                  /* the tick count counts milliseconds */
    set_ksystem_time(KU_TZ_BIAS, 0);               /* until time_sys.c knows better */
    U32(KU_TZ_ID) = 0;
    U16(KU_IMAGE_LOW) = 0x8664;
    U16(KU_IMAGE_HIGH) = 0x8664;
    const char *root = "C:\\PORTALS";
    for (int i = 0; root[i]; i++) U16(KU_SYSTEM_ROOT + 2 * i) = (u8)root[i];
    U32(KU_LARGE_PAGE_MIN) = 0x200000;
    U32(KU_BUILD) = 22631;                         /* Windows 11 23H2, like RtlGetVersion */
    U32(KU_PRODUCT_TYPE) = 1;                      /* NtProductWinNt (a workstation) */
    U8(KU_PRODUCT_VALID) = 1;
    U16(KU_NATIVE_ARCH) = 9;                       /* PROCESSOR_ARCHITECTURE_AMD64 */
    U32(KU_MAJOR) = 10;
    U32(KU_MINOR) = 0;

    u32 a[4], c[4];
    cpuid(1, a);
    cpuid(0x80000001, c);
    static const struct { u8 pf; u8 reg; u8 bit; } feat[] = {      /* reg: 0 = 1.ECX, 1 = 1.EDX, 2 = ext.EDX */
        { 3, 1, 23 }, { 6, 1, 25 }, { 7, 2, 31 }, { 10, 1, 26 }, { 11, 1, 26 }, { 12, 2, 20 }, { 13, 0, 0 },
        { 14, 0, 13 }, { 28, 0, 30 }, { 32, 2, 27 }, { 36, 0, 9 }, { 37, 0, 19 }, { 38, 0, 20 },
    };
    for (unsigned i = 0; i < sizeof feat / sizeof feat[0]; i++) {
        u32 v = feat[i].reg == 0 ? a[2] : feat[i].reg == 1 ? a[3] : c[3];
        U8(KU_FEATURES + feat[i].pf) = (v >> feat[i].bit) & 1;
    }
    U8(KU_FEATURES + 2) = 1;                       /* PF_COMPARE_EXCHANGE_DOUBLE */
    U8(KU_FEATURES + 8) = 1;                       /* PF_RDTSC_INSTRUCTION_AVAILABLE */
    U8(KU_FEATURES + 9) = 1;                       /* PF_PAE_ENABLED */
    U8(KU_FEATURES + 23) = 1;                      /* PF_FASTFAIL_AVAILABLE */
    /* extended state: only what the kernel saves on a thread switch (cpu.c xsave_mask) */
    u32 b7[4];
    cpuid(0, b7);
    if (b7[0] >= 7) cpuid(7, b7); else b7[1] = 0;
    U8(KU_FEATURES + 17) = xsave_mask != 0;        /* PF_XSAVE_ENABLED */
    U8(KU_FEATURES + 39) = (xsave_mask & 4) != 0;                                  /* PF_AVX */
    U8(KU_FEATURES + 40) = (xsave_mask & 4) && (b7[1] & (1u << 5));                /* PF_AVX2 */
    U8(KU_FEATURES + 41) = (xsave_mask & 0xE0) == 0xE0;                            /* PF_AVX512F */

    U32(KU_BOOT_ID) = 1;
    U32(KU_SUITE_MASK) = 0x100;                    /* VER_SUITE_SINGLEUSERTS */
    U32(KU_CONSOLE_ID) = 1;                        /* session 1, like ProcessIdToSessionId */
    u64 pages = mm_total_pages();
    U32(KU_PHYS_PAGES) = (u32)pages;
    U64(KU_FULL_PHYS_PAGES) = pages;
    U8(KU_SAFE_BOOT) = 0;
    U64(KU_TEST_RET) = 0xC3;                       /* ret */
    U64(KU_QPC_FREQ) = g_tsc_hz;                   /* QueryPerformanceFrequency */
    U32(KU_SYSCALL) = 0;                           /* system calls use the SYSCALL instruction */
    U32(KU_COOKIE) = (u32)(rdtsc_() * 0x9E3779B97F4A7C15ull >> 32) | 1;
    U16(KU_UNPARKED_CPUS) = (u16)n_cpus;
    U32(KU_ACTIVE_CPUS) = (u32)n_cpus;
    U8(KU_ACTIVE_GROUPS) = 1;
    U64(KU_XSTATE_ENABLED) = xsave_mask ? xsave_mask : 3;                          /* x87 + SSE (+ AVX ...) */
    U64(KU_XSTATE_VOLATILE) = xsave_mask ? xsave_mask : 3;
    U32(KU_XSTATE_SIZE) = xsave_mask ? fpu_size : 512 + 64;
    for (u32 i = 0; i < 8; i++) {                  /* XSTATE_CONFIGURATION.Features[]: offset, size */
        u32 off = i == 0 ? 0 : i == 1 ? 160 : xstate_off[i], len = i == 0 ? 160 : i == 1 ? 256 : xstate_len[i];
        U32(KU_XSTATE_FEATURES + 8 * i) = off; U32(KU_XSTATE_FEATURES + 8 * i + 4) = len;
    }
    kuser_tick();
    kprintf("[portals] KUSER_SHARED_DATA at 0x7FFE0000 (page 0x%llx%s): Windows 10.0.22631, %d CPU(s)\n",
            virt_to_phys(kuser_page), boot.kuser_phys ? ", its own address" : "", n_cpus);
}
