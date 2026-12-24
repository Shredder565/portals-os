/*
 * pgl.h - common declarations of Portals GL (opengl32.dll): basic types,
 * allocation, the platform layer (threads, time) and vectorisable float math.
 *
 * Everything in src/ is portable C11 so the same files build:
 *   - for Windows (mingw-w64): opengl32.dll on Portals Core (wgl.c on top);
 *   - for the build host (gcc): libpgl.a for the conformance harness in
 *     tests/opengl/ (plat_posix.c instead of plat_win32.c).
 */
#ifndef PGL_H
#define PGL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

#define PGL_INLINE static inline __attribute__((always_inline))
#define PGL_UNUSED __attribute__((unused))
#define PGL_MIN(a, b) ((a) < (b) ? (a) : (b))
#define PGL_MAX(a, b) ((a) > (b) ? (a) : (b))
#define PGL_CLAMP(x, a, b) ((x) < (a) ? (a) : (x) > (b) ? (b) : (x))
#define PGL_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* ---- allocation (the C runtime's; zeroed variant) ---- */
static inline void *pgl_zalloc(size_t n) { return calloc(1, n ? n : 1); }
void *pgl_aligned_alloc(size_t n);           /* 64-byte aligned, zeroed */
void  pgl_aligned_free(void *p);

/* ---- platform layer (plat_win32.c / plat_posix.c) ---- */
int   plat_ncpu(void);
u64   plat_usec(void);                       /* monotonic microseconds */
void  plat_sleep_ms(int ms);
void  plat_log(const char *fmt, ...);        /* debug log (OutputDebugString / stderr) */
typedef void (*plat_task_fn)(void *ctx, int index, int worker);
/* Run fn(ctx, i, worker) for i in [0, n) on the worker pool (the calling
 * thread helps); returns when all are done. worker < plat_pool_size(). */
void  plat_parallel(plat_task_fn fn, void *ctx, int n);
int   plat_pool_size(void);
void  plat_pool_shutdown(void);
void *plat_exec_alloc(size_t n);             /* writable + executable memory for the JIT (whole pages), NULL if refused */
void  plat_exec_ready(void *p, size_t n);    /* code was written: flush caches where needed */
void  plat_exec_free(void *p, size_t n);
typedef struct { volatile long v; } plat_mutex;
void  plat_lock(plat_mutex *m);
void  plat_unlock(plat_mutex *m);

/* ---- small formatted strings ---- */
int pgl_snprintf(char *buf, size_t n, const char *fmt, ...);

/* ---- float math: inline, branch-light, so loops over lanes vectorise ---- */
PGL_INLINE u32   f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
PGL_INLINE float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }
PGL_INLINE float pgl_fabs(float x) { return u2f(f2u(x) & 0x7FFFFFFFu); }
PGL_INLINE float pgl_sqrt(float x) { return __builtin_sqrtf(x); }
PGL_INLINE float pgl_trunc(float x)
{
    float t = (float)(s32)x;
    return pgl_fabs(x) < 8388608.0f ? t : x;
}
PGL_INLINE float pgl_floor(float x)
{
    float t = (float)(s32)x;
    t = t > x ? t - 1.0f : t;
    return pgl_fabs(x) < 8388608.0f ? t : x;
}
PGL_INLINE float pgl_ceil(float x) { return -pgl_floor(-x); }
PGL_INLINE float pgl_round(float x) { return pgl_floor(x + 0.5f); }
PGL_INLINE float pgl_fract(float x) { return x - pgl_floor(x); }
PGL_INLINE float pgl_min(float a, float b) { return a < b ? a : b; }
PGL_INLINE float pgl_max(float a, float b) { return a > b ? a : b; }
PGL_INLINE float pgl_clampf(float x, float a, float b) { return pgl_min(pgl_max(x, a), b); }

/* 2^x (cephes-like polynomial, rel. error ~2e-7) */
PGL_INLINE float pgl_exp2(float x)
{
    x = pgl_clampf(x, -126.99f, 127.99f);
    float i = pgl_floor(x), f = x - i;
    float p = 1.535336188319500e-4f;
    p = p * f + 1.339887440266574e-3f;
    p = p * f + 9.618437357674640e-3f;
    p = p * f + 5.550332471162809e-2f;
    p = p * f + 2.402264791363012e-1f;
    p = p * f + 6.931472028550421e-1f;
    p = p * f + 1.0f;
    return p * u2f((u32)((s32)i + 127) << 23);
}
/* log2(x) (cephes logf polynomial; x <= 0 -> -inf / NaN like libm) */
PGL_INLINE float pgl_log2(float x)
{
    u32 b = f2u(x);
    s32 e = (s32)((b >> 23) & 0xFF) - 127;
    float m = u2f((b & 0x007FFFFFu) | 0x3F800000u);       /* [1, 2) */
    int big = m > 1.41421356f;
    m = big ? m * 0.5f : m;
    e += big;
    float t = m - 1.0f, z = t * t;
    float y = 7.0376836292e-2f;
    y = y * t - 1.1514610310e-1f;
    y = y * t + 1.1676998740e-1f;
    y = y * t - 1.2420140846e-1f;
    y = y * t + 1.4249322787e-1f;
    y = y * t - 1.6668057665e-1f;
    y = y * t + 2.0000714765e-1f;
    y = y * t - 2.4999993993e-1f;
    y = y * t + 3.3333331174e-1f;
    y = y * t * z;
    y += -0.5f * z;
    float ln = t + y;
    float r = ln * 1.44269504088896f + (float)e;
    r = x > 0.0f ? r : (x == 0.0f ? u2f(0xFF800000u) : u2f(0x7FC00000u));
    return (b & 0x7F800000u) == 0x7F800000u && x > 0 ? x : r;   /* +inf, NaN */
}
PGL_INLINE float pgl_exp(float x) { return pgl_exp2(x * 1.44269504088896f); }
PGL_INLINE float pgl_log(float x) { return pgl_log2(x) * 0.69314718055995f; }
PGL_INLINE float pgl_pow(float x, float y)
{
    float r = pgl_exp2(y * pgl_log2(x));
    r = x == 0.0f ? (y > 0.0f ? 0.0f : (y == 0.0f ? 1.0f : u2f(0x7F800000u))) : r;
    return y == 0.0f ? 1.0f : r;
}
/* sin / cos (cephes sinf/cosf: reduction by pi/4, two polynomials) */
PGL_INLINE void pgl_sincos(float x, float *s, float *c)
{
    float sign_s = x < 0 ? -1.0f : 1.0f, ax = pgl_fabs(x);
    float jf = pgl_floor(ax * 1.27323954473516f);
    s32 j = (s32)jf;
    j += j & 1; jf = (float)j;
    float y = ((ax - jf * 0.78515625f) - jf * 2.4187564849853515625e-4f) - jf * 3.77489497744594108e-8f;
    j &= 7;
    float z = y * y;
    float pc = ((2.443315711809948e-5f * z - 1.388731625493765e-3f) * z + 4.166664568298827e-2f) * z * z - 0.5f * z + 1.0f;
    float ps = ((-1.9515295891e-4f * z + 8.3321608736e-3f) * z - 1.6666654611e-1f) * z * y + y;
    int swap = (j == 2 || j == 6);
    float sv = swap ? pc : ps, cv = swap ? ps : pc;
    float ss = (j > 3) ? -1.0f : 1.0f;
    float cs = (j == 2 || j == 4) ? -1.0f : 1.0f;
    *s = sv * ss * sign_s;
    *c = cv * cs;
}
PGL_INLINE float pgl_sin(float x) { float s, c; pgl_sincos(x, &s, &c); return s; }
PGL_INLINE float pgl_cos(float x) { float s, c; pgl_sincos(x, &s, &c); return c; }
/* atan (cephes atanf) */
PGL_INLINE float pgl_atan(float x)
{
    float sign = x < 0 ? -1.0f : 1.0f, ax = pgl_fabs(x), y0, t;
    int big = ax > 2.414213562373095f, mid = ax > 0.4142135623730950f;
    t = big ? -1.0f / ax : (mid ? (ax - 1.0f) / (ax + 1.0f) : ax);
    y0 = big ? 1.5707963267948966f : (mid ? 0.7853981633974483f : 0.0f);
    float z = t * t;
    float y = (((8.05374449538e-2f * z - 1.38776856032e-1f) * z + 1.99777106478e-1f) * z - 3.33329491539e-1f) * z * t + t;
    return sign * (y0 + y);
}
PGL_INLINE float pgl_atan2(float y, float x)
{
    float a = pgl_atan(y / x);
    float r = x > 0 ? a : (x < 0 ? (y >= 0 ? a + 3.14159265358979f : a - 3.14159265358979f)
                                 : (y > 0 ? 1.5707963267948966f : (y < 0 ? -1.5707963267948966f : 0.0f)));
    return r;
}
PGL_INLINE float pgl_asin(float x) { return pgl_atan2(x, pgl_sqrt(pgl_max(0.0f, 1.0f - x * x))); }
PGL_INLINE float pgl_acos(float x) { return pgl_atan2(pgl_sqrt(pgl_max(0.0f, 1.0f - x * x)), x); }

/* float [0,1] -> 24-bit depth. The conversions go through s32 (the values fit): float -> u32 has no SSE2 form, and
 * these sit in the per-lane loops of the rasteriser, which must vectorise */
PGL_INLINE u32 pgl_z24(float f) { f = pgl_clampf(f, 0.0f, 1.0f); u32 v = (u32)(s32)(f * 16777215.0f + 0.5f); return v > 0xFFFFFFu ? 0xFFFFFFu : v; }
/* float [0,1] -> unorm8 with rounding */
PGL_INLINE u32 pgl_unorm8(float f) { f = pgl_clampf(f, 0.0f, 1.0f); return (u32)(s32)(f * 255.0f + 0.5f); }

#endif
