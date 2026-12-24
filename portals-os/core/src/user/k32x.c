/*
 * k32x.c - more of kernel32 (part of portals.dll; its table is searched
 * before kernel32.c's): system information, memory status, time and time
 * zones, versions (Windows 11 23H2: 10.0.22631), code pages (UTF-8 = the
 * ANSI and OEM code page, 1252, 437, 850, Latin-1), FormatMessage with the system message table, SLists,
 * fiber-local storage with callbacks, locales (en-US), LCMapString /
 * CompareString, environment expansion, debug output (to the serial log)
 * and assorted process/thread queries. No file functions here.
 */
#include "user.h"

typedef int BOOL;
typedef u32 DWORD;
#define TRUE 1
#define FALSE 0
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
#define ERROR_INVALID_PARAMETER   87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_NOT_ENOUGH_MEMORY   8
#define ERROR_NO_UNICODE_TRANSLATION 1113
#define ERROR_MR_MID_NOT_FOUND    317
#define ERROR_INVALID_FLAGS       1004
#define ERROR_OLD_WIN_VERSION     1150
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813

/* ==== code pages =============================================================
 * UTF-8 (65001, also CP_ACP and CP_OEMCP: PORTALS_ACP in user.h),
 * Windows-1252, 437, 850, Latin-1, US-ASCII. Shared with ntapi.c
 * (RtlMultiByteToUnicodeN ...). */
static const u16 cp1252_hi[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178 };
static const u16 cp437_hi[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0 };

static u32 real_cp(u32 cp)
{
    switch (cp) {
    case 0: case 3: return PORTALS_ACP;                    /* CP_ACP, CP_THREAD_ACP */
    case 1: return PORTALS_OEMCP;                          /* CP_OEMCP */
    case 2: return 1252;                                   /* CP_MACCP: close enough */
    }
    return cp;
}
static int cp_known(u32 cp) { return cp == 65001 || cp == 1252 || cp == 437 || cp == 28591 || cp == 20127 || cp == 42 || cp == 850; }

static wchar byte_to_wc(u32 cp, u8 c)
{
    if (c < 0x80) return c;
    if (cp == 1252) return c < 0xA0 ? cp1252_hi[c - 0x80] : c;
    if (cp == 437 || cp == 850) return cp437_hi[c - 0x80];
    if (cp == 20127) return 0xFFFD;
    return c;                                              /* Latin-1, symbol */
}
static int wc_to_byte(u32 cp, wchar w)
{
    if (w < 0x80) return w;
    if (cp == 1252) {
        if (w >= 0xA0 && w <= 0xFF) return w;
        for (int i = 0; i < 32; i++) if (cp1252_hi[i] == w) return 0x80 + i;
        return -1;
    }
    if (cp == 437 || cp == 850) { for (int i = 0; i < 128; i++) if (cp437_hi[i] == w) return 0x80 + i; return -1; }
    if (cp == 20127) return -1;
    return w <= 0xFF ? w : -1;
}

/* Returns the number of UTF-16 units (written, or needed if out is NULL);
 * 0 and the error set on failure. strict: fail on invalid UTF-8. */
int cp_mb_to_wc(u32 cp, const char *s, int n, wchar *out, int outn, int strict)
{
    cp = real_cp(cp);
    int k = 0;
    const u8 *p = (const u8 *)s, *e = p + n;
    while (p < e) {
        u32 c;
        if (cp != 65001) c = byte_to_wc(cp, *p++);
        else {
            u8 b = *p;
            int len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
            u32 v = len == 1 ? b : len == 2 ? b & 0x1F : len == 3 ? b & 0x0F : b & 0x07;
            int ok = len && p + len <= e;
            for (int i = 1; ok && i < len; i++) { if ((p[i] & 0xC0) != 0x80) ok = 0; else v = (v << 6) | (p[i] & 0x3F); }
            if (ok && ((len == 2 && v < 0x80) || (len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10FFFF)) ||
                       (v >= 0xD800 && v <= 0xDFFF))) ok = 0;
            if (!ok) {
                if (strict) { set_err(ERROR_NO_UNICODE_TRANSLATION); return 0; }
                c = 0xFFFD;
                p++;
                while (p < e && (*p & 0xC0) == 0x80 && len > 1) { p++; len--; }
            } else { c = v; p += len; }
        }
        if (c >= 0x10000) {
            if (out) { if (k + 2 > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
                       out[k] = (wchar)(0xD800 + ((c - 0x10000) >> 10)); out[k + 1] = (wchar)(0xDC00 + (c & 0x3FF)); }
            k += 2;
        } else {
            if (out) { if (k + 1 > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; } out[k] = (wchar)c; }
            k++;
        }
    }
    return k;
}

int cp_wc_to_mb(u32 cp, const wchar *s, int n, char *out, int outn, const char *defc, int *used)
{
    cp = real_cp(cp);
    int k = 0;
    if (used) *used = 0;
    for (int i = 0; i < n; i++) {
        u32 c = s[i];
        u8 b[4]; int len;
        if (cp == 65001) {
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
            } else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
            if (c < 0x80) { b[0] = (u8)c; len = 1; }
            else if (c < 0x800) { b[0] = (u8)(0xC0 | (c >> 6)); b[1] = (u8)(0x80 | (c & 0x3F)); len = 2; }
            else if (c < 0x10000) { b[0] = (u8)(0xE0 | (c >> 12)); b[1] = (u8)(0x80 | ((c >> 6) & 0x3F)); b[2] = (u8)(0x80 | (c & 0x3F)); len = 3; }
            else { b[0] = (u8)(0xF0 | (c >> 18)); b[1] = (u8)(0x80 | ((c >> 12) & 0x3F)); b[2] = (u8)(0x80 | ((c >> 6) & 0x3F)); b[3] = (u8)(0x80 | (c & 0x3F)); len = 4; }
        } else {
            int v = wc_to_byte(cp, (wchar)c);
            if (v < 0) {
                if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) i++;
                v = defc ? (u8)*defc : '?';
                if (used) *used = 1;
            }
            b[0] = (u8)v; len = 1;
        }
        if (out) {
            if (k + len > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
            memcpy(out + k, b, (size_t)len);
        }
        k += len;
    }
    return k;
}

static int WINAPI MultiByteToWideChar(u32 cp, DWORD fl, const char *s, int n, wchar *out, int outn)
{
    if (!s || outn < 0 || (outn && !out) || !cp_known(real_cp(cp))) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (n < -1 || n == 0) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    int len = n < 0 ? (int)strlen(s) + 1 : n;
    int strict = (fl & 8) != 0;                            /* MB_ERR_INVALID_CHARS */
    int need = cp_mb_to_wc(cp, s, len, NULL, 0, strict);
    if (!need) return 0;
    if (!outn) return need;
    if (need > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    return cp_mb_to_wc(cp, s, len, out, outn, strict);
}

static int WINAPI WideCharToMultiByte(u32 cp, DWORD fl, const wchar *s, int n, char *out, int outn, const char *defc, BOOL *used)
{
    (void)fl;
    u32 rc = real_cp(cp);
    if (!s || outn < 0 || (outn && !out) || !cp_known(rc) || n < -1 || n == 0) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (rc == 65001 && (defc || used)) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    int len = n < 0 ? (int)wcslen(s) + 1 : n;
    int u = 0;
    int need = cp_wc_to_mb(cp, s, len, NULL, 0, defc, &u);
    if (used) *used = u;
    if (!outn) return need;
    if (need > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    return cp_wc_to_mb(cp, s, len, out, outn, defc, used);
}

static u32 WINAPI GetACP(void) { return PORTALS_ACP; }
static u32 WINAPI GetOEMCP(void) { return PORTALS_OEMCP; }
static BOOL WINAPI IsValidCodePage(u32 cp) { return cp_known(cp); }
typedef struct { u32 MaxCharSize; u8 DefaultChar[2]; u8 LeadByte[12]; } CPINFO;
typedef struct { u32 MaxCharSize; u8 DefaultChar[2]; u8 LeadByte[12]; wchar UnicodeDefaultChar; u32 CodePage; wchar CodePageName[260]; } CPINFOEXW;
typedef struct { u32 MaxCharSize; u8 DefaultChar[2]; u8 LeadByte[12]; wchar UnicodeDefaultChar; u32 CodePage; char CodePageName[260]; } CPINFOEXA;
static BOOL WINAPI GetCPInfo(u32 cp, CPINFO *ci)
{
    u32 r = real_cp(cp);
    if (!ci || !cp_known(r)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(ci, 0, sizeof *ci);
    ci->MaxCharSize = r == 65001 ? 4 : 1;
    ci->DefaultChar[0] = '?';
    return TRUE;
}
static const char *cp_name(u32 cp)
{
    switch (cp) {
    case 65001: return "65001 (UTF-8)";
    case 1252: return "1252  (ANSI - Latin I)";
    case 437: return "437   (OEM - United States)";
    case 850: return "850   (OEM - Multilingual Latin I)";
    case 28591: return "28591 (ISO 8859-1 Latin I)";
    case 20127: return "20127 (US-ASCII)";
    }
    return "42    (Symbol)";
}
static BOOL WINAPI GetCPInfoExW(u32 cp, DWORD fl, CPINFOEXW *ci)
{
    (void)fl;
    if (!GetCPInfo(cp, (CPINFO *)ci)) return FALSE;
    ci->UnicodeDefaultChar = 0x3F;
    ci->CodePage = real_cp(cp);
    const char *nm = cp_name(ci->CodePage);
    size_t i = 0;
    for (; nm[i]; i++) ci->CodePageName[i] = (u8)nm[i];
    ci->CodePageName[i] = 0;
    return TRUE;
}
static BOOL WINAPI GetCPInfoExA(u32 cp, DWORD fl, CPINFOEXA *ci)
{
    (void)fl;
    if (!GetCPInfo(cp, (CPINFO *)ci)) return FALSE;
    ci->UnicodeDefaultChar = 0x3F;
    ci->CodePage = real_cp(cp);
    strcpy(ci->CodePageName, cp_name(ci->CodePage));
    return TRUE;
}

/* simple case mapping: Latin-1, Latin Extended-A, Greek, Cyrillic */
wchar ucase_w(wchar c)
{
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c < 0x80) return c;
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7)) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c >= 0x100 && c <= 0x17F) {
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c : c - 1;
        if (c == 0x131) return 'I';
        return (c & 1) ? c - 1 : c;
    }
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}
wchar lcase_w(wchar c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 0x80) return c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c == 0x178) return 0xFF;
    if (c >= 0x100 && c <= 0x17F) {
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
        if (c == 0x130) return 'i';
        return (c & 1) ? c : c + 1;
    }
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}

/* ==== system information ===================================================== */
typedef struct {
    u16 arch, reserved; u32 page_size; void *min_addr, *max_addr; u64 cpu_mask;
    u32 n_cpus, cpu_type, alloc_gran; u16 level, revision;
} SYSTEM_INFO;
static void cpuid(u32 leaf, u32 sub, u32 r[4]) { __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub)); }
static void WINAPI GetSystemInfo(SYSTEM_INFO *si)
{
    memset(si, 0, sizeof *si);
    si->arch = 9;                                          /* PROCESSOR_ARCHITECTURE_AMD64 */
    si->page_size = 4096;
    si->min_addr = (void *)0x10000;
    si->max_addr = (void *)0x7FFFFFFEFFFFull;
    si->n_cpus = (u32)sys_proc_info(0);
    si->cpu_mask = si->n_cpus >= 64 ? ~0ull : (1ull << si->n_cpus) - 1;
    si->cpu_type = 8664;
    si->alloc_gran = 65536;
    u32 r[4];
    cpuid(1, 0, r);
    u32 fam = (r[0] >> 8) & 15, model = (r[0] >> 4) & 15;
    if (fam == 15) fam += (r[0] >> 20) & 0xFF;
    if (fam == 6 || fam >= 15) model |= ((r[0] >> 16) & 15) << 4;
    si->level = (u16)fam;
    si->revision = (u16)((model << 8) | (r[0] & 15));
}

static BOOL WINAPI IsProcessorFeaturePresent(DWORD f)
{
    u32 a[4], b[4], c[4];
    cpuid(1, 0, a);
    cpuid(7, 0, b);
    cpuid(0x80000001, 0, c);
    switch (f) {
    case 1: case 2: case 8: case 9: case 23: return TRUE;  /* FP emulated(no)... cmpxchg8b, RDTSC, PAE, FASTFAIL */
    case 3: return (a[3] >> 23) & 1;                       /* MMX */
    case 6: return (a[3] >> 25) & 1;                       /* SSE */
    case 10: return (a[3] >> 26) & 1;                      /* SSE2 */
    case 12: return (c[3] >> 20) & 1;                      /* NX */
    case 13: return a[2] & 1;                              /* SSE3 */
    case 14: case 15: return (a[2] >> 13) & 1;             /* CMPXCHG16B */
    case 20: return 0;
    case 28: return (a[2] >> 30) & 1;                      /* RDRAND */
    case 32: return (c[3] >> 27) & 1;                      /* RDTSCP */
    case 36: return (a[2] >> 9) & 1;                       /* SSSE3 */
    case 37: return (a[2] >> 19) & 1;                      /* SSE4.1 */
    case 38: return (a[2] >> 20) & 1;                      /* SSE4.2 */
    case 0: case 7: case 17: case 39: case 40: case 41: case 22: return FALSE;   /* no XSAVE/AVX state yet */
    }
    (void)b;
    return FALSE;
}

typedef struct { u32 len, load; u64 total_phys, avail_phys, total_pf, avail_pf, total_virt, avail_virt, avail_ext; } MEMSTATUSEX;
static BOOL WINAPI GlobalMemoryStatusEx(MEMSTATUSEX *m)
{
    if (!m || m->len != sizeof *m) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u64 tot = sys_proc_info(2) * 4096, fr = sys_proc_info(3) * 4096;
    m->total_phys = tot; m->avail_phys = fr;
    m->load = tot ? (u32)((tot - fr) * 100 / tot) : 0;
    m->total_pf = tot; m->avail_pf = fr;
    m->total_virt = 0x7FFFFFFE0000ull; m->avail_virt = 0x7FFFFFFE0000ull - (tot - fr);
    m->avail_ext = 0;
    return TRUE;
}
typedef struct { u32 len, load; u64 total_phys, avail_phys, total_pf, avail_pf, total_virt, avail_virt; } MEMSTATUS;
static void WINAPI GlobalMemoryStatus(MEMSTATUS *m)
{
    MEMSTATUSEX x; x.len = sizeof x;
    GlobalMemoryStatusEx(&x);
    m->len = sizeof *m; m->load = x.load;
    m->total_phys = x.total_phys; m->avail_phys = x.avail_phys; m->total_pf = x.total_pf; m->avail_pf = x.avail_pf;
    m->total_virt = x.total_virt; m->avail_virt = x.avail_virt;
}
static BOOL WINAPI GetPhysicallyInstalledSystemMemory(u64 *kb) { *kb = sys_proc_info(2) * 4; return TRUE; }
static u32 WINAPI GetActiveProcessorCount(u16 group) { (void)group; return (u32)sys_proc_info(0); }
static u16 WINAPI GetActiveProcessorGroupCount(void) { return 1; }
static BOOL WINAPI GetProcessAffinityMask(void *h, u64 *pm, u64 *sm)
{
    (void)h;
    u64 n = sys_proc_info(0), m = n >= 64 ? ~0ull : (1ull << n) - 1;
    if (pm) *pm = m;
    if (sm) *sm = m;
    return TRUE;
}
static BOOL WINAPI SetProcessAffinityMask(void *h, u64 m) { (void)h; (void)m; return TRUE; }
static BOOL WINAPI IsWow64Process(void *h, BOOL *w) { (void)h; *w = FALSE; return TRUE; }
static BOOL WINAPI IsWow64Process2(void *h, u16 *pm, u16 *nm) { (void)h; if (pm) *pm = 0; if (nm) *nm = 0x8664; return TRUE; }
static BOOL WINAPI GetProductInfo(u32 a, u32 b, u32 c, u32 d, u32 *t) { (void)a; (void)b; (void)c; (void)d; *t = 0x30; return TRUE; }   /* PRODUCT_PROFESSIONAL */
static BOOL WINAPI GetComputerNameA(char *b, u32 *n)
{
    if (*n < 8) { *n = 8; set_err(111); return FALSE; }
    strcpy(b, "PORTALS"); *n = 7;
    return TRUE;
}
static BOOL WINAPI GetComputerNameW(wchar *b, u32 *n)
{
    if (*n < 8) { *n = 8; set_err(111); return FALSE; }
    const char *s = "PORTALS";
    for (int i = 0; i < 8; i++) b[i] = (u8)s[i];
    *n = 7;
    return TRUE;
}
static BOOL WINAPI GetComputerNameExW(int type, wchar *b, u32 *n) { (void)type; return GetComputerNameW(b, n); }
static BOOL WINAPI GetComputerNameExA(int type, char *b, u32 *n) { (void)type; return GetComputerNameA(b, n); }

/* ==== versions ================================================================ */
typedef struct { u32 size, major, minor, build, platform; } OSV;
static DWORD WINAPI GetVersion(void) { return (22631u << 16) | 10; }
static BOOL WINAPI GetVersionExA(OSV *v)
{
    if (!v || (v->size != 148 && v->size != 156)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    u32 size = v->size;
    memset((u8 *)v + 4, 0, size - 4);
    v->major = 10; v->minor = 0; v->build = 22631; v->platform = 2;
    if (size == 156) { *(u16 *)((u8 *)v + 152) = 0x100; *((u8 *)v + 154) = 1; }   /* suite, VER_NT_WORKSTATION */
    return TRUE;
}
u32 WINAPI RtlGetVersion(void *v);
static BOOL WINAPI GetVersionExW(OSV *v)
{
    if (!v || (v->size != 276 && v->size != 284)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return RtlGetVersion(v) == 0;
}
u32 WINAPI RtlVerifyVersionInfo(const void *v, u32 type, u64 mask);
static BOOL WINAPI VerifyVersionInfoW(void *v, u32 type, u64 mask)
{
    u32 st = RtlVerifyVersionInfo(v, type, mask);
    if (st == 0) return TRUE;
    set_err(st == 0xC0000059u ? ERROR_OLD_WIN_VERSION : ERROR_INVALID_PARAMETER);
    return FALSE;
}
static BOOL WINAPI VerifyVersionInfoA(void *va, u32 type, u64 mask)
{
    u8 w[284];
    memset(w, 0, sizeof w);
    memcpy(w, va, 20);                                     /* size, major, minor, build, platform */
    *(u32 *)w = 284;
    memcpy(w + 276, (u8 *)va + 148, 8);                    /* service pack, suite, product type */
    return VerifyVersionInfoW(w, type, mask);
}

/* ==== time ===================================================================== */
typedef struct { u16 wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
typedef struct { s16 Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday; } TIME_FIELDS;
static void ft_to_st(u64 ft, SYSTEMTIME *st)
{
    u64 ms = ft / 10000, days = ms / 86400000ull, rem = ms % 86400000ull;
    long long z = (long long)days - 134774 + 719468;
    long long era = z / 146097, doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    st->wYear = (u16)(yoe + era * 400 + (m <= 2)); st->wMonth = (u16)m; st->wDay = (u16)d;
    st->wDayOfWeek = (u16)((days + 1) % 7);
    st->wHour = (u16)(rem / 3600000); st->wMinute = (u16)(rem / 60000 % 60);
    st->wSecond = (u16)(rem / 1000 % 60); st->wMilliseconds = (u16)(rem % 1000);
}
static void WINAPI GetSystemTime(SYSTEMTIME *st) { ft_to_st(filetime_now(), st); }
/* The time zone: KUSER_SHARED_DATA.TimeZoneBias (100 ns units, UTC = local + bias), set by
 * SetTimeZoneInformation (Settings) through win32k's shell call and loaded from the registry
 * (HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation) when the desktop starts. No daylight saving. */
static s64 tz_bias(void)
{
    const volatile u32 *k = (const volatile u32 *)0x7FFE0020;
    for (;;) { u32 hi = k[1], lo = k[0]; if (hi == k[2]) return (s64)((u64)hi << 32 | lo); }
}
static void WINAPI GetLocalTime(SYSTEMTIME *st) { ft_to_st(filetime_now() - (u64)tz_bias(), st); }
static void WINAPI GetSystemTimeAsFileTime(u64 *ft) { *ft = filetime_now(); }
static void WINAPI GetSystemTimePreciseAsFileTime(u64 *ft)
{
    /* the kernel's clock advances per timer tick; add the TSC time since the last tick */
    static u64 base_ft, base_tsc;
    u64 now = filetime_now(), tsc = rdtsc_();
    if (g_tsc_hz && base_tsc && now >= base_ft && now - base_ft < 10000000) {
        u64 est = base_ft + (tsc - base_tsc) / (g_tsc_hz / 10000000 ? g_tsc_hz / 10000000 : 1);
        if (est > now && est < now + 20000) now = est;
    }
    if (!base_tsc || now - base_ft > 5000000) { base_ft = filetime_now(); base_tsc = tsc; }
    *ft = now;
}
static BOOL WINAPI FileTimeToSystemTime(const u64 *ft, SYSTEMTIME *st)
{
    if ((s64)*ft < 0) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    ft_to_st(*ft, st);
    return TRUE;
}
static BOOL WINAPI SystemTimeToFileTime(const SYSTEMTIME *st, u64 *ft)
{
    if (st->wMonth < 1 || st->wMonth > 12 || st->wDay < 1 || st->wDay > 31 || st->wHour > 23 || st->wMinute > 59 ||
        st->wSecond > 59 || st->wMilliseconds > 999 || st->wYear < 1601 || st->wYear > 30827) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    static const u8 mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (st->wYear % 4 == 0 && st->wYear % 100) || st->wYear % 400 == 0;
    if (st->wDay > mdays[st->wMonth - 1] + (st->wMonth == 2 && leap)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    long long y = st->wYear - (st->wMonth <= 2);
    long long era = y / 400, yoe = y - era * 400;
    long long doy = (153 * (st->wMonth + (st->wMonth > 2 ? -3 : 9)) + 2) / 5 + st->wDay - 1;
    long long days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468 + 134774;
    *ft = (u64)(((((days * 24 + st->wHour) * 60 + st->wMinute) * 60 + st->wSecond) * 1000 + st->wMilliseconds) * 10000);
    return TRUE;
}
static BOOL WINAPI FileTimeToLocalFileTime(const u64 *a, u64 *b) { *b = *a - (u64)tz_bias(); return TRUE; }
static BOOL WINAPI LocalFileTimeToFileTime(const u64 *a, u64 *b) { *b = *a + (u64)tz_bias(); return TRUE; }
static BOOL WINAPI SystemTimeToFileTime(const SYSTEMTIME *st, u64 *ft);
static BOOL tz_shift(const s32 *tz, const SYSTEMTIME *in, SYSTEMTIME *out, int to_local)
{
    u64 ft;
    s64 bias = tz ? (s64)*tz * 600000000ll : tz_bias();                  /* TIME_ZONE_INFORMATION.Bias (minutes) comes first */
    if (!SystemTimeToFileTime(in, &ft)) return FALSE;
    ft_to_st(to_local ? ft - (u64)bias : ft + (u64)bias, out);
    return TRUE;
}
static BOOL WINAPI SystemTimeToTzSpecificLocalTime(void *tz, const SYSTEMTIME *u, SYSTEMTIME *l) { return tz_shift(tz, u, l, 1); }
static BOOL WINAPI TzSpecificLocalTimeToSystemTime(void *tz, const SYSTEMTIME *l, SYSTEMTIME *u) { return tz_shift(tz, l, u, 0); }
/* SetSystemTime / SetLocalTime (the time zone is UTC): SeSystemtimePrivilege, checked in the kernel (src/se.c) */
USER_SYSCALL(k32_se_priv, 0x1B12);
static BOOL set_time(const SYSTEMTIME *st, int local)
{
    u64 ft = 0;
    if (!st || !SystemTimeToFileTime(st, &ft)) { set_err(87); return FALSE; }
    if (local) ft += (u64)tz_bias();
    u64 e = k32_se_priv(2 /* SEP_SET_TIME */, ft);
    if (e) { set_err((u32)e); return FALSE; }
    return TRUE;
}
static BOOL WINAPI SetLocalTime(const SYSTEMTIME *st) { return set_time(st, 1); }
static BOOL WINAPI SetSystemTime(const SYSTEMTIME *st) { return set_time(st, 0); }
static long WINAPI CompareFileTime(const u64 *a, const u64 *b) { return *a < *b ? -1 : *a > *b; }

typedef struct { s32 Bias; wchar StdName[32]; SYSTEMTIME StdDate; s32 StdBias; wchar DayName[32]; SYSTEMTIME DayDate; s32 DayBias; } TZI;
typedef struct { TZI tzi; wchar KeyName[128]; u8 DynamicDaylightTimeDisabled, pad[3]; } DTZI;
static void wset(wchar *d, const char *s) { while ((*d++ = (u8)*s++)) ; }
USER_SYSCALL(k32_shell, 0x1024);                           /* win32k NR_Shell: SH_TIMEZONE = 13 */
typedef long (WINAPI *tz_regget_fn)(void *, const wchar *, const wchar *, u32, u32 *, void *, u32 *);
static DWORD WINAPI GetTimeZoneInformation(TZI *tz)
{
    memset(tz, 0, sizeof *tz);
    tz->Bias = (s32)(tz_bias() / 600000000ll);
    wset(tz->StdName, "Coordinated Universal Time");
    static tz_regget_fn rg;
    if (!rg) rg = (tz_regget_fn)find_export(find_dll("advapi32.dll"), "RegGetValueW");
    u32 cb = sizeof tz->StdName - 2;
    if (rg) rg((void *)(s64)(s32)0x80000002, (const wchar *)L"SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation", (const wchar *)L"StandardName", 2, NULL, tz->StdName, &cb);
    memcpy(tz->DayName, tz->StdName, sizeof tz->DayName);
    return 0;                                              /* TIME_ZONE_ID_UNKNOWN: no daylight saving */
}
static BOOL WINAPI SetTimeZoneInformation(const TZI *tz)
{
    if (!tz) { set_err(87); return FALSE; }
    if (!k32_shell(13, (u64)(s64)tz->Bias, (u64)tz->StdName, 0, 0)) { set_err(87); return FALSE; }
    return TRUE;
}
static DWORD WINAPI GetDynamicTimeZoneInformation(DTZI *d)
{
    memset(d, 0, sizeof *d);
    GetTimeZoneInformation(&d->tzi);
    wset(d->KeyName, "UTC");
    return 0;
}
static BOOL WINAPI GetSystemTimes(u64 *idle, u64 *kern, u64 *user)
{
    u64 up = tick_ms() * 10000 * sys_proc_info(0), id = sys_proc_info(4) * 10000;   /* idle ticks of all CPUs (sched.c) */
    if (id > up) id = up;
    if (idle) *idle = id;
    if (kern) *kern = id;                              /* kernel time includes idle time, as on Windows */
    if (user) *user = up - id;
    return TRUE;
}
static BOOL WINAPI GetProcessTimes(void *h, u64 *c, u64 *e, u64 *k, u64 *u)
{
    u64 boot = filetime_now() - tick_ms() * 10000, cpu = 0, start = 0;
    u32 pid = h == (void *)~0ull ? (u32)*(u64 *)(teb() + 0x40) : (u32)sys_get_id((u64)h);
    kproc_info *ki = proc_alloc(128 * sizeof *ki);     /* the process list with CPU times (SYS_PROC_INFO 5) */
    if (ki) {
        int n = (int)sys_proc_info(5, ki, 128);
        for (int i = 0; i < n && i < 128; i++) if (ki[i].pid == pid) { cpu = ki[i].cpu_ms; start = ki[i].start_ms; }
        proc_free(ki);
    }
    if (c) *c = boot + start * 10000;
    if (e) *e = 0;
    if (k) *k = 0;
    if (u) *u = cpu * 10000;
    return TRUE;
}
static BOOL WINAPI GetThreadTimes(void *h, u64 *c, u64 *e, u64 *k, u64 *u) { return GetProcessTimes(h, c, e, k, u); }
static BOOL WINAPI QueryThreadCycleTime(void *h, u64 *c) { (void)h; *c = rdtsc_(); return TRUE; }
static BOOL WINAPI QueryProcessCycleTime(void *h, u64 *c) { (void)h; *c = rdtsc_(); return TRUE; }
static BOOL WINAPI QueryUnbiasedInterruptTime(u64 *t) { *t = tick_ms() * 10000; return TRUE; }
static void WINAPI QueryInterruptTime(u64 *t) { *t = tick_ms() * 10000; }
static void WINAPI QueryInterruptTimePrecise(u64 *t) { *t = g_tsc_hz ? rdtsc_() / (g_tsc_hz / 10000000 ? g_tsc_hz / 10000000 : 1) : tick_ms() * 10000; }
static BOOL WINAPI GetSystemTimeAdjustment(u32 *adj, u32 *inc, BOOL *dis) { *adj = 10000; *inc = 10000; *dis = TRUE; return TRUE; }

/* ==== memory ======================================================================= */
static void *WINAPI LocalReAlloc(void *p, size_t n, u32 flags)
{
    size_t old = proc_size(p);
    void *q = proc_realloc(p, n ? n : 1);
    if (q && (flags & 0x40) && n > old) memset((u8 *)q + old, 0, n - old);
    return q;
}
static size_t WINAPI LocalSize(void *p) { return proc_size(p); }
static void *WINAPI LocalLock(void *p) { return p; }
static BOOL WINAPI LocalUnlock(void *p) { (void)p; return FALSE; }
static u32 WINAPI LocalFlags(void *p) { (void)p; return 0; }
static void *WINAPI LocalHandle(const void *p) { return (void *)p; }
static size_t WINAPI HeapCompact(void *h, u32 f) { (void)h; (void)f; return 0x10000; }
static BOOL WINAPI HeapLock(void *h) { (void)h; return TRUE; }
static BOOL WINAPI HeapUnlock(void *h) { (void)h; return TRUE; }
static BOOL WINAPI HeapWalk(void *h, void *e) { (void)h; (void)e; set_err(259); return FALSE; }   /* ERROR_NO_MORE_ITEMS */
static u32 WINAPI GetProcessHeaps(u32 n, void **hs) { if (n) hs[0] = (void *)0x48454150; return 1; }
static BOOL WINAPI HeapQueryInformation(void *h, int cls, void *info, size_t len, size_t *ret)
{
    (void)h;
    if (ret) *ret = 4;
    if (cls != 0 || len < 4) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    *(u32 *)info = 2;                                      /* low-fragmentation heap */
    return TRUE;
}
static BOOL WINAPI VirtualLock(void *a, size_t n) { (void)a; (void)n; return TRUE; }
static BOOL WINAPI VirtualUnlock(void *a, size_t n) { (void)a; (void)n; return TRUE; }
static void *WINAPI VirtualAllocEx(void *h, void *a, size_t n, u32 t, u32 p)
{
    if (h != (void *)~0ull) { set_err(5); return NULL; }
    u64 r = sys_vm_alloc((u64)a, n, t, p);
    if (!r) set_err(a ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
    return (void *)r;
}
static BOOL WINAPI VirtualFreeEx(void *h, void *a, size_t n, u32 t)
{
    if (h != (void *)~0ull) { set_err(5); return FALSE; }
    if (sys_vm_free((u64)a, n, t) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}
static BOOL WINAPI VirtualProtectEx(void *h, void *a, size_t n, u32 p, u32 *old)
{
    if (h != (void *)~0ull) { set_err(5); return FALSE; }
    u32 o = 0;
    if (sys_vm_protect((u64)a, n, p, &o) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (old) *old = o;
    return TRUE;
}
static size_t WINAPI VirtualQueryEx(void *h, const void *a, void *m, size_t len)
{
    if (h != (void *)~0ull) { set_err(5); return 0; }
    if (len < 48) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (sys_vm_query((u64)a, m) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    return 48;
}
static BOOL WINAPI FlushInstructionCache(void *h, const void *a, size_t n) { (void)h; (void)a; (void)n; return TRUE; }
static size_t WINAPI GetLargePageMinimum(void) { return 0; }
static BOOL WINAPI GetNumaHighestNodeNumber(u32 *n) { *n = 0; return TRUE; }
static BOOL WINAPI SetThreadStackGuarantee(u32 *sz) { if (sz) *sz = 0; return TRUE; }
static void WINAPI GetCurrentThreadStackLimits(u64 *lo, u64 *hi) { *lo = *(u64 *)(teb() + 0x1478); *hi = *(u64 *)(teb() + 0x08); }

/* ==== SLists (kernel32 names) ======================================================= */
void *WINAPI RtlInterlockedPushEntrySList(void *h, void *e);
void *WINAPI RtlInterlockedPopEntrySList(void *h);
void *WINAPI RtlInterlockedFlushSList(void *h);
void *WINAPI RtlInterlockedPushListSListEx(void *h, void *f, void *l, u32 n);
void  WINAPI RtlInitializeSListHead(void *h);
u16   WINAPI RtlQueryDepthSList(void *h);

/* ==== fiber-local storage (with callbacks, called when a thread ends) =============== */
#define FLS_SLOTS 128
#define TEB_FLS(t) (*(u64 **)((t) + 0x17C8))                /* TEB.FlsData */
typedef void (WINAPI *fls_cb)(void *);
static fls_cb fls_callbacks[FLS_SLOTS];
static u8 fls_used[FLS_SLOTS];
static ulock_t fls_lock;
static u64 *fls_data(int create)
{
    u8 *t = teb();
    if (!TEB_FLS(t) && create) {
        u64 *d = proc_alloc(FLS_SLOTS * 8);
        if (d) memset(d, 0, FLS_SLOTS * 8);
        TEB_FLS(t) = d;
    }
    return TEB_FLS(t);
}
static DWORD WINAPI FlsAlloc(fls_cb cb)
{
    ulock(&fls_lock);
    DWORD r = 0xFFFFFFFF;
    for (int i = 1; i < FLS_SLOTS; i++) if (!fls_used[i]) { fls_used[i] = 1; fls_callbacks[i] = cb; r = (DWORD)i; break; }
    uunlock(&fls_lock);
    if (r == 0xFFFFFFFF) set_err(ERROR_NOT_ENOUGH_MEMORY);
    else { u64 *d = fls_data(1); if (d) d[r] = 0; }
    return r;
}
static void *WINAPI FlsGetValue(DWORD i)
{
    if (i >= FLS_SLOTS || !fls_used[i]) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    u64 *d = fls_data(0);
    set_err(0);
    return d ? (void *)d[i] : NULL;
}
static BOOL WINAPI FlsSetValue(DWORD i, void *v)
{
    if (i >= FLS_SLOTS || !fls_used[i]) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u64 *d = fls_data(1);
    if (!d) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    d[i] = (u64)v;
    return TRUE;
}
static BOOL WINAPI FlsFree(DWORD i)
{
    if (i >= FLS_SLOTS || !fls_used[i]) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u64 *d = fls_data(0);
    if (d && d[i] && fls_callbacks[i]) { void *v = (void *)d[i]; d[i] = 0; fls_callbacks[i](v); }
    ulock(&fls_lock);
    fls_used[i] = 0; fls_callbacks[i] = NULL;
    uunlock(&fls_lock);
    return TRUE;
}
static BOOL WINAPI IsThreadAFiber(void) { return FALSE; }
/* the end of a thread (ldr.c) or of the process: run the callbacks of the values set */
void fls_thread_exit(void)
{
    u64 *d = fls_data(0);
    if (!d) return;
    for (int i = 1; i < FLS_SLOTS; i++)
        if (fls_used[i] && d[i] && fls_callbacks[i]) { void *v = (void *)d[i]; d[i] = 0; fls_callbacks[i](v); }
    TEB_FLS(teb()) = NULL;
    proc_free(d);
}

/* ==== FormatMessage ===================================================================== */
static const struct { u32 id; const char *msg; } sys_msgs[] = {
    { 0, "The operation completed successfully." }, { 1, "Incorrect function." },
    { 2, "The system cannot find the file specified." }, { 3, "The system cannot find the path specified." },
    { 4, "The system cannot open the file." }, { 5, "Access is denied." }, { 6, "The handle is invalid." },
    { 8, "Not enough memory resources are available to process this command." },
    { 13, "The data is invalid." }, { 14, "Not enough memory resources are available to complete this operation." },
    { 15, "The system cannot find the drive specified." }, { 18, "There are no more files." },
    { 19, "The media is write protected." }, { 21, "The device is not ready." },
    { 31, "A device attached to the system is not functioning." },
    { 32, "The process cannot access the file because it is being used by another process." },
    { 38, "Reached the end of the file." }, { 39, "The disk is full." }, { 50, "The request is not supported." },
    { 53, "The network path was not found." }, { 80, "The file exists." }, { 87, "The parameter is incorrect." },
    { 109, "The pipe has been ended." }, { 111, "The file name is too long." }, { 112, "There is not enough space on the disk." },
    { 120, "This function is not supported on this system." },
    { 122, "The data area passed to a system call is too small." },
    { 123, "The filename, directory name, or volume label syntax is incorrect." },
    { 126, "The specified module could not be found." }, { 127, "The specified procedure could not be found." },
    { 145, "The directory is not empty." }, { 161, "The specified path is invalid." },
    { 170, "The requested resource is in use." }, { 183, "Cannot create a file when that file already exists." },
    { 187, "The specified system semaphore name was not found." },
    { 193, "%1 is not a valid Win32 application." }, { 203, "The system could not find the environment option that was entered." },
    { 206, "The filename or extension is too long." }, { 234, "More data is available." },
    { 258, "The wait operation timed out." }, { 259, "No more data is available." },
    { 267, "The directory name is invalid." }, { 288, "Attempt to release mutex not owned by caller." },
    { 298, "Too many posts were made to a semaphore." }, { 317, "The system cannot find message text for message number 0x%1 in the message file for %2." },
    { 487, "Attempt to access invalid address." }, { 995, "The I/O operation has been aborted because of either a thread exit or an application request." },
    { 997, "Overlapped I/O operation is in progress." }, { 998, "Invalid access to memory location." },
    { 1004, "Invalid flags." }, { 1113, "No mapping for the Unicode character exists in the target multi-byte code page." },
    { 1114, "A dynamic link library (DLL) initialization routine failed." },
    { 1150, "The specified program requires a newer version of Windows." }, { 1168, "Element not found." },
    { 1314, "A required privilege is not held by the client." }, { 1450, "Insufficient system resources exist to complete the requested service." },
    { 1460, "This operation returned because the timeout period expired." },
    { 1813, "The specified resource type cannot be found in the image file." },
    { 10004, "A blocking operation was interrupted by a call to WSACancelBlockingCall." },
    { 10009, "The file handle supplied is not valid." }, { 10013, "An attempt was made to access a socket in a way forbidden by its access permissions." },
    { 10014, "The system detected an invalid pointer address in attempting to use a pointer argument in a call." },
    { 10022, "An invalid argument was supplied." }, { 10024, "Too many open sockets." },
    { 10035, "A non-blocking socket operation could not be completed immediately." },
    { 10036, "A blocking operation is currently executing." }, { 10038, "An operation was attempted on something that is not a socket." },
    { 10048, "Only one usage of each socket address (protocol/network address/port) is normally permitted." },
    { 10049, "The requested address is not valid in its context." }, { 10050, "A socket operation encountered a dead network." },
    { 10051, "A socket operation was attempted to an unreachable network." },
    { 10053, "An established connection was aborted by the software in your host machine." },
    { 10054, "An existing connection was forcibly closed by the remote host." },
    { 10057, "A request to send or receive data was disallowed because the socket is not connected and (when sending on a datagram socket using a sendto call) no address was supplied." },
    { 10060, "A connection attempt failed because the connected party did not properly respond after a period of time, or established connection failed because connected host has failed to respond." },
    { 10061, "No connection could be made because the target machine actively refused it." },
    { 10065, "A socket operation was attempted to an unreachable host." },
    { 10093, "Either the application has not called WSAStartup, or WSAStartup failed." },
    { 11001, "No such host is known." }, { 11004, "The requested name is valid, but no data of the requested type was found." },
};
static const char *sys_message(u32 id)
{
    if ((id & 0xFFFF0000) == 0x80070000) id &= 0xFFFF;     /* HRESULT_FROM_WIN32 */
    for (size_t i = 0; i < sizeof sys_msgs / sizeof sys_msgs[0]; i++) if (sys_msgs[i].id == id) return sys_msgs[i].msg;
    return NULL;
}

typedef struct { char *b; size_t n, cap; } dbuf;
static void db_put(dbuf *d, const char *s, size_t n)
{
    if (d->n + n + 1 > d->cap) {
        size_t nc = (d->cap ? d->cap * 2 : 256);
        while (nc < d->n + n + 1) nc *= 2;
        char *nb = proc_realloc(d->b, nc);
        if (!nb) return;
        d->b = nb; d->cap = nc;
    }
    memcpy(d->b + d->n, s, n);
    d->n += n;
    d->b[d->n] = 0;
}

#define FM_ALLOCATE_BUFFER 0x100
#define FM_IGNORE_INSERTS  0x200
#define FM_FROM_STRING     0x400
#define FM_FROM_HMODULE    0x800
#define FM_FROM_SYSTEM     0x1000
#define FM_ARGUMENT_ARRAY  0x2000
static u64 fm_arg(va_list *ap, const u64 *arr, int idx, int array)
{
    if (array) return arr[idx - 1];
    /* va_list: the arguments are taken in order of the inserts' numbers */
    va_list c;
    va_copy(c, *ap);
    u64 v = 0;
    for (int i = 0; i < idx; i++) v = va_arg(c, u64);
    va_end(c);
    return v;
}

/* Format src (UTF-8) into d; wide: inserts are wide strings by default. */
static int fm_format(const char *src, u32 flags, va_list *ap, const u64 *arr, int wide, dbuf *d)
{
    int width = flags & 0xFF;
    size_t line_start = 0;
    for (const char *p = src; *p; ) {
        if (*p == '%' && p[1]) {
            p++;
            if (*p >= '1' && *p <= '9') {
                int idx = *p++ - '0';
                if (*p >= '0' && *p <= '9') idx = idx * 10 + (*p++ - '0');
                char spec[32] = "s";
                if (*p == '!') {
                    const char *e = strchr(p + 1, '!');
                    if (e && e - p - 1 < 30) { memcpy(spec, p + 1, (size_t)(e - p - 1)); spec[e - p - 1] = 0; p = e + 1; }
                }
                if (flags & FM_IGNORE_INSERTS) {
                    char t[40];
                    int n = fmt_snprintf(t, sizeof t, "%%%d", idx);
                    db_put(d, t, (size_t)n);
                    if (strcmp(spec, "s")) { db_put(d, "!", 1); db_put(d, spec, strlen(spec)); db_put(d, "!", 1); }
                    continue;
                }
                if (!ap && !arr) return -1;
                char f[40];
                size_t sl = strlen(spec);
                char conv = spec[sl - 1];
                if (wide && (conv == 's' || conv == 'c') && !strchr(spec, 'h') && !strchr(spec, 'l')) {
                    spec[sl - 1] = 'l'; spec[sl] = conv; spec[sl + 1] = 0;
                } else if (!wide && (conv == 'S' || conv == 'C')) {
                    spec[sl - 1] = 'l'; spec[sl] = (char)(conv + 32); spec[sl + 1] = 0;
                }
                fmt_snprintf(f, sizeof f, "%%%s", spec);
                u64 v = fm_arg(ap, arr, idx, arr != NULL);
                char t[512];
                int n;
                if (strchr(spec, 'f') || strchr(spec, 'e') || strchr(spec, 'g')) { double dv; memcpy(&dv, &v, 8); n = fmt_snprintf(t, sizeof t, f, dv); }
                else if (strchr(spec, '*')) n = fmt_snprintf(t, sizeof t, f, (int)v, fm_arg(ap, arr, idx + 1, arr != NULL));
                else n = fmt_snprintf(t, sizeof t, f, v);
                if (n > (int)sizeof t - 1) {                   /* a long string insert */
                    char *big = proc_alloc((size_t)n + 1);
                    if (big) { fmt_snprintf(big, (size_t)n + 1, f, v); db_put(d, big, (size_t)n); proc_free(big); }
                } else db_put(d, t, (size_t)n);
                continue;
            }
            switch (*p) {
            case '0': return 0;                            /* end, no newline */
            case 'n': db_put(d, "\r\n", 2); line_start = d->n; p++; continue;
            case 't': db_put(d, "\t", 1); p++; continue;
            case 'r': db_put(d, "\r", 1); p++; continue;
            case 'b': db_put(d, " ", 1); p++; continue;
            default: db_put(d, p, 1); p++; continue;       /* %% %. %! ... */
            }
        }
        if (width && (*p == '\r' || *p == '\n')) {        /* with a width, line breaks in the text are ignored */
            p++;
            continue;
        }
        db_put(d, p, 1);
        p++;
        if (width && width != 0xFF && d->n - line_start >= (size_t)width) { db_put(d, "\r\n", 2); line_start = d->n; }
    }
    if (width == 0xFF) return 0;
    return 0;
}

static u32 format_message(u32 flags, const void *src, u32 id, void *out, u32 size, va_list *ap, int wide)
{
    const char *text = NULL;
    char *conv = NULL;
    if (flags & FM_FROM_STRING) {
        if (!src) { set_err(ERROR_INVALID_PARAMETER); return 0; }
        if (wide) {
            size_t l = wcslen(src);
            conv = proc_alloc(l * 3 + 1);
            if (!conv) { set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
            size_t k = (size_t)cp_wc_to_mb(65001, src, (int)l, conv, (int)(l * 3), NULL, NULL);
            conv[k] = 0;
            text = conv;
        } else text = src;
    } else {
        if (flags & FM_FROM_SYSTEM) text = sys_message(id);
        if (!text) {
            set_err((flags & (FM_FROM_SYSTEM | FM_FROM_HMODULE)) == FM_FROM_HMODULE ? ERROR_RESOURCE_TYPE_NOT_FOUND : ERROR_MR_MID_NOT_FOUND);
            return 0;
        }
    }
    dbuf d = { NULL, 0, 0 };
    const u64 *arr = (flags & FM_ARGUMENT_ARRAY) ? (const u64 *)ap : NULL;
    if (fm_format(text, flags, arr ? NULL : ap, arr, wide, &d) < 0) { proc_free(conv); proc_free(d.b); set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (!(flags & FM_FROM_STRING) && !(flags & 0xFF)) db_put(&d, "\r\n", 2);   /* system messages end with CR LF */
    proc_free(conv);
    if (!d.b) db_put(&d, "", 0);
    if (!d.b) { set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    u32 n;
    if (wide) {
        n = (u32)cp_mb_to_wc(65001, d.b, (int)d.n, NULL, 0, 0);
        wchar *w;
        if (flags & FM_ALLOCATE_BUFFER) {
            u32 cap = n + 1 > size ? n + 1 : size;
            w = proc_alloc((size_t)cap * 2);
            if (!w) { proc_free(d.b); set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
            *(wchar **)out = w;
        } else {
            if (n + 1 > size) { proc_free(d.b); set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
            w = out;
        }
        cp_mb_to_wc(65001, d.b, (int)d.n, w, (int)n, 0);
        w[n] = 0;
    } else {
        n = (u32)d.n;
        char *a;
        if (flags & FM_ALLOCATE_BUFFER) {
            u32 cap = n + 1 > size ? n + 1 : size;
            a = proc_alloc(cap);
            if (!a) { proc_free(d.b); set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
            *(char **)out = a;
        } else {
            if (n + 1 > size) { proc_free(d.b); set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
            a = out;
        }
        memcpy(a, d.b, n + 1);
    }
    proc_free(d.b);
    return n;
}
static u32 WINAPI FormatMessageA(u32 flags, const void *src, u32 id, u32 lang, char *out, u32 size, va_list *args)
{
    (void)lang;
    return format_message(flags, src, id, out, size, args, 0);
}
static u32 WINAPI FormatMessageW(u32 flags, const void *src, u32 id, u32 lang, wchar *out, u32 size, va_list *args)
{
    (void)lang;
    return format_message(flags, src, id, out, size, args, 1);
}

/* ==== locales: en-US ======================================================================= */
#define LCID_EN_US 0x409
static u32 WINAPI GetUserDefaultLCID(void) { return LCID_EN_US; }
static u16 WINAPI GetUserDefaultLangID(void) { return LCID_EN_US; }
static u16 WINAPI GetUserDefaultUILanguage(void) { return LCID_EN_US; }
static BOOL WINAPI SetThreadLocale(u32 l) { (void)l; return TRUE; }
static u16 WINAPI SetThreadUILanguage(u16 l) { (void)l; return LCID_EN_US; }
static int put_w(wchar *out, int n, const char *s)
{
    int l = (int)strlen(s);
    if (!n) return l + 1;
    if (n < l + 1) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    for (int i = 0; i <= l; i++) out[i] = (u8)s[i];
    return l + 1;
}
static int put_a(char *out, int n, const char *s)
{
    int l = (int)strlen(s);
    if (!n) return l + 1;
    if (n < l + 1) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(out, s, (size_t)l + 1);
    return l + 1;
}
static int WINAPI GetUserDefaultLocaleName(wchar *out, int n) { return put_w(out, n, "en-US"); }
static int WINAPI GetSystemDefaultLocaleName(wchar *out, int n) { return put_w(out, n, "en-US"); }
static u32 WINAPI LocaleNameToLCID(const wchar *name, u32 fl) { (void)name; (void)fl; return LCID_EN_US; }
static int WINAPI LCIDToLocaleName(u32 lcid, wchar *out, int n, u32 fl) { (void)lcid; (void)fl; return put_w(out, n, "en-US"); }
static BOOL WINAPI IsValidLocale(u32 lcid, u32 fl) { (void)fl; return lcid == LCID_EN_US || lcid == 0x400 || lcid == 0x800 || lcid == 0x7F; }
static BOOL WINAPI IsValidLocaleName(const wchar *n) { return n && (!*n || (n[0] == 'e' && n[1] == 'n')); }

static const char *locale_info(u32 type)
{
    switch (type & 0x0FFFFFFF & ~0x80000000u) {
    case 0x01: return "0409";                 /* LOCALE_ILANGUAGE */
    case 0x02: return "English (United States)";   /* LOCALE_SLANGUAGE */
    case 0x1001: return "English";            /* LOCALE_SENGLANGUAGE */
    case 0x1002: return "United States";      /* LOCALE_SENGCOUNTRY */
    case 0x03: return "ENU";                  /* SABBREVLANGNAME */
    case 0x04: return "English";              /* SNATIVELANGNAME */
    case 0x05: return "1";                    /* ICOUNTRY */
    case 0x06: return "United States";        /* SCOUNTRY */
    case 0x07: return "USA";                  /* SABBREVCTRYNAME */
    case 0x08: return "United States";        /* SNATIVECTRYNAME */
    case 0x09: return "0409";                 /* IDEFAULTLANGUAGE */
    case 0x0A: return "1";                    /* IDEFAULTCOUNTRY */
    case 0x0B: return "65001";                /* IDEFAULTCODEPAGE (OEM) */
    case 0x1004: return "65001";              /* IDEFAULTANSICODEPAGE */
    case 0x0C: return ",";                    /* SLIST */
    case 0x0D: return "1";                    /* IMEASURE: US */
    case 0x0E: return ".";                    /* SDECIMAL */
    case 0x0F: return ",";                    /* STHOUSAND */
    case 0x10: return "3;0";                  /* SGROUPING */
    case 0x11: return "2";                    /* IDIGITS */
    case 0x12: return "1";                    /* ILZERO */
    case 0x13: return "0123456789";           /* SNATIVEDIGITS */
    case 0x14: return "$";                    /* SCURRENCY */
    case 0x15: return "USD";                  /* SINTLSYMBOL */
    case 0x16: return ".";                    /* SMONDECIMALSEP */
    case 0x17: return ",";                    /* SMONTHOUSANDSEP */
    case 0x18: return "3;0";                  /* SMONGROUPING */
    case 0x19: return "2";                    /* ICURRDIGITS */
    case 0x1B: return "0";                    /* ICURRENCY */
    case 0x1C: return "0";                    /* INEGCURR */
    case 0x1D: return "/";                    /* SDATE */
    case 0x1E: return ":";                    /* STIME */
    case 0x1F: return "M/d/yyyy";             /* SSHORTDATE */
    case 0x20: return "dddd, MMMM d, yyyy";   /* SLONGDATE */
    case 0x1003: return "h:mm:ss tt";         /* STIMEFORMAT */
    case 0x21: return "0";                    /* IDATE */
    case 0x23: return "0";                    /* ITIME */
    case 0x28: return "AM";                   /* S1159 */
    case 0x29: return "PM";                   /* S2359 */
    case 0x50: return "";                     /* SPOSITIVESIGN */
    case 0x51: return "-";                    /* SNEGATIVESIGN */
    case 0x5C: return "en-US";                /* SNAME / LOCALE_SNAME */
    case 0x6F: return "en";                   /* SPARENT */
    case 0x59: return "en";                   /* SISO639LANGNAME */
    case 0x5A: return "US";                   /* SISO3166CTRYNAME */
    case 0x67: return "eng";                  /* SISO639LANGNAME2 */
    case 0x1009: return "0";                  /* IFIRSTDAYOFWEEK... */
    case 0x100C: return "0";
    case 0x2A: return "Monday"; case 0x2B: return "Tuesday"; case 0x2C: return "Wednesday"; case 0x2D: return "Thursday";
    case 0x2E: return "Friday"; case 0x2F: return "Saturday"; case 0x30: return "Sunday";
    case 0x38: return "January"; case 0x39: return "February"; case 0x3A: return "March"; case 0x3B: return "April";
    case 0x3C: return "May"; case 0x3D: return "June"; case 0x3E: return "July"; case 0x3F: return "August";
    case 0x40: return "September"; case 0x41: return "October"; case 0x42: return "November"; case 0x43: return "December";
    }
    return NULL;
}
static int WINAPI GetLocaleInfoEx(const wchar *loc, u32 type, wchar *out, int n)
{
    (void)loc;
    if (type & 0x20000000) {                               /* LOCALE_RETURN_NUMBER */
        const char *s = locale_info(type & ~0x20000000u);
        if (!s) { set_err(ERROR_INVALID_FLAGS); return 0; }
        if (n < 2 && n) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
        if (n) *(u32 *)out = (u32)strtol(s, NULL, (type & 0xFF) == 1 || (type & 0xFF) == 9 ? 16 : 10);
        return 2;
    }
    const char *s = locale_info(type);
    if (!s) { set_err(ERROR_INVALID_FLAGS); return 0; }
    return put_w(out, n, s);
}
static int WINAPI GetLocaleInfoW(u32 lcid, u32 type, wchar *out, int n) { (void)lcid; return GetLocaleInfoEx(NULL, type, out, n); }
static int WINAPI GetLocaleInfoA(u32 lcid, u32 type, char *out, int n)
{
    (void)lcid;
    const char *s = locale_info(type);
    if (!s) { set_err(ERROR_INVALID_FLAGS); return 0; }
    return put_a(out, n, s);
}

/* character types (C1_*) */
static u16 ctype1(wchar c)
{
    u16 t = 0;
    if (ucase_w(c) == c && lcase_w(c) != c) t |= 0x1 | 0x100;   /* C1_UPPER | C1_ALPHA */
    if (lcase_w(c) == c && ucase_w(c) != c) t |= 0x2 | 0x100;   /* C1_LOWER */
    if (c >= '0' && c <= '9') t |= 0x4;                        /* C1_DIGIT */
    if ((c >= 9 && c <= 13) || c == ' ' || c == 0xA0 || c == 0x3000) t |= 0x8;   /* C1_SPACE */
    if ((c > 32 && c < 127 && !(t & 0x104)) || (c >= 0xA1 && c <= 0xBF) || c == 0xD7 || c == 0xF7) t |= 0x10;   /* C1_PUNCT */
    if (c < 32 || c == 127 || (c >= 0x80 && c < 0xA0)) t |= 0x20;   /* C1_CNTRL */
    if (c == ' ' || c == '\t') t |= 0x40;                       /* C1_BLANK */
    if ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f')) t |= 0x80;   /* C1_XDIGIT */
    if (c >= 0xAA && !(t & 0x13F) && c != 0xFFFD) t |= 0x100;  /* other letters */
    if (c) t |= 0x200;                                          /* C1_DEFINED */
    return t;
}
static BOOL WINAPI GetStringTypeW(u32 type, const wchar *s, int n, u16 *out)
{
    if (!s || !out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (n < 0) n = (int)wcslen(s) + 1;
    for (int i = 0; i < n; i++) {
        wchar c = s[i];
        if (type == 1) out[i] = ctype1(c);
        else if (type == 2) out[i] = (c >= 0x590 && c <= 0x8FF) ? 2 : (c < 0x80 && (ctype1(c) & 0x104)) || ctype1(c) & 0x100 ? 1 : (c >= '0' && c <= '9') ? 3 : (c == ' ') ? 10 : 11;
        else out[i] = 0;
    }
    return TRUE;
}
static BOOL WINAPI GetStringTypeExW(u32 lcid, u32 type, const wchar *s, int n, u16 *out) { (void)lcid; return GetStringTypeW(type, s, n, out); }
static BOOL WINAPI GetStringTypeA(u32 lcid, u32 type, const char *s, int n, u16 *out)
{
    (void)lcid;
    if (n < 0) n = (int)strlen(s) + 1;
    for (int i = 0; i < n; i++) { wchar w = (u8)s[i] < 0x80 ? (u8)s[i] : byte_to_wc(1252, (u8)s[i]); GetStringTypeW(type, &w, 1, out + i); }
    return TRUE;
}
static BOOL WINAPI GetStringTypeExA(u32 lcid, u32 type, const char *s, int n, u16 *out) { return GetStringTypeA(lcid, type, s, n, out); }

#define LCMAP_LOWERCASE 0x100
#define LCMAP_UPPERCASE 0x200
#define LCMAP_SORTKEY   0x400
#define LCMAP_BYTEREV   0x800
#define LCMAP_LINGUISTIC_CASING 0x01000000
#define NORM_IGNORECASE 0x1
static int WINAPI LCMapStringEx(const wchar *loc, u32 flags, const wchar *s, int n, wchar *out, int outn, void *vi, void *r, u64 sh)
{
    (void)loc; (void)vi; (void)r; (void)sh;
    if (!s || outn < 0) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (n < 0) n = (int)wcslen(s) + 1;
    if (flags & LCMAP_SORTKEY) {                           /* bytes: upper-cased UTF-16 big-endian, then 0 */
        int need = n * 2 + 1;
        if (!outn) return need;
        if (outn < need) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
        u8 *o = (u8 *)out;
        int k = 0;
        for (int i = 0; i < n && s[i]; i++) { wchar c = ucase_w(s[i]); o[k++] = (u8)(c >> 8); o[k++] = (u8)c; }
        o[k++] = 0;
        return k;
    }
    if (!outn) return n;
    if (outn < n) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    for (int i = 0; i < n; i++) {
        wchar c = s[i];
        if (flags & LCMAP_LOWERCASE) c = lcase_w(c);
        else if (flags & LCMAP_UPPERCASE) c = ucase_w(c);
        if (flags & LCMAP_BYTEREV) c = (wchar)((c >> 8) | (c << 8));
        out[i] = c;
    }
    return n;
}
static int WINAPI LCMapStringW(u32 lcid, u32 flags, const wchar *s, int n, wchar *out, int outn)
{
    (void)lcid;
    return LCMapStringEx(NULL, flags, s, n, out, outn, NULL, NULL, 0);
}
static int WINAPI LCMapStringA(u32 lcid, u32 flags, const char *s, int n, char *out, int outn)
{
    (void)lcid;
    if (!s) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (n < 0) n = (int)strlen(s) + 1;
    if (!outn) return (flags & LCMAP_SORTKEY) ? n * 2 + 1 : n;
    if (outn < n) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    for (int i = 0; i < n; i++) {
        wchar c = byte_to_wc(1252, (u8)s[i]);
        if (flags & LCMAP_LOWERCASE) c = lcase_w(c);
        else if (flags & LCMAP_UPPERCASE) c = ucase_w(c);
        int b = wc_to_byte(1252, c);
        out[i] = (char)(b < 0 ? s[i] : b);
    }
    return n;
}

/* Linguistic-ish comparison: case-insensitive first (letters before
 * punctuation is not modelled), then lower case before upper case. */
static int compare_w(u32 flags, const wchar *a, int na, const wchar *b, int nb)
{
    if (na < 0) na = (int)wcslen(a);
    if (nb < 0) nb = (int)wcslen(b);
    int n = na < nb ? na : nb, tie = 0;
    for (int i = 0; i < n; i++) {
        wchar x = a[i], y = b[i];
        wchar ux = ucase_w(x), uy = ucase_w(y);
        if (ux != uy) return ux < uy ? 1 : 3;
        if (!tie && x != y && !(flags & NORM_IGNORECASE)) tie = (x == lcase_w(x)) ? 1 : 3;
    }
    if (na != nb) return na < nb ? 1 : 3;
    return tie ? tie : 2;                                  /* CSTR_LESS_THAN / CSTR_EQUAL / CSTR_GREATER_THAN */
}
static int WINAPI CompareStringEx(const wchar *loc, u32 flags, const wchar *a, int na, const wchar *b, int nb, void *vi, void *r, u64 p)
{
    (void)loc; (void)vi; (void)r; (void)p;
    if (!a || !b) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    return compare_w(flags, a, na, b, nb);
}
static int WINAPI CompareStringW(u32 lcid, u32 flags, const wchar *a, int na, const wchar *b, int nb)
{
    (void)lcid;
    return CompareStringEx(NULL, flags, a, na, b, nb, NULL, NULL, 0);
}
static int WINAPI CompareStringA(u32 lcid, u32 flags, const char *a, int na, const char *b, int nb)
{
    (void)lcid;
    if (!a || !b) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (na < 0) na = (int)strlen(a);
    if (nb < 0) nb = (int)strlen(b);
    wchar *wa = proc_alloc((size_t)(na + nb + 2) * 2);
    if (!wa) return 0;
    wchar *wb = wa + na + 1;
    for (int i = 0; i < na; i++) wa[i] = byte_to_wc(1252, (u8)a[i]);
    for (int i = 0; i < nb; i++) wb[i] = byte_to_wc(1252, (u8)b[i]);
    int r = compare_w(flags, wa, na, wb, nb);
    proc_free(wa);
    return r;
}
static int WINAPI CompareStringOrdinal(const wchar *a, int na, const wchar *b, int nb, BOOL ci)
{
    if (!a || !b) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    if (na < 0) na = (int)wcslen(a);
    if (nb < 0) nb = (int)wcslen(b);
    int n = na < nb ? na : nb;
    for (int i = 0; i < n; i++) {
        wchar x = a[i], y = b[i];
        if (ci) { x = ucase_w(x); y = ucase_w(y); }
        if (x != y) return x < y ? 1 : 3;
    }
    return na == nb ? 2 : na < nb ? 1 : 3;
}

/* ==== environment ============================================================================== */
const char *env_get(const char *name);
static size_t expand_env(const char *src, dbuf *d)
{
    for (const char *p = src; *p; ) {
        if (*p == '%') {
            const char *e = strchr(p + 1, '%');
            if (e && e > p + 1 && e - p < 256) {
                char name[256];
                memcpy(name, p + 1, (size_t)(e - p - 1)); name[e - p - 1] = 0;
                const char *v = env_get(name);
                if (v) { db_put(d, v, strlen(v)); p = e + 1; continue; }
                db_put(d, p, (size_t)(e - p)); p = e; continue;   /* unknown: kept as is */
            }
        }
        db_put(d, p, 1);
        p++;
    }
    if (!d->b) db_put(d, "", 0);
    return d->n;
}
static DWORD WINAPI ExpandEnvironmentStringsA(const char *src, char *out, DWORD size)
{
    if (!src) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    dbuf d = { NULL, 0, 0 };
    expand_env(src, &d);
    if (!d.b) { set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    DWORD need = (DWORD)d.n + 1;
    if (out && size >= need) memcpy(out, d.b, need);
    proc_free(d.b);
    return need;
}
static DWORD WINAPI ExpandEnvironmentStringsW(const wchar *src, wchar *out, DWORD size)
{
    if (!src) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    size_t l = wcslen(src);
    char *u = proc_alloc(l * 3 + 1);
    if (!u) { set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    u[cp_wc_to_mb(65001, src, (int)l, u, (int)(l * 3), NULL, NULL)] = 0;
    dbuf d = { NULL, 0, 0 };
    expand_env(u, &d);
    proc_free(u);
    if (!d.b) { set_err(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    DWORD n = (DWORD)cp_mb_to_wc(65001, d.b, (int)d.n, NULL, 0, 0);
    if (out && size >= n + 1) { cp_mb_to_wc(65001, d.b, (int)d.n, out, (int)size, 0); out[n] = 0; }
    proc_free(d.b);
    return n + 1;
}

/* ==== debugging and errors ===================================================================== */
static void debug_out(const char *s)
{
    char b[240];
    proc_flush_stdout();
    while (*s) {
        size_t n = strlen(s) < sizeof b - 1 ? strlen(s) : sizeof b - 1;
        memcpy(b, s, n); b[n] = 0;
        sys_debug(b);                                      /* the kernel log: serial port and screen */
        s += n;
    }
}
static void WINAPI OutputDebugStringA(const char *s) { if (s) debug_out(s); }
static void WINAPI OutputDebugStringW(const wchar *s)
{
    if (!s) return;
    size_t l = wcslen(s);
    char *u = proc_alloc(l * 3 + 1);
    if (!u) return;
    u[cp_wc_to_mb(65001, s, (int)l, u, (int)(l * 3), NULL, NULL)] = 0;
    debug_out(u);
    proc_free(u);
}
static BOOL WINAPI CheckRemoteDebuggerPresent(void *h, BOOL *p) { (void)h; *p = FALSE; return TRUE; }
static u32 error_mode;
static u32 WINAPI SetErrorMode(u32 m) { u32 o = error_mode; error_mode = m; return o; }
static u32 WINAPI GetErrorMode(void) { return error_mode; }
static BOOL WINAPI SetThreadErrorMode(u32 m, u32 *old) { if (old) *old = error_mode; error_mode = m; return TRUE; }
static u32 WINAPI GetThreadErrorMode(void) { return error_mode; }
static void WINAPI RaiseFailFastException(void *rec, void *ctx, u32 fl)
{
    (void)ctx; (void)fl;
    proc_flush_stdout();
    kprintf("\n[portals] %s: fail fast (0x%X)\n", cur->name, rec ? *(u32 *)rec : 0x409);
    cur->exiting = 1;
    sys_exit_process(rec ? *(u32 *)rec : 0xC0000409u);
}
static void WINAPI FatalAppExitA(u32 a, const char *msg) { (void)a; proc_flush_stdout(); kprintf("\n[portals] %s: %s\n", cur->name, msg); cur->exiting = 1; sys_exit_process(255); }
static void WINAPI FatalAppExitW(u32 a, const wchar *msg) { (void)a; proc_flush_stdout(); kprintf("\n[portals] %s: %ls\n", cur->name, msg); cur->exiting = 1; sys_exit_process(255); }

/* ==== processes and threads ============================================================== */
/* The priority class is kept for this process only (the scheduler has thread priorities 1..15).
 * REALTIME_PRIORITY_CLASS needs SeIncreaseBasePriorityPrivilege; without it the class becomes HIGH, like on Windows. */
static u32 prio_class = 0x20;                                                 /* NORMAL_PRIORITY_CLASS */
static u32 WINAPI GetPriorityClass(void *h) { return h == (void *)~0ull ? prio_class : 0x20; }
static BOOL WINAPI SetPriorityClass(void *h, u32 c)
{
    if (c != 0x20 && c != 0x40 && c != 0x80 && c != 0x100 && c != 0x4000 && c != 0x8000 && c != 0x100000 && c != 0x200000) { set_err(87); return FALSE; }
    if (c == 0x100 && k32_se_priv(4 /* SEP_HELD */, 14)) c = 0x80;            /* no SeIncreaseBasePriorityPrivilege: HIGH_PRIORITY_CLASS */
    if (h == (void *)~0ull && c < 0x100000) prio_class = c;
    return TRUE;
}
static BOOL WINAPI ProcessIdToSessionId(u32 pid, u32 *s) { (void)pid; *s = 1; return TRUE; }
static u32 WINAPI WTSGetActiveConsoleSessionId(void) { return 1; }
typedef struct { u16 Group; u8 Number, Reserved; } PROCNUM;
static void WINAPI GetCurrentProcessorNumberEx(PROCNUM *p) { p->Group = 0; p->Number = (u8)sys_proc_info(1); p->Reserved = 0; }
static u32 WINAPI SetThreadIdealProcessor(void *h, u32 n) { (void)h; (void)n; return 0; }
static BOOL WINAPI SetThreadPriorityBoost(void *h, BOOL d) { (void)h; (void)d; return TRUE; }
static BOOL WINAPI GetThreadPriorityBoost(void *h, BOOL *d) { (void)h; *d = FALSE; return TRUE; }
static u32 WINAPI SetThreadExecutionState(u32 f) { (void)f; return 0x80000000u; }
static long WINAPI SetThreadDescription(void *h, const wchar *d) { (void)h; (void)d; return 0; }
static long WINAPI GetThreadDescription(void *h, wchar **d) { (void)h; *d = proc_alloc(2); if (*d) **d = 0; return 0; }
static BOOL WINAPI GetProcessHandleCount(void *h, u32 *n) { (void)h; *n = 16; return TRUE; }
static BOOL WINAPI GetProcessWorkingSetSize(void *h, u64 *mn, u64 *mx) { (void)h; *mn = 0x32000; *mx = 0x159000; return TRUE; }
static BOOL WINAPI SetProcessWorkingSetSize(void *h, u64 mn, u64 mx) { (void)h; (void)mn; (void)mx; return TRUE; }
static BOOL WINAPI GetProcessPriorityBoost(void *h, BOOL *d) { (void)h; *d = FALSE; return TRUE; }
static BOOL WINAPI SetProcessPriorityBoost(void *h, BOOL d) { (void)h; (void)d; return TRUE; }

typedef struct { u64 ProcessorMask; u32 Relationship, pad; u8 data[16]; } SLPI;
static BOOL WINAPI GetLogicalProcessorInformation(SLPI *buf, u32 *len)
{
    u32 n = (u32)sys_proc_info(0), need = (n + 1) * (u32)sizeof(SLPI);
    if (!buf || *len < need) { *len = need; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memset(buf, 0, need);
    for (u32 i = 0; i < n; i++) { buf[i].ProcessorMask = 1ull << i; buf[i].Relationship = 0; }   /* RelationProcessorCore */
    buf[n].ProcessorMask = n >= 64 ? ~0ull : (1ull << n) - 1; buf[n].Relationship = 3;          /* RelationProcessorPackage */
    *len = need;
    return TRUE;
}

/* ==== export table ======================================================================== */
#define E(f) { #f, (void *)f }
const export_t k32x_exports[] = {
    E(MultiByteToWideChar), E(WideCharToMultiByte), E(GetACP), E(GetOEMCP), E(IsValidCodePage), E(GetCPInfo),
    E(GetCPInfoExA), E(GetCPInfoExW), E(GetSystemInfo), { "GetNativeSystemInfo", (void *)GetSystemInfo },
    E(IsProcessorFeaturePresent), E(GlobalMemoryStatusEx), E(GlobalMemoryStatus), E(GetPhysicallyInstalledSystemMemory),
    E(GetActiveProcessorCount), { "GetMaximumProcessorCount", (void *)GetActiveProcessorCount }, E(GetActiveProcessorGroupCount),
    { "GetMaximumProcessorGroupCount", (void *)GetActiveProcessorGroupCount }, E(GetProcessAffinityMask),
    E(SetProcessAffinityMask), E(IsWow64Process), E(IsWow64Process2), E(GetProductInfo), E(GetComputerNameA),
    E(GetComputerNameW), E(GetComputerNameExA), E(GetComputerNameExW),
    E(GetVersion), E(GetVersionExA), E(GetVersionExW), E(VerifyVersionInfoA), E(VerifyVersionInfoW),
    E(GetSystemTime), E(GetLocalTime), E(GetSystemTimeAsFileTime), E(GetSystemTimePreciseAsFileTime),
    E(FileTimeToSystemTime), E(SystemTimeToFileTime), E(FileTimeToLocalFileTime), E(LocalFileTimeToFileTime),
    E(SystemTimeToTzSpecificLocalTime), E(TzSpecificLocalTimeToSystemTime), E(SetLocalTime),
    E(SetSystemTime), E(SetTimeZoneInformation), E(CompareFileTime), E(GetTimeZoneInformation), E(GetDynamicTimeZoneInformation),
    E(GetSystemTimes), E(GetProcessTimes), E(GetThreadTimes), E(QueryThreadCycleTime), E(QueryProcessCycleTime),
    E(QueryUnbiasedInterruptTime), E(QueryInterruptTime), E(QueryInterruptTimePrecise), E(GetSystemTimeAdjustment),
    E(LocalReAlloc), E(LocalSize), E(LocalLock), E(LocalUnlock), E(LocalFlags), E(LocalHandle),
    { "GlobalReAlloc", (void *)LocalReAlloc }, { "GlobalSize", (void *)LocalSize }, { "GlobalLock", (void *)LocalLock },
    { "GlobalUnlock", (void *)LocalUnlock }, { "GlobalFlags", (void *)LocalFlags }, { "GlobalHandle", (void *)LocalHandle },
    E(HeapCompact), E(HeapLock), E(HeapUnlock), E(HeapWalk), E(GetProcessHeaps), E(HeapQueryInformation),
    E(VirtualLock), E(VirtualUnlock), E(VirtualAllocEx), E(VirtualFreeEx), E(VirtualProtectEx), E(VirtualQueryEx),
    E(FlushInstructionCache), E(GetLargePageMinimum), E(GetNumaHighestNodeNumber), E(SetThreadStackGuarantee),
    E(GetCurrentThreadStackLimits),
    { "InitializeSListHead", (void *)RtlInitializeSListHead }, { "InterlockedPushEntrySList", (void *)RtlInterlockedPushEntrySList },
    { "InterlockedPopEntrySList", (void *)RtlInterlockedPopEntrySList }, { "InterlockedFlushSList", (void *)RtlInterlockedFlushSList },
    { "QueryDepthSList", (void *)RtlQueryDepthSList }, { "InterlockedPushListSListEx", (void *)RtlInterlockedPushListSListEx },
    E(FlsAlloc), E(FlsGetValue), E(FlsSetValue), E(FlsFree), E(IsThreadAFiber),
    E(FormatMessageA), E(FormatMessageW),
    E(GetUserDefaultLCID), { "GetSystemDefaultLCID", (void *)GetUserDefaultLCID }, { "GetThreadLocale", (void *)GetUserDefaultLCID },
    E(GetUserDefaultLangID), { "GetSystemDefaultLangID", (void *)GetUserDefaultLangID }, E(GetUserDefaultUILanguage),
    { "GetSystemDefaultUILanguage", (void *)GetUserDefaultUILanguage }, { "GetThreadUILanguage", (void *)GetUserDefaultUILanguage },
    E(SetThreadLocale), E(SetThreadUILanguage), E(GetUserDefaultLocaleName), E(GetSystemDefaultLocaleName),
    E(LocaleNameToLCID), E(LCIDToLocaleName), E(IsValidLocale), E(IsValidLocaleName), E(GetLocaleInfoEx),
    E(GetLocaleInfoW), E(GetLocaleInfoA), E(GetStringTypeW), E(GetStringTypeExW), E(GetStringTypeA), E(GetStringTypeExA),
    E(LCMapStringEx), E(LCMapStringW), E(LCMapStringA), E(CompareStringEx), E(CompareStringW), E(CompareStringA),
    E(CompareStringOrdinal),
    E(ExpandEnvironmentStringsA), E(ExpandEnvironmentStringsW),
    E(OutputDebugStringA), E(OutputDebugStringW), E(CheckRemoteDebuggerPresent), E(SetErrorMode), E(GetErrorMode),
    E(SetThreadErrorMode), E(GetThreadErrorMode), E(RaiseFailFastException), E(FatalAppExitA), E(FatalAppExitW),
    E(GetPriorityClass), E(SetPriorityClass), E(ProcessIdToSessionId), E(WTSGetActiveConsoleSessionId),
    E(GetCurrentProcessorNumberEx), E(SetThreadIdealProcessor), E(SetThreadPriorityBoost), E(GetThreadPriorityBoost),
    E(SetThreadExecutionState), E(SetThreadDescription), E(GetThreadDescription), E(GetProcessHandleCount),
    E(GetProcessWorkingSetSize), E(SetProcessWorkingSetSize), E(GetProcessPriorityBoost), E(SetProcessPriorityBoost),
    E(GetLogicalProcessorInformation),
    { NULL, NULL }
};
