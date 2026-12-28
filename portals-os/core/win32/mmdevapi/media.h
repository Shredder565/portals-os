/*
 * media.h - shared by the sound and media DLLs inside portals.dll
 * (win32/mmdevapi: MMDevAPI + WASAPI + avrt, win32/dsound: DirectSound,
 * win32/mf: Media Foundation subset): kernel32 functions by name, the
 * WAVEFORMATEX family, PROPVARIANT, a little floating-point maths (there is
 * no libm in portals.dll) and a COM object helper.
 */
#ifndef PORTALS_MEDIA_H
#define PORTALS_MEDIA_H
#include "../ole32/com.h"

typedef khandle HANDLE;
typedef u16 WORD;
typedef s64 REFERENCE_TIME;              /* 100 ns units */
typedef u64 QWORD;

/* ---- kernel32, looked up once by name -------------------------------------------- */
typedef HANDLE (WINAPI *k_CreateThread)(void *, size_t, u32 (WINAPI *)(void *), void *, u32, u32 *);
typedef HANDLE (WINAPI *k_CreateEventW)(void *, BOOL, BOOL, const wchar *);
typedef BOOL (WINAPI *k_Handle)(HANDLE);
typedef u32 (WINAPI *k_Wait)(HANDLE, u32);
typedef u32 (WINAPI *k_WaitMulti)(u32, const HANDLE *, BOOL, u32);
typedef BOOL (WINAPI *k_SetPrio)(HANDLE, int);
typedef void (WINAPI *k_Sleep)(u32);
typedef BOOL (WINAPI *k_Qpc)(s64 *);
typedef HANDLE (WINAPI *k_CreateFileW)(const wchar *, u32, u32, void *, u32, u32, HANDLE);
typedef BOOL (WINAPI *k_ReadFile)(HANDLE, void *, u32, u32 *, void *);
typedef BOOL (WINAPI *k_GetFileSizeEx)(HANDLE, s64 *);
typedef BOOL (WINAPI *k_SetFilePointerEx)(HANDLE, s64, s64 *, u32);
typedef void (WINAPI *k_OutputDebugStringA)(const char *);
#define K32(name) ((k_##name)dll_fn("kernel32.dll", #name))
#define INVALID_HANDLE_ ((HANDLE)(s64)-1)
#define INFINITE_ 0xFFFFFFFFu
#define WAIT_OBJECT_0_ 0
#define WAIT_TIMEOUT_ 0x102

static inline HANDLE m_event(int manual) { DLLFN(f, "kernel32.dll", "CreateEventW", k_CreateEventW); return f ? f(NULL, manual, FALSE, NULL) : NULL; }
static inline void m_set(HANDLE h) { DLLFN(f, "kernel32.dll", "SetEvent", k_Handle); if (f && h) f(h); }
static inline void m_close(HANDLE h) { DLLFN(f, "kernel32.dll", "CloseHandle", k_Handle); if (f && h) f(h); }
static inline u32 m_wait(HANDLE h, u32 ms) { DLLFN(f, "kernel32.dll", "WaitForSingleObject", k_Wait); return f ? f(h, ms) : 0xFFFFFFFFu; }
static inline void m_sleep(u32 ms) { DLLFN(f, "kernel32.dll", "Sleep", k_Sleep); if (f) f(ms); }
static inline HANDLE m_thread(u32 (WINAPI *fn)(void *), void *arg, int prio)
{
    DLLFN(ct, "kernel32.dll", "CreateThread", k_CreateThread);
    DLLFN(sp, "kernel32.dll", "SetThreadPriority", k_SetPrio);
    HANDLE t = ct ? ct(NULL, 0, fn, arg, 0, NULL) : NULL;
    if (t && sp && prio) sp(t, prio);
    return t;
}
/* QueryPerformanceCounter in 100 ns units (what IAudioClock / IAudioCaptureClient report) */
static inline u64 m_qpc_hns(void)
{
    DLLFN(q, "kernel32.dll", "QueryPerformanceCounter", k_Qpc);
    DLLFN(fq, "kernel32.dll", "QueryPerformanceFrequency", k_Qpc);
    s64 c = 0, f = 0;
    if (q) q(&c);
    if (fq) fq(&f);
    if (f <= 0) return tick_ms() * 10000;
    return (u64)(c / f) * 10000000 + (u64)(c % f) * 10000000 / (u64)f;   /* no 128-bit division: no libgcc */
}
static inline void m_log(const char *fmt, ...)
{
    char b[200];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    DLLFN(o, "kernel32.dll", "OutputDebugStringA", k_OutputDebugStringA);
    if (o) o(b);
}

/* ---- WAVEFORMATEX family ----------------------------------------------------------- */
#pragma pack(push, 1)
typedef struct {
    u16 wFormatTag, nChannels;
    u32 nSamplesPerSec, nAvgBytesPerSec;
    u16 nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX_;
typedef struct {
    WAVEFORMATEX_ Format;
    u16 wValidBitsPerSample;
    u32 dwChannelMask;
    GUID SubFormat;
} WAVEFORMATEXTENSIBLE_;
#pragma pack(pop)
#define WAVE_FORMAT_PCM_ 1
#define WAVE_FORMAT_IEEE_FLOAT_ 3
#define WAVE_FORMAT_EXTENSIBLE_ 0xFFFE
DEFINE_GUID_(KSDATAFORMAT_SUBTYPE_PCM_, 0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID_(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT_, 0x00000003, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

/* What a WAVEFORMATEX describes, reduced to what the kernel mixer needs.
 * Returns 0 if it is no PCM/float format at all. */
typedef struct { u32 rate; u16 channels, bits, is_float, block; } mfmt_t;
static inline int m_parse_wfx(const WAVEFORMATEX_ *w, mfmt_t *f)
{
    if (!w) return 0;
    u16 tag = w->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE_) {
        if (w->cbSize < 22) return 0;
        const WAVEFORMATEXTENSIBLE_ *x = (const WAVEFORMATEXTENSIBLE_ *)w;
        if (guid_eq(&x->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM_)) tag = WAVE_FORMAT_PCM_;
        else if (guid_eq(&x->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT_)) tag = WAVE_FORMAT_IEEE_FLOAT_;
        else return 0;
    }
    if (tag != WAVE_FORMAT_PCM_ && tag != WAVE_FORMAT_IEEE_FLOAT_) return 0;
    f->rate = w->nSamplesPerSec; f->channels = w->nChannels; f->bits = w->wBitsPerSample;
    f->is_float = tag == WAVE_FORMAT_IEEE_FLOAT_; f->block = w->nBlockAlign;
    if (f->channels < 1 || f->channels > 8 || f->rate < 1000 || f->rate > 192000) return 0;
    if (f->is_float ? f->bits != 32 : (f->bits != 8 && f->bits != 16 && f->bits != 24 && f->bits != 32)) return 0;
    if (f->block != f->channels * f->bits / 8) return 0;
    return 1;
}

/* ---- PROPVARIANT (24 bytes) ------------------------------------------------------------ */
typedef struct { u16 vt, r1, r2, r3; union { void *p; wchar *pwsz; u32 ul; s32 l; u64 uh; struct { u32 cb; u8 *data; } blob; } v; } PROPVARIANT_M;
typedef struct { GUID fmtid; u32 pid; } PROPERTYKEY_;
#define VT_EMPTY_ 0
#define VT_UI4_ 19
#define VT_UI8_ 21
#define VT_LPWSTR_ 31
#define VT_BLOB_ 65
#define VT_CLSID_ 72
static inline wchar *m_wdup(const char *s)
{
    int n = (int)strlen(s) + 1;
    wchar *w = CoTaskMemAlloc((size_t)n * 2 + 2);
    if (w) a2w_(s, w, n + 1);
    return w;
}

/* ---- maths without libm ------------------------------------------------------------------ */
static inline double m_exp2(double x)          /* 2^x, relative error ~1e-15 */
{
    if (x < -1020) return 0;
    if (x > 1020) x = 1020;
    double fl = (double)(s64)x;
    if (fl > x) fl -= 1;
    double f = (x - fl) * 0.69314718055994530942, t = 1, s = 1;   /* e^(f ln2), f in [0, 1) */
    for (int i = 1; i < 18; i++) { t *= f / i; s += t; }
    union { double d; u64 u; } v; v.u = (u64)((s64)fl + 1023) << 52;
    return s * v.d;
}
static inline double m_log2(double x)          /* log2(x), x > 0 */
{
    if (x <= 0) return -1100;
    union { double d; u64 u; } v; v.d = x;
    int e = (int)((v.u >> 52) & 0x7FF) - 1023;
    v.u = (v.u & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;     /* m in [1, 2) */
    double m = v.d;
    if (m > 1.41421356237) { m *= 0.5; e++; }
    double z = (m - 1) / (m + 1), z2 = z * z, s = 0, p = z;          /* ln m = 2 atanh z */
    for (int i = 1; i < 40; i += 2) { s += p / i; p *= z2; }
    return e + 2 * s * 1.44269504088896340736;
}
static inline double m_pow10(double x) { return m_exp2(x * 3.32192809488736234787); }
static inline double m_log10(double x) { return m_log2(x) * 0.30102999566398119521; }
static inline float m_db_to_lin(float db) { return (float)m_pow10(db / 20.0); }
static inline float m_lin_to_db(float lin) { return lin <= 0.0000158f ? -96.0f : (float)(20.0 * m_log10(lin)); }

/* ---- small COM object helper -------------------------------------------------------------- */
#define COM_RELEASE(p) do { if (p) ((IUnknown *)(p))->lpVtbl->Release((IUnknown *)(p)); } while (0)
static inline u32 m_inc(volatile u32 *r) { return __atomic_add_fetch(r, 1, __ATOMIC_SEQ_CST); }
static inline u32 m_dec(volatile u32 *r) { return __atomic_sub_fetch(r, 1, __ATOMIC_SEQ_CST); }
#endif
