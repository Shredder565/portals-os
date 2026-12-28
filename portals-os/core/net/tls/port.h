/*
 * port.h - what the TLS / crypto / X.509 library (core/net/tls) needs from
 * its environment. The same sources build into portals.dll (user mode, the
 * win32/{bcrypt,crypt32,secur32,winhttp,...} DLLs include them) and on the
 * build machine with plain gcc (tests/net/tls: test vectors, OpenSSL interop).
 *
 *   tls_alloc / tls_free / tls_realloc   memory (the process heap in Portals)
 *   tls_random(buf, n)                   cryptographic random bytes
 *                                        (advapi32 RtlGenRandom: ChaCha20 seeded
 *                                        from RDSEED/RDRAND + TSC jitter)
 *   tls_time()                           seconds since 1970-01-01 UTC
 *   tls_wipe(p, n)                       memset that the compiler keeps
 * A third build, PORTALS_KERNEL_BUILD, puts hash.c / aes.c / ec.c into the
 * kernel for the Wi-Fi supplicant (no tls_realloc there: rsa.c, x509.c and
 * tls.c are not part of that build).
 */
#ifndef PORTALS_TLS_PORT_H
#define PORTALS_TLS_PORT_H

#ifdef PORTALS_USER_BUILD
#include "../../src/user/user.h"
static inline void *tls_alloc(size_t n) { return proc_alloc(n ? n : 1); }
static inline void tls_free(void *p) { if (p) proc_free(p); }
static inline void *tls_realloc(void *p, size_t n) { return proc_realloc(p, n ? n : 1); }
static inline s64 tls_time(void) { return (s64)(filetime_now() / 10000000ull) - 11644473600ll; }
static inline void tls_random(void *buf, size_t n)
{
    typedef int (WINAPI *gen_fn)(void *, u32);
    static gen_fn gen;
    if (!gen) gen = (gen_fn)find_export(find_dll("advapi32.dll"), "SystemFunction036");
    u8 *p = buf;
    while (n) { u32 k = n > 0x10000 ? 0x10000 : (u32)n; gen(p, k); p += k; n -= k; }
}
#elif defined(PORTALS_KERNEL_BUILD)
/* inside the kernel (Wi-Fi: core/net/wifi uses the hashes, AES and P-256; drivers/net/wifi/wifi_kernel.c has tls_random) */
#include "../../src/kapi.h"
static inline void *tls_alloc(size_t n) { return kmalloc(n ? n : 1); }
static inline void tls_free(void *p) { if (p) kfree(p); }
static inline s64 tls_time(void) { return (s64)(filetime_now() / 10000000ull) - 11644473600ll; }
void tls_random(void *buf, size_t n);
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
typedef uint16_t wchar;
#define fmt_snprintf snprintf
static inline void *tls_alloc(size_t n) { return malloc(n ? n : 1); }
static inline void tls_free(void *p) { free(p); }
static inline void *tls_realloc(void *p, size_t n) { return realloc(p, n ? n : 1); }
extern s64 tls_host_time_override;              /* tests: pretend it is this time (0 = real clock) */
static inline s64 tls_time(void) { return tls_host_time_override ? tls_host_time_override : (s64)time(NULL); }
void tls_random(void *buf, size_t n);           /* tests/net/tls: /dev/urandom (or a fixed stream) */
#endif

/* The few steps with 128-bit numbers that the big-number code needs; 32-bit compilers have no such type. */
#ifdef __SIZEOF_INT128__
typedef unsigned __int128 u128;
static inline u64 mac64(u64 a, u64 b, u64 add, u64 *c) { u128 s = (u128)a * b + add + *c; *c = (u64)(s >> 64); return (u64)s; }     /* a * b + add + *c */
#else
static inline u64 mac64(u64 a, u64 b, u64 add, u64 *c)
{
    u64 al = (u32)a, ah = a >> 32, bl = (u32)b, bh = b >> 32, ll = al * bl, lh = al * bh, hl = ah * bl, hi = ah * bh;
    u64 mid = (ll >> 32) + (u32)lh + (u32)hl, lo = mid << 32 | (u32)ll;
    hi += (mid >> 32) + (lh >> 32) + (hl >> 32);
    lo += add; hi += lo < add;
    lo += *c; hi += lo < *c;
    *c = hi;
    return lo;
}
#endif
static inline u64 adc64(u64 a, u64 b, u64 *c) { u64 s = a + b, r = s + *c; *c = (s < a) + (r < s); return r; }           /* a + b + *c */
static inline u64 sbb64(u64 a, u64 b, u64 *br) { u64 d = a - b, r = d - *br; *br = (a < b) | (d < *br); return r; }      /* a - b - *br */

static inline void tls_wipe(void *p, size_t n)
{
    volatile u8 *v = p;
    while (n--) *v++ = 0;
}

/* big-endian load/store */
static inline u32 ld32be(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static inline u64 ld64be(const u8 *p) { return (u64)ld32be(p) << 32 | ld32be(p + 4); }
static inline void st32be(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static inline void st64be(u8 *p, u64 v) { st32be(p, (u32)(v >> 32)); st32be(p + 4, (u32)v); }
static inline u32 ld32le(const u8 *p) { return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0]; }
static inline void st32le(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static inline u64 ld64le(const u8 *p) { return (u64)ld32le(p + 4) << 32 | ld32le(p); }
static inline void st64le(u8 *p, u64 v) { st32le(p, (u32)v); st32le(p + 4, (u32)(v >> 32)); }

/* constant-time helpers */
static inline int ct_memeq(const void *a, const void *b, size_t n)   /* 1 if equal; time depends on n only */
{
    const u8 *x = a, *y = b;
    u8 d = 0;
    for (size_t i = 0; i < n; i++) d |= x[i] ^ y[i];
    return (int)((((u32)d) - 1) >> 31);
}
static inline u64 ct_mask64(u64 bit) { return (u64)0 - (bit & 1); }   /* 1 -> all ones, 0 -> 0 */

/* CPU features (x86-64): AES-NI and PCLMULQDQ. tls_cpu_override: tests force the portable code. */
extern int tls_cpu_override;                    /* -1 auto, 0 portable only */
static inline int tls_have_aesni(void)
{
    static int have = -1;
    if (tls_cpu_override == 0) return 0;
    if (have < 0) {
        u32 a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        have = ((c >> 25) & 1) && ((c >> 1) & 1) && ((c >> 19) & 1);   /* AES, PCLMULQDQ, SSE4.1 */
    }
    return have;
}

#endif
