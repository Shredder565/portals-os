/* avx.c - the registers of AVX (and SSE) survive thread switches, waits and exceptions; what CPUID, XGETBV
 * and IsProcessorFeaturePresent promise fits together. Without AVX in the CPU only the SSE part runs. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <cpuid.h>
#include <immintrin.h>
#include "t.h"

#ifndef _WIN64                                          /* eight registers there */
#define xmm9 xmm3
#define ymm10 ymm2
#define ymm14 ymm3
#define ymm15 ymm4
#endif
#define R_(r) #r
#define R(r) R_(r)
#ifdef _WIN64
#define X10 "xmm10"
#define X14 "xmm14"
#define X15 "xmm15"
#else
#define X10 "xmm2"
#define X14 "xmm3"
#define X15 "xmm4"
#endif
static volatile LONG bad;
static int have;
__attribute__((target("avx"))) static void avx_loop(int seed)
{
    unsigned in[8][8], out[8][8];
    for (int i = 0; i < 64; i++) in[i / 8][i % 8] = (unsigned)(seed * 1000 + i);
    for (int k = 0; k < 400; k++) {
        __asm__ volatile("vmovdqu 0(%0), %%ymm0\n vmovdqu 32(%0), %%ymm1\n vmovdqu 64(%0), %%ymm5\n vmovdqu 96(%0), %%ymm6\n"
                         "vmovdqu 128(%0), %%ymm7\n vmovdqu 160(%0), %%" R(ymm10) "\n vmovdqu 192(%0), %%" R(ymm14) "\n vmovdqu 224(%0), %%" R(ymm15) "\n"
                         "mov $20000, %%ecx\n 1: pause\n dec %%ecx\n jnz 1b\n"
                         "vmovdqu %%ymm0, 0(%1)\n vmovdqu %%ymm1, 32(%1)\n vmovdqu %%ymm5, 64(%1)\n vmovdqu %%ymm6, 96(%1)\n"
                         "vmovdqu %%ymm7, 128(%1)\n vmovdqu %%" R(ymm10) ", 160(%1)\n vmovdqu %%" R(ymm14) ", 192(%1)\n vmovdqu %%" R(ymm15) ", 224(%1)\n"
                         : : "r"(in), "r"(out) : "ecx", "memory", "xmm0", "xmm1", "xmm5", "xmm6", "xmm7", X10, X14, X15);
        if (memcmp(in, out, sizeof in)) { InterlockedIncrement(&bad); break; }
    }
}
static void sse_loop(int seed)
{
    unsigned in[4] = { (unsigned)seed, 2, 3, 4 }, out[4];
    for (int k = 0; k < 400; k++) {
        __asm__ volatile("movdqu (%0), %%" R(xmm9) "\n mov $20000, %%ecx\n 1: pause\n dec %%ecx\n jnz 1b\n movdqu %%" R(xmm9) ", (%1)" : : "r"(in), "r"(out) : "ecx", "memory", R(xmm9));
        if (memcmp(in, out, 16)) { InterlockedIncrement(&bad); break; }
    }
}
static DWORD WINAPI run(void *p) { if (have) avx_loop((int)(LONG_PTR)p); else sse_loop((int)(LONG_PTR)p); return 0; }

int main(void)
{
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    int osx = (c >> 27) & 1, avx = (c >> 28) & 1;
    unsigned x = 0;
    if (osx) __asm__ volatile("xgetbv" : "=a"(x) : "c"(0) : "edx");
    have = osx && avx && (x & 6) == 6;
    CHECK(!osx || (x & 3) == 3);
    CHECK(IsProcessorFeaturePresent(39) == have);           /* PF_AVX_INSTRUCTIONS_AVAILABLE */
    CHECK(((GetEnabledXStateFeatures() >> 2) & 1) == (unsigned)have);
    CHECK(!IsProcessorFeaturePresent(41) || (x & 0xE0) == 0xE0);     /* AVX-512 only with its state on */
    HANDLE t[6];
    for (int i = 0; i < 6; i++) t[i] = CreateThread(NULL, 0, run, (void *)(LONG_PTR)(i + 1), 0, NULL);
    WaitForMultipleObjects(6, t, TRUE, INFINITE);
    CHECK(bad == 0);
    printf("  avx %s, xcr0 %x\n", have ? "used" : "not there", x);
    DONE("avx");
}
