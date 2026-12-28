/*
 * ucrt.c - more of the C runtime for msvcrt.dll and ucrtbase.dll (the
 * api-ms-win-crt-* API sets), part of portals.dll; searched before
 * msvcrt.c's table. What programs built for the Universal CRT
 * (x86_64-w64-mingw32ucrt-gcc, MSVC) and newer mingw msvcrt programs use:
 *
 *   - start-up and exit: onexit tables (_initialize/_register/_execute_onexit_table,
 *     __dllonexit for DLLs), _crt_atexit, program name, errno helpers;
 *   - stdio: the __stdio_common_* entry points (wide printf, *_s variants,
 *     scanf from strings and streams), sscanf/scanf/swprintf and friends;
 *   - conversions: strtod (correctly rounded in practice: x87 extended
 *     precision), strtol family with overflow, wide versions, _itoa family;
 *   - strings: wide string functions, *_s functions, mbstowcs/wcstombs;
 *   - time: gmtime/localtime/mktime/strftime (the time zone is UTC);
 *   - math: the libm of ucrtbase on the x87 unit (sin, exp, pow ...);
 *   - setjmp/longjmp, qsort (introsort), div, rand_s, environment.
 * Streams other than the console go through msvcrt.c's fwrite/fgetc (looked
 * up by name), so they follow whatever FILE support msvcrt.c has.
 */
#define CRT_SOURCE
#include "user.h"

#define EOF (-1)
#define EINVAL 22
#define ERANGE 34
#define ENOMEM 12
#define STRUNCATE 80
static void set_errno(int e) { TEB_ERRNO(teb()) = e; }

/* functions of msvcrt.c / kernel32.c (static there), by name */
static void *crt(const char *n) { return find_export(find_dll("msvcrt.dll"), n); }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
typedef size_t (WINAPI *fwrite_fn)(const void *, size_t, size_t, void *);
typedef int (WINAPI *fgetc_fn)(void *);
typedef int (WINAPI *ungetc_fn)(int, void *);
typedef void *(WINAPI *iob_fn)(unsigned);
static void *stream(unsigned i) { iob_fn f = (iob_fn)crt("__acrt_iob_func"); return f ? f(i) : NULL; }
static size_t stream_write(void *f, const char *s, size_t n)
{
    fwrite_fn w = (fwrite_fn)crt("fwrite");
    return w && n ? w(s, 1, n, f) : 0;
}

/* ==== exit: onexit tables ========================================================= */
typedef void (WINAPI *vfn)(void);
typedef struct { vfn *first, *last, *end; } onexit_table;
static ulock_t onexit_lock;
static int WINAPI crt__initialize_onexit_table(onexit_table *t)
{
    if (!t) return -1;
    if (t->first == t->end) t->first = t->last = t->end = NULL;
    return 0;
}
static int WINAPI crt__register_onexit_function(onexit_table *t, vfn f)
{
    if (!t) return -1;
    ulock(&onexit_lock);
    if (t->last == t->end) {
        size_t n = (size_t)(t->last - t->first), cap = n ? n * 2 : 32;
        vfn *nb = proc_realloc(t->first, cap * sizeof(vfn));
        if (!nb) { uunlock(&onexit_lock); return -1; }
        t->first = nb; t->last = nb + n; t->end = nb + cap;
    }
    *t->last++ = f;
    uunlock(&onexit_lock);
    return 0;
}
static int WINAPI crt__execute_onexit_table(onexit_table *t)
{
    if (!t) return -1;
    ulock(&onexit_lock);
    vfn *first = t->first, *last = t->last;
    t->first = t->last = t->end = NULL;
    uunlock(&onexit_lock);
    while (last > first) { vfn f = *--last; if (f) f(); }
    proc_free(first);
    return 0;
}
/* msvcrt's __dllonexit: the table lives in *begin .. *end (malloc'd) */
static onexit_fn WINAPI crt___dllonexit(onexit_fn f, vfn **begin, vfn **end)
{
    if (!begin || !end) return NULL;
    ulock(&onexit_lock);
    size_t n = *begin ? (size_t)(*end - *begin) : 0;
    size_t cap = *begin ? proc_size(*begin) / sizeof(vfn) : 0;
    if (n + 1 > cap) {
        size_t nc = cap ? cap * 2 : 32;
        vfn *nb = proc_realloc(*begin, nc * sizeof(vfn));
        if (!nb) { uunlock(&onexit_lock); return NULL; }
        *begin = nb;
    }
    (*begin)[n] = (vfn)f;
    *end = *begin + n + 1;
    uunlock(&onexit_lock);
    return f;
}
static int WINAPI crt__crt_atexit(onexit_fn f)
{
    if (cur->n_onexit >= MAX_ONEXIT) return -1;
    ulock(&onexit_lock);
    cur->onexit[cur->n_onexit++] = f;
    uunlock(&onexit_lock);
    return 0;
}
static onexit_table quick_table;
static int WINAPI crt__crt_at_quick_exit(vfn f) { return crt__register_onexit_function(&quick_table, f); }
static void WINAPI crt_quick_exit(int code) { crt__execute_onexit_table(&quick_table); cur->exiting = 1; proc_exit(code); }
static int WINAPI crt__seh_filter_exe(u32 code, void *ep) { (void)code; (void)ep; return 0; }   /* EXCEPTION_CONTINUE_SEARCH */

/* ==== program name, errno, misc runtime state =========================================== */
static char *pgmptr;
static wchar *wpgmptr;
static void init_pgm(void)
{
    if (pgmptr) return;
    pgmptr = cur->path;
    size_t n = strlen(cur->path);
    wpgmptr = proc_alloc((n + 1) * 2);
    if (wpgmptr) { size_t k = utf8_to_utf16(cur->path, n, wpgmptr, n + 1); wpgmptr[k] = 0; }
}
static char **WINAPI crt___p__pgmptr(void) { init_pgm(); return &pgmptr; }
static wchar **WINAPI crt___p__wpgmptr(void) { init_pgm(); return &wpgmptr; }
static int WINAPI crt__get_pgmptr(char **p) { init_pgm(); *p = pgmptr; return 0; }
static int WINAPI crt__get_wpgmptr(wchar **p) { init_pgm(); *p = wpgmptr; return 0; }
static int WINAPI crt__set_errno(int e) { set_errno(e); return 0; }
static int WINAPI crt__get_errno(int *e) { *e = TEB_ERRNO(teb()); return 0; }
static u32 *WINAPI crt___doserrno(void) { return (u32 *)(teb() + ON64(0x68, 0x34)); }   /* the Win32 last error */
static int WINAPI crt__get_doserrno(u32 *e) { *e = TEB_LAST_ERROR(teb()); return 0; }
static int WINAPI crt__set_doserrno(u32 e) { TEB_LAST_ERROR(teb()) = e; return 0; }
static u32 WINAPI crt___threadid(void) { return current_tid_u(); }
static void *WINAPI crt___threadhandle(void) { return (void *)~1ull; }
static int WINAPI crt__getpid(void) { return (int)cur->pid; }
static void *new_handler;
static void *WINAPI crt__set_new_handler(void *h) { void *o = new_handler; new_handler = h; return o; }
static void *WINAPI crt__query_new_handler(void) { return new_handler; }
static int WINAPI crt__callnewh(size_t n) { if (!new_handler) return 0; return ((int (WINAPI *)(size_t))new_handler)(n); }
static int new_mode;
static int WINAPI crt__set_new_mode(int m) { int o = new_mode; new_mode = m; return o; }
static int WINAPI crt__query_new_mode(void) { return new_mode; }
static void WINAPI crt__invalid_parameter(const wchar *e, const wchar *f, const wchar *file, u32 line, uptr r)
{
    (void)e; (void)f; (void)file; (void)line; (void)r;
    proc_flush_stdout();
    kprintf("\n[portals] %s: invalid parameter passed to a C runtime function\n", cur->name);
    cur->exiting = 1;
    sys_exit_process(0xC0000417u);                         /* STATUS_INVALID_CRUNTIME_PARAMETER */
}
static void WINAPI crt__invoke_watson(const wchar *e, const wchar *f, const wchar *file, u32 line, uptr r) { crt__invalid_parameter(e, f, file, line, r); }
static void WINAPI crt__assert(const char *msg, const char *file, unsigned line)
{
    proc_flush_stdout();
    kprintf("Assertion failed: %s, file %s, line %u\n", msg, file, line);
    cur->exiting = 1;
    sys_exit_process(3);
}
static void WINAPI crt__wassert(const wchar *msg, const wchar *file, unsigned line)
{
    proc_flush_stdout();
    kprintf("Assertion failed: %ls, file %ls, line %u\n", msg, file, line);
    cur->exiting = 1;
    sys_exit_process(3);
}
static void *inv_handler;
static void *WINAPI crt__set_invalid_parameter_handler(void *h) { void *o = inv_handler; inv_handler = h; return o; }
static void *WINAPI crt__get_invalid_parameter_handler(void) { return inv_handler; }
static void *WINAPI crt__set_thread_local_invalid_parameter_handler(void *h) { return crt__set_invalid_parameter_handler(h); }
static unsigned WINAPI crt__set_abort_behavior(unsigned f, unsigned m) { (void)f; (void)m; return 0; }
static int WINAPI crt__set_error_mode(int m) { (void)m; return 0; }
static char *WINAPI crt__get_narrow_winmain_command_line(void)
{
    const char *s = cur->cmdline;
    if (*s == '"') { s++; while (*s && *s != '"') s++; if (*s) s++; }
    else while (*s && *s != ' ' && *s != '\t') s++;
    while (*s == ' ' || *s == '\t') s++;
    return (char *)s;
}
static wchar *WINAPI crt__get_wide_winmain_command_line(void)
{
    const wchar *s = cur->cmdlineW;
    if (*s == '"') { s++; while (*s && *s != '"') s++; if (*s) s++; }
    else while (*s && *s != ' ' && *s != '\t') s++;
    while (*s == ' ' || *s == '\t') s++;
    return (wchar *)s;
}
static u32 WINAPI crt__controlfp_s(u32 *cur_, u32 n, u32 m) { (void)n; (void)m; if (cur_) *cur_ = 0x9001F; return 0; }
static u32 WINAPI crt__clearfp(void) { u32 m; __asm__ volatile("stmxcsr %0" : "=m"(m)); u32 c = m & 0x3F; m &= ~0x3Fu; __asm__ volatile("ldmxcsr %0" :: "m"(m)); return c; }
static u32 WINAPI crt__statusfp(void) { u32 m; __asm__ volatile("stmxcsr %0" : "=m"(m)); return m & 0x3F; }
static int WINAPI crt_fegetround(void) { u32 m; __asm__ volatile("stmxcsr %0" : "=m"(m)); return (int)((m >> 13) & 3) << 8; }

/* ==== number conversion ================================================================ */
static int digit_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    return 99;
}
static int is_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }

/* strtoull core: returns the value, *neg, *ovf; *end past the digits (or s if none) */
static u64 parse_u64(const char *s, char **end, int base, int *neg, int *ovf)
{
    const char *p = s;
    *neg = 0; *ovf = 0;
    while (is_space((u8)*p)) p++;
    if (*p == '+' || *p == '-') *neg = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] | 32) == 'x' && digit_val((u8)p[2]) < 16) { p += 2; base = 16; }
    else if (base == 0) base = p[0] == '0' ? 8 : 10;
    if (base < 2 || base > 36) { if (end) *end = (char *)s; set_errno(EINVAL); return 0; }
    u64 v = 0;
    const char *start = p;
    for (;; p++) {
        int d = digit_val((u8)*p);
        if (d >= base) break;
        if (v > (~0ull - (u64)d) / (u64)base) *ovf = 1;
        else v = v * (u64)base + (u64)d;
    }
    if (p == start) { if (end) *end = (char *)s; return 0; }
    if (end) *end = (char *)p;
    return v;
}
static long long WINAPI crt_strtoll(const char *s, char **end, int base)
{
    int neg, ovf;
    u64 v = parse_u64(s, end, base, &neg, &ovf);
    if (ovf || (!neg && v > 0x7FFFFFFFFFFFFFFFull) || (neg && v > 0x8000000000000000ull)) {
        set_errno(ERANGE);
        return neg ? (long long)0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFll;
    }
    return neg ? -(long long)v : (long long)v;
}
static unsigned long long WINAPI crt_strtoull(const char *s, char **end, int base)
{
    int neg, ovf;
    u64 v = parse_u64(s, end, base, &neg, &ovf);
    if (ovf) { set_errno(ERANGE); return ~0ull; }
    return neg ? (u64)-(s64)v : v;
}
static long WINAPI crt_strtol(const char *s, char **end, int base)
{
    int neg, ovf;
    u64 v = parse_u64(s, end, base, &neg, &ovf);
    if (ovf || (!neg && v > 0x7FFFFFFF) || (neg && v > 0x80000000ull)) { set_errno(ERANGE); return neg ? (long)0x80000000 : 0x7FFFFFFF; }
    return neg ? -(long)v : (long)v;
}
static unsigned long WINAPI crt_strtoul(const char *s, char **end, int base)
{
    int neg, ovf;
    u64 v = parse_u64(s, end, base, &neg, &ovf);
    if (ovf || v > 0xFFFFFFFFull) { set_errno(ERANGE); return 0xFFFFFFFF; }
    return neg ? (unsigned long)-(long)v : (unsigned long)v;
}
static int WINAPI crt_atoi(const char *s) { return (int)crt_strtol(s, NULL, 10); }
static long long WINAPI crt_atoll(const char *s) { return crt_strtoll(s, NULL, 10); }

/* strtod: decimal digits -> x87 extended precision -> double */
static long double x_fscale(long double x, long double e) { long double r; __asm__("fscale" : "=t"(r) : "0"(x), "u"(e)); return r; }
static const long double p10[] = { 1e1L, 1e2L, 1e4L, 1e8L, 1e16L, 1e32L, 1e64L, 1e128L, 1e256L, 1e512L, 1e1024L, 1e2048L, 1e4096L };
static long double pow10l_(int e)
{
    long double r = 1.0L;
    for (int i = 0; e && i < 13; i++, e >>= 1) if (e & 1) r *= p10[i];
    return e ? __builtin_infl() : r;
}
static int lower_eq(const char *s, const char *w) { for (; *w; s++, w++) if ((*s | 32) != *w) return 0; return 1; }

static double str_to_d(const char *s, char **end)
{
    const char *p = s;
    while (is_space((u8)*p)) p++;
    int neg = 0;
    if (*p == '+' || *p == '-') neg = *p++ == '-';
    double r;
    if (lower_eq(p, "inf")) {
        p += 3;
        if (lower_eq(p, "inity")) p += 5;
        r = __builtin_inf();
    } else if (lower_eq(p, "nan")) {
        p += 3;
        if (*p == '(') { const char *q = p + 1; while ((*q >= '0' && *q <= '9') || ((*q | 32) >= 'a' && (*q | 32) <= 'z') || *q == '_') q++; if (*q == ')') p = q + 1; }
        r = __builtin_nan("");
    } else if (p[0] == '0' && (p[1] | 32) == 'x' && (digit_val((u8)p[2]) < 16 || (p[2] == '.' && digit_val((u8)p[3]) < 16))) {
        p += 2;
        u64 m = 0; int bexp = 0, any = 0, dot = 0;
        for (;; p++) {
            if (*p == '.' && !dot) { dot = 1; continue; }
            int d = digit_val((u8)*p);
            if (d >= 16) break;
            any = 1;
            if (m >> 60) { if (!dot) bexp += 4; if (d) m |= 1; }   /* sticky */
            else { m = m * 16 + (u64)d; if (dot) bexp -= 4; }
        }
        if (!any) { if (end) *end = (char *)s; return 0; }
        if ((*p | 32) == 'p') {
            const char *q = p + 1;
            int en = 0, ev = 0;
            if (*q == '+' || *q == '-') en = *q++ == '-';
            if (*q >= '0' && *q <= '9') {
                while (*q >= '0' && *q <= '9') { if (ev < 100000) ev = ev * 10 + (*q - '0'); q++; }
                bexp += en ? -ev : ev;
                p = q;
            }
        }
        long double v = (long double)(s64)(m >> 1) * 2.0L + (long double)(m & 1);
        v = x_fscale(v, (long double)bexp);
        r = (double)v;
        if (r == __builtin_inf() || (r == 0 && m)) set_errno(ERANGE);
    } else {
        u64 m = 0; int nd = 0, dexp = 0, any = 0, dot = 0, sticky = 0;
        for (;; p++) {
            if (*p == '.' && !dot) { dot = 1; continue; }
            if (*p < '0' || *p > '9') break;
            any = 1;
            int d = *p - '0';
            if (nd < 18) { if (m || d) { m = m * 10 + (u64)d; nd++; } if (dot) dexp--; }
            else { if (!dot) dexp++; if (d) sticky = 1; }
        }
        if (!any) { if (end) *end = (char *)s; return 0; }
        if ((*p | 32) == 'e') {
            const char *q = p + 1;
            int en = 0, ev = 0;
            if (*q == '+' || *q == '-') en = *q++ == '-';
            if (*q >= '0' && *q <= '9') {
                while (*q >= '0' && *q <= '9') { if (ev < 100000) ev = ev * 10 + (*q - '0'); q++; }
                dexp += en ? -ev : ev;
                p = q;
            }
        }
        if (!m) r = 0;
        else {
            long double v = (long double)(s64)m;
            if (sticky) v += 0.5L;                         /* digits beyond 18: nudge for rounding */
            if (dexp + nd > 310) v = __builtin_infl();
            else if (dexp + nd < -330) v = 0;
            else if (dexp >= 0) v *= pow10l_(dexp);
            else v /= pow10l_(-dexp);
            r = (double)v;
            if (r == __builtin_inf() || r == 0) set_errno(ERANGE);
        }
    }
    if (end) *end = (char *)p;
    return neg ? -r : r;
}
static double WINAPI crt_strtod(const char *s, char **e) { return str_to_d(s, e); }
static float WINAPI crt_strtof(const char *s, char **e) { return (float)str_to_d(s, e); }
static double WINAPI crt_atof(const char *s) { return str_to_d(s, NULL); }
static double WINAPI crt__strtod_l(const char *s, char **e, void *l) { (void)l; return str_to_d(s, e); }
static int WINAPI crt__atodbl(double *r, char *s) { *r = str_to_d(s, NULL); return 0; }

/* wide versions: through a narrow copy */
static char *narrow(const wchar *w, char *buf, size_t n)
{
    size_t i = 0;
    for (; w[i] && i < n - 1; i++) buf[i] = w[i] < 128 ? (char)w[i] : '\x7f';
    buf[i] = 0;
    return buf;
}
static long WINAPI crt_wcstol(const wchar *s, wchar **end, int base)
{ char b[128], *e; long r = crt_strtol(narrow(s, b, sizeof b), &e, base); if (end) *end = (wchar *)s + (e - b); return r; }
static unsigned long WINAPI crt_wcstoul(const wchar *s, wchar **end, int base)
{ char b[128], *e; unsigned long r = crt_strtoul(narrow(s, b, sizeof b), &e, base); if (end) *end = (wchar *)s + (e - b); return r; }
static long long WINAPI crt_wcstoll(const wchar *s, wchar **end, int base)
{ char b[128], *e; long long r = crt_strtoll(narrow(s, b, sizeof b), &e, base); if (end) *end = (wchar *)s + (e - b); return r; }
static unsigned long long WINAPI crt_wcstoull(const wchar *s, wchar **end, int base)
{ char b[128], *e; unsigned long long r = crt_strtoull(narrow(s, b, sizeof b), &e, base); if (end) *end = (wchar *)s + (e - b); return r; }
static double WINAPI crt_wcstod(const wchar *s, wchar **end)
{ char b[512], *e; double r = str_to_d(narrow(s, b, sizeof b), &e); if (end) *end = (wchar *)s + (e - b); return r; }
static float WINAPI crt_wcstof(const wchar *s, wchar **end) { return (float)crt_wcstod(s, end); }
static int WINAPI crt__wtoi(const wchar *s) { return (int)crt_wcstol(s, NULL, 10); }
static long long WINAPI crt__wtoi64(const wchar *s) { return crt_wcstoll(s, NULL, 10); }
static double WINAPI crt__wtof(const wchar *s) { return crt_wcstod(s, NULL); }

/* _itoa family */
static char *utoa_(u64 v, char *out, int base, int neg)
{
    char t[72]; int n = 0;
    if (base < 2 || base > 36) { *out = 0; return out; }
    do { t[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % (u64)base]; v /= (u64)base; } while (v);
    char *o = out;
    if (neg) *o++ = '-';
    while (n) *o++ = t[--n];
    *o = 0;
    return out;
}
static char *WINAPI crt__itoa(int v, char *o, int b) { return utoa_(b == 10 && v < 0 ? (u64)-(s64)v : (u64)(u32)v, o, b, b == 10 && v < 0); }
static char *WINAPI crt__i64toa(long long v, char *o, int b) { return utoa_(b == 10 && v < 0 ? (u64)-v : (u64)v, o, b, b == 10 && v < 0); }
static char *WINAPI crt__ui64toa(u64 v, char *o, int b) { return utoa_(v, o, b, 0); }
static char *WINAPI crt__ultoa(unsigned long v, char *o, int b) { return utoa_(v, o, b, 0); }
static int WINAPI crt__itoa_s(int v, char *o, size_t n, int b) { char t[72]; crt__itoa(v, t, b); if (strlen(t) >= n) { if (n) *o = 0; return ERANGE; } strcpy(o, t); return 0; }
static int WINAPI crt__i64toa_s(long long v, char *o, size_t n, int b) { char t[72]; crt__i64toa(v, t, b); if (strlen(t) >= n) { if (n) *o = 0; return ERANGE; } strcpy(o, t); return 0; }
static int WINAPI crt__ui64toa_s(u64 v, char *o, size_t n, int b) { char t[72]; utoa_(v, t, b, 0); if (strlen(t) >= n) { if (n) *o = 0; return ERANGE; } strcpy(o, t); return 0; }
static wchar *widen(const char *s, wchar *o) { wchar *r = o; while ((*o++ = (u8)*s++)) ; return r; }
static wchar *WINAPI crt__itow(int v, wchar *o, int b) { char t[72]; return widen(crt__itoa(v, t, b), o); }
static wchar *WINAPI crt__i64tow(long long v, wchar *o, int b) { char t[72]; return widen(crt__i64toa(v, t, b), o); }
static wchar *WINAPI crt__ui64tow(u64 v, wchar *o, int b) { char t[72]; return widen(utoa_(v, t, b, 0), o); }
static wchar *WINAPI crt__ultow(unsigned long v, wchar *o, int b) { char t[72]; return widen(utoa_(v, t, b, 0), o); }
static int WINAPI crt__itow_s(int v, wchar *o, size_t n, int b) { char t[72]; crt__itoa(v, t, b); if (strlen(t) >= n) { if (n) *o = 0; return ERANGE; } widen(t, o); return 0; }

/* ==== printf: narrow, wide, *_s, and the ucrt entry points ================================== */
typedef struct { char *b; size_t n, cap; } sbuf;
static void sb_out(void *ctx, char c)
{
    sbuf *s = ctx;
    if (s->n + 1 >= s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        char *nb = proc_realloc(s->b, nc);
        if (!nb) return;
        s->b = nb; s->cap = nc;
    }
    s->b[s->n++] = c;
    s->b[s->n] = 0;
}
/* Format into a growing buffer (caller frees .b). */
static int vformat(sbuf *s, const char *fmt, va_list ap, int exp3)
{
    s->b = NULL; s->n = s->cap = 0;
    fmt_exp_digits = exp3 ? 3 : 2;
    int r = fmt_vformat(sb_out, s, fmt, ap);
    fmt_exp_digits = 2;
    if (!s->b) sb_out(s, 0), s->n = 0;
    return r;
}

/* A wide format becomes UTF-8 for fmt.c: in the legacy (Microsoft) rules
 * %s and %c take wide arguments in wide functions; %S and %C narrow ones. */
static char *wide_fmt(const wchar *f, int legacy)
{
    size_t l = wcslen(f);
    char *o = proc_alloc(l * 4 + 8), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i < l; ) {
        if (f[i] != '%') {
            wchar c = f[i++];
            q += utf16_to_utf8(&c, 1, q, 4);
            continue;
        }
        *q++ = (char)f[i++];
        int haslen = 0;
        while (i < l) {
            wchar c = f[i];
            if (c == 'h' || c == 'l' || c == 'w' || c == 'L' || c == 'I' || c == 'z' || c == 'j' || c == 't' || c == 'q') {
                haslen = 1;
                *q++ = c == 'w' ? 'l' : (char)c;
                i++;
                continue;
            }
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == ' ' || c == '#' || c == '.' || c == '*') { *q++ = (char)c; i++; continue; }
            break;
        }
        if (i >= l) break;
        wchar c = f[i++];
        if (!haslen && (c == 's' || c == 'c') && legacy) *q++ = 'l';
        if (!haslen && (c == 's' || c == 'c') && !legacy) *q++ = 'l';   /* C99: wide functions print wide strings with %s too */
        if (!haslen && (c == 'S' || c == 'C')) { *q++ = 'h'; c = (wchar)(c + 32); }
        *q++ = (char)c;
    }
    *q = 0;
    return o;
}
/* UTF-8 -> UTF-16 into out (n units incl. the 0); returns units without the 0 */
static size_t to_wide(const char *s, size_t len, wchar *out, size_t n)
{
    size_t k = utf8_to_utf16(s, len, out, n ? n - 1 : 0);
    if (n) out[k < n ? k : n - 1] = 0;
    return k;
}
static size_t wide_len(const char *s, size_t len) { return utf8_to_utf16(s, len, NULL, 0); }

/* opt bits (ucrt): 1 = UCRT_NO_TERMINATION?? we follow corecrt_stdio_config.h:
 * _CRT_INTERNAL_PRINTF_LEGACY_VSPRINTF_NULL_TERMINATION 1,
 * _CRT_INTERNAL_PRINTF_STANDARD_SNPRINTF_BEHAVIOR 2, _LEGACY_WIDE_SPECIFIERS 4,
 * _LEGACY_MSVCRT_COMPATIBILITY 8 (3-digit exponents), _LEGACY_THREE_DIGIT_EXPONENTS 16 */
static int WINAPI crt___stdio_common_vfprintf(u64 opt, void *f, const char *fmt, void *loc, va_list ap)
{
    (void)loc;
    sbuf s;
    int r = vformat(&s, fmt, ap, (opt & 0x10) != 0);
    if (r >= 0 && stream_write(f, s.b, s.n) != s.n && s.n) r = -1;
    proc_free(s.b);
    return r;
}
static int WINAPI crt___stdio_common_vsprintf(u64 opt, char *b, size_t n, const char *fmt, void *loc, va_list ap)
{
    (void)loc;
    fmt_exp_digits = (opt & 0x10) ? 3 : 2;
    int r = fmt_vsnprintf(b, b ? n : 0, fmt, ap);
    fmt_exp_digits = 2;
    if (!b) return r;
    if (opt & 2) return r;                                 /* standard snprintf: the full length */
    if ((size_t)(u32)r >= n) { if (n && !(opt & 1)) b[n - 1] = 0; return -1; }
    return r;
}
static int WINAPI crt___stdio_common_vsprintf_s(u64 opt, char *b, size_t n, const char *fmt, void *loc, va_list ap)
{
    (void)loc;
    if (!b || !n || !fmt) { set_errno(EINVAL); return -1; }
    fmt_exp_digits = (opt & 0x10) ? 3 : 2;
    int r = fmt_vsnprintf(b, n, fmt, ap);
    fmt_exp_digits = 2;
    if ((size_t)(u32)r >= n) { b[0] = 0; set_errno(ERANGE); return -1; }
    return r;
}
static int WINAPI crt___stdio_common_vsnprintf_s(u64 opt, char *b, size_t n, size_t count, const char *fmt, void *loc, va_list ap)
{
    (void)loc;
    if (!b || !n || !fmt) { set_errno(EINVAL); return -1; }
    size_t lim = count == (size_t)-1 || count + 1 > n ? n : count + 1;
    fmt_exp_digits = (opt & 0x10) ? 3 : 2;
    int r = fmt_vsnprintf(b, lim, fmt, ap);
    fmt_exp_digits = 2;
    if ((size_t)(u32)r >= lim) {
        if (count == (size_t)-1 || count + 1 > n) { if (count == (size_t)-1) return -1; b[0] = 0; set_errno(ERANGE); return -1; }
        return -1;                                         /* truncated as asked (_TRUNCATE) */
    }
    return r;
}
static int wformat(sbuf *s, u64 opt, const wchar *fmt, va_list ap)
{
    char *f8 = wide_fmt(fmt, (opt & 4) != 0);
    if (!f8) { s->b = NULL; s->n = 0; return -1; }
    int r = vformat(s, f8, ap, (opt & 0x10) != 0);
    proc_free(f8);
    return r < 0 ? r : (int)wide_len(s->b, s->n);
}
static int WINAPI crt___stdio_common_vfwprintf(u64 opt, void *f, const wchar *fmt, void *loc, va_list ap)
{
    (void)loc;
    sbuf s;
    int r = wformat(&s, opt, fmt, ap);
    if (r >= 0) stream_write(f, s.b, s.n);
    proc_free(s.b);
    return r;
}
static int WINAPI crt___stdio_common_vswprintf(u64 opt, wchar *b, size_t n, const wchar *fmt, void *loc, va_list ap)
{
    (void)loc;
    sbuf s;
    int r = wformat(&s, opt, fmt, ap);
    if (r < 0) { proc_free(s.b); return r; }
    if (b && n) to_wide(s.b, s.n, b, n);
    proc_free(s.b);
    if (!b) return r;
    if (opt & 2) return r;
    if ((size_t)(u32)r >= n) return -1;
    return r;
}
/* the _p family: "%2$s %1$d". On x64 every argument takes one 8-byte slot, so the arguments are put in the order of use and the numbers dropped. */
static int WINAPI crt___stdio_common_vswprintf_p(u64 opt, wchar *b, size_t n, const wchar *fmt, void *loc, va_list ap)
{
    if (!fmt) { set_errno(EINVAL); return -1; }
    size_t len = 0;
    int pos = 0;
    for (; fmt[len]; len++) if (fmt[len] == '%') { size_t k = len + 1; while (fmt[k] >= '0' && fmt[k] <= '9') k++; if (fmt[k] == '$' && k > len + 1) pos = 1; }
    if (!pos) return crt___stdio_common_vswprintf(opt | 2, b, n, fmt, loc, ap);
    wchar *f = proc_alloc((len + 1) * 2);
    uptr *slot = proc_alloc(200 * sizeof *slot);
    int ns = 0, r = -1;
    size_t o = 0;
    const uptr *arg = (const uptr *)ap;
    u8 wide[102] = { 0 };                                  /* 32-bit code: arguments that take two places */
    u16 at[102];
    if (sizeof(uptr) == 4) for (size_t i = 0; i + 1 < len; i++) if (fmt[i] == '%') {
        u32 v = 0;
        for (i++; fmt[i] >= '0' && fmt[i] <= '9' && v < 1000; i++) v = v * 10 + (u32)(fmt[i] - '0');
        while (fmt[i] && fmt[i] < 128 && strchr("-+ #0123456789.*'$hlLwIqjzt", (char)fmt[i])) { if (fmt[i] == 'q' || fmt[i] == 'j' || (fmt[i] == 'l' && fmt[i + 1] == 'l') || (fmt[i] == 'I' && fmt[i + 1] == '6')) wide[v <= 100 ? v : 101] = 1; i++; }
        if (fmt[i] && fmt[i] < 128 && strchr("eEfFgGaA", (char)fmt[i])) wide[v <= 100 ? v : 101] = 1;
    }
    at[0] = at[1] = 0;
    for (int i = 2; i < 102; i++) at[i] = (u16)(at[i - 1] + 1 + wide[i - 1]);
#define PUT_ARG(n) do { slot[ns++] = arg[at[n]]; if (wide[n]) slot[ns++] = arg[at[n] + 1]; } while (0)
    if (f && slot) {
        for (size_t i = 0; i < len; ) {
            if (fmt[i] != '%') { f[o++] = fmt[i++]; continue; }
            f[o++] = fmt[i++];
            if (fmt[i] == '%') { f[o++] = fmt[i++]; continue; }
            u32 v = 0;
            size_t k = i;
            while (fmt[k] >= '0' && fmt[k] <= '9' && v < 1000) v = v * 10 + (u32)(fmt[k++] - '0');
            if (fmt[k] != '$' || !v || v > 100 || ns >= 196) goto bad;       /* numbered and plain directives do not mix */
            i = k + 1;
            while (fmt[i] && strchr("-+ #0123456789.*'", (char)fmt[i]) && fmt[i] < 128) {          /* "*3$": a width that is an argument */
                f[o++] = fmt[i];
                if (fmt[i++] == '*') { u32 w = 0; while (fmt[i] >= '0' && fmt[i] <= '9' && w < 1000) w = w * 10 + (u32)(fmt[i++] - '0'); if (fmt[i++] != '$' || !w || w > 100 || ns >= 196) goto bad; PUT_ARG(w); }
            }
            PUT_ARG(v);
        }
        f[o] = 0;
        r = crt___stdio_common_vswprintf(opt | 2, b, n, f, loc, (va_list)slot);
        if (0) { bad: set_errno(EINVAL); r = -1; }
    }
    proc_free(f); proc_free(slot);
    return r;
}
static int WINAPI crt___stdio_common_vswprintf_s(u64 opt, wchar *b, size_t n, const wchar *fmt, void *loc, va_list ap)
{
    if (!b || !n || !fmt) { set_errno(EINVAL); return -1; }
    int r = crt___stdio_common_vswprintf(opt | 2, b, n, fmt, loc, ap);
    if ((size_t)(u32)r >= n) { b[0] = 0; set_errno(ERANGE); return -1; }
    return r;
}
static int WINAPI crt___stdio_common_vsnwprintf_s(u64 opt, wchar *b, size_t n, size_t count, const wchar *fmt, void *loc, va_list ap)
{
    if (!b || !n || !fmt) { set_errno(EINVAL); return -1; }
    size_t lim = count == (size_t)-1 || count + 1 > n ? n : count + 1;
    int r = crt___stdio_common_vswprintf(opt | 2, b, lim, fmt, loc, ap);
    if ((size_t)(u32)r >= lim) return -1;
    return r;
}

/* msvcrt-style names (3-digit exponents, legacy wide specifiers) */
static int WINAPI crt_vswprintf_ms(wchar *b, const wchar *fmt, va_list ap) { return crt___stdio_common_vswprintf(4 | 0x10 | 2, b, (size_t)1 << 28, fmt, NULL, ap); }
static int WINAPI crt__vsnwprintf(wchar *b, size_t n, const wchar *fmt, va_list ap) { return crt___stdio_common_vswprintf(4 | 0x10, b, n, fmt, NULL, ap); }
static int WINAPI crt_vswprintf_c99(wchar *b, size_t n, const wchar *fmt, va_list ap) { int r = crt___stdio_common_vswprintf(4 | 0x10 | 2, b, n, fmt, NULL, ap); return r < 0 || (size_t)(u32)r >= n ? -1 : r; }
static int crt_swprintf(wchar *b, const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vswprintf_ms(b, fmt, ap); va_end(ap); return r; }
static int crt__snwprintf(wchar *b, size_t n, const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt__vsnwprintf(b, n, fmt, ap); va_end(ap); return r; }
static int crt__swprintf_c99(wchar *b, size_t n, const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vswprintf_c99(b, n, fmt, ap); va_end(ap); return r; }
static int WINAPI crt_vfwprintf(void *f, const wchar *fmt, va_list ap) { return crt___stdio_common_vfwprintf(4 | 0x10, f, fmt, NULL, ap); }
static int WINAPI crt_vwprintf(const wchar *fmt, va_list ap) { return crt_vfwprintf(stream(1), fmt, ap); }
static int crt_wprintf(const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vwprintf(fmt, ap); va_end(ap); return r; }
static int crt_fwprintf(void *f, const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vfwprintf(f, fmt, ap); va_end(ap); return r; }
static int WINAPI crt__vscwprintf(const wchar *fmt, va_list ap) { return crt___stdio_common_vswprintf(4 | 0x10 | 2, NULL, 0, fmt, NULL, ap); }
static int crt__scwprintf(const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt__vscwprintf(fmt, ap); va_end(ap); return r; }
static int WINAPI crt_vsprintf_s(char *b, size_t n, const char *fmt, va_list ap) { return crt___stdio_common_vsprintf_s(0x10, b, n, fmt, NULL, ap); }
static int crt_sprintf_s(char *b, size_t n, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vsprintf_s(b, n, fmt, ap); va_end(ap); return r; }
static int WINAPI crt__vsnprintf_s(char *b, size_t n, size_t c, const char *fmt, va_list ap) { return crt___stdio_common_vsnprintf_s(0x10, b, n, c, fmt, NULL, ap); }
static int crt__snprintf_s(char *b, size_t n, size_t c, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt__vsnprintf_s(b, n, c, fmt, ap); va_end(ap); return r; }
static int WINAPI crt_vswprintf_s(wchar *b, size_t n, const wchar *fmt, va_list ap) { return crt___stdio_common_vswprintf_s(4 | 0x10, b, n, fmt, NULL, ap); }
static int crt_swprintf_s(wchar *b, size_t n, const wchar *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vswprintf_s(b, n, fmt, ap); va_end(ap); return r; }
static int WINAPI crt_vfprintf_s(void *f, const char *fmt, va_list ap) { return crt___stdio_common_vfprintf(0x10, f, fmt, NULL, ap); }
static int crt_fprintf_s(void *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vfprintf_s(f, fmt, ap); va_end(ap); return r; }
static int crt_printf_s(const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = crt_vfprintf_s(stream(1), fmt, ap); va_end(ap); return r; }
static int WINAPI crt_vprintf_s(const char *fmt, va_list ap) { return crt_vfprintf_s(stream(1), fmt, ap); }
static int WINAPI crt_fputws(const wchar *s, void *f)
{
    size_t l = wcslen(s);
    char *u = proc_alloc(l * 3 + 1);
    if (!u) return EOF;
    size_t k = utf16_to_utf8(s, l, u, l * 3);
    size_t w = stream_write(f, u, k);
    proc_free(u);
    return w == k ? 0 : EOF;
}
static int WINAPI crt__putws(const wchar *s) { void *o = stream(1); if (crt_fputws(s, o) == EOF) return EOF; stream_write(o, "\n", 1); return 0; }
static unsigned short WINAPI crt_fputwc(unsigned short c, void *f) { wchar w[2] = { c, 0 }; return crt_fputws(w, f) == EOF ? 0xFFFF : c; }
static unsigned short WINAPI crt_putwchar(unsigned short c) { return crt_fputwc(c, stream(1)); }
static int WINAPI crt_perror_(const char *s)
{
    char b[300];
    typedef char *(WINAPI *se)(int);
    se f = (se)crt("strerror");
    fmt_snprintf(b, sizeof b, "%s%s%s\n", s && *s ? s : "", s && *s ? ": " : "", f ? f(TEB_ERRNO(teb())) : "error");
    proc_write(2, b, strlen(b));
    return 0;
}

/* ==== scanf ================================================================================ */
typedef struct {
    int (*get)(void *ctx);
    void (*unget)(void *ctx, int c);
    void *ctx;
    int consumed;
} scan_in;
static int sin_get(scan_in *in) { int c = in->get(in->ctx); if (c != EOF) in->consumed++; return c; }
static void sin_unget(scan_in *in, int c) { if (c != EOF) { in->unget(in->ctx, c); in->consumed--; } }

typedef struct { const u8 *p; } str_src;
static int str_get(void *c) { str_src *s = c; return *s->p ? *s->p++ : EOF; }
static void str_unget(void *c, int ch) { (void)ch; str_src *s = c; s->p--; }

typedef struct { void *f; fgetc_fn get; ungetc_fn unget; int pushed; } file_src;
static int file_get(void *c) { file_src *s = c; if (s->pushed != EOF) { int r = s->pushed; s->pushed = EOF; return r; } return s->get ? s->get(s->f) : EOF; }
static void file_unget(void *c, int ch) { file_src *s = c; if (s->unget) s->unget(ch, s->f); else s->pushed = ch; }

static void store_int(void *p, int size, u64 v)
{
    switch (size) {
    case -2: *(u8 *)p = (u8)v; break;
    case -1: *(u16 *)p = (u16)v; break;
    case 0: case 1: *(u32 *)p = (u32)v; break;
    default: *(u64 *)p = v; break;
    }
}
#define SIZE_PTR ON64(2, 0)

/* wide_args: %s/%c/%[ write wchar_t unless 'h' (wide scanf functions) */
static int vscan(scan_in *in, const char *f, va_list ap, int wide_args)
{
    int assigned = 0, conversions = 0;
    for (; *f; f++) {
        if (is_space((u8)*f)) {
            int c;
            while ((c = sin_get(in)) != EOF && is_space(c)) ;
            sin_unget(in, c);
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') f++;
            int c = sin_get(in);
            if (c == EOF) return conversions || assigned ? assigned : EOF;
            if (c != (u8)*f) { sin_unget(in, c); return assigned; }
            continue;
        }
        f++;
        int suppress = 0, width = 0, size = 0, wide = wide_args, explicit_w = 0;
        if (*f == '*') { suppress = 1; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        for (;; f++) {
            if (*f == 'h') { size = size == -1 ? -2 : -1; wide = 0; explicit_w = 1; }
            else if (*f == 'l') { size = size == 1 ? 2 : 1; wide = 1; explicit_w = 1; }
            else if (*f == 'w') { wide = 1; explicit_w = 1; }
            else if (*f == 'L' || *f == 'q' || *f == 'j') size = 2;
            else if (*f == 'z' || *f == 't') size = SIZE_PTR;
            else if (*f == 'I') { if (f[1] == '6' && f[2] == '4') { size = 2; f += 2; } else if (f[1] == '3' && f[2] == '2') { size = 0; f += 2; } else size = SIZE_PTR; }
            else break;
        }
        char conv = *f;
        if (!conv) break;
        if (conv == 'n') { if (!suppress) store_int(va_arg(ap, void *), size, (u64)in->consumed); continue; }
        if (conv != 'c' && conv != 'C' && conv != '[') {
            int c;
            while ((c = sin_get(in)) != EOF && is_space(c)) ;
            if (c == EOF) return conversions || assigned ? assigned : EOF;
            sin_unget(in, c);
        }
        if (conv == 'C' || conv == 'S') { if (!explicit_w) wide = !wide_args; conv = (char)(conv + 32); }   /* the other width */
        if (conv == 'c' || conv == 's' || conv == '[') {
            u8 set[32];
            int negate = 0;
            if (conv == '[') {
                memset(set, 0, sizeof set);
                f++;
                if (*f == '^') { negate = 1; f++; }
                if (*f == ']') { set[']' / 8] |= 1 << (']' % 8); f++; }
                for (; *f && *f != ']'; f++) {
                    if (f[1] == '-' && f[2] && f[2] != ']' && (u8)f[2] >= (u8)f[0]) {
                        for (int k = (u8)f[0]; k <= (u8)f[2]; k++) set[k / 8] |= (u8)(1 << (k % 8));
                        f += 2;
                    } else set[(u8)*f / 8] |= (u8)(1 << ((u8)*f % 8));
                }
                if (!*f) return assigned;
            }
            if (!width) width = conv == 'c' ? 1 : 0x7FFFFFFF;
            void *dst = suppress ? NULL : va_arg(ap, void *);
            int n = 0, c = EOF;
            while (n < width) {
                c = sin_get(in);
                if (c == EOF) break;
                if (conv == 's' && is_space(c)) { sin_unget(in, c); break; }
                if (conv == '[' && !(((set[c / 8] >> (c % 8)) & 1) ^ negate)) { sin_unget(in, c); break; }
                if (dst) { if (wide) ((wchar *)dst)[n] = (wchar)c; else ((char *)dst)[n] = (char)c; }
                n++;
            }
            if (!n || (conv == 'c' && n < width)) return conversions || assigned ? assigned : (c == EOF ? EOF : assigned);
            if (dst && conv != 'c') { if (wide) ((wchar *)dst)[n] = 0; else ((char *)dst)[n] = 0; }
            conversions++;
            if (dst) assigned++;
            continue;
        }
        char buf[512];
        int n = 0, lim = width && width < 511 ? width : 511, c;
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X' || conv == 'p') {
            int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : conv == 'i' ? 0 : 10;
            c = sin_get(in);
            if ((c == '-' || c == '+') && n < lim) { buf[n++] = (char)c; c = sin_get(in); }
            if (c == '0' && n < lim && (base == 0 || base == 16)) {
                buf[n++] = '0';
                c = sin_get(in);
                if ((c | 32) == 'x' && n < lim) { buf[n++] = (char)c; c = sin_get(in); base = 16; }
                else if (base == 0) base = 8;
            }
            if (base == 0) base = 10;
            while (c != EOF && n < lim && digit_val(c) < base) { buf[n++] = (char)c; c = sin_get(in); }
            sin_unget(in, c);
            buf[n] = 0;
            int ok = 0;
            for (int i = 0; i < n; i++) if (digit_val((u8)buf[i]) < base && !(buf[i] == 'x' || buf[i] == 'X') ) ok = 1;
            if (!ok) return conversions || assigned ? assigned : (c == EOF ? EOF : assigned);
            int neg, ovf;
            u64 v = parse_u64(buf, NULL, base, &neg, &ovf);
            if (neg) v = (u64)-(s64)v;
            if (!suppress) { store_int(va_arg(ap, void *), conv == 'p' ? SIZE_PTR : size, v); assigned++; }
            conversions++;
            continue;
        }
        if (conv == 'e' || conv == 'f' || conv == 'g' || conv == 'a' || conv == 'E' || conv == 'F' || conv == 'G' || conv == 'A') {
            c = sin_get(in);
            if ((c == '-' || c == '+') && n < lim) { buf[n++] = (char)c; c = sin_get(in); }
            if ((c | 32) == 'i' || (c | 32) == 'n') {          /* inf / nan */
                const char *w = (c | 32) == 'i' ? "infinity" : "nan";
                int k = 0;
                while (w[k] && n < lim && c != EOF && (c | 32) == w[k]) { buf[n++] = (char)c; c = sin_get(in); k++; }
                if (k == 8 || k == 3) ; else if ((c | 32) == 'i' && k != 3) { }
            } else {
                int hex = 0, digits = 0, dot = 0;
                if (c == '0' && n < lim) {
                    buf[n++] = '0'; digits = 1; c = sin_get(in);
                    if ((c | 32) == 'x' && n < lim) { buf[n++] = (char)c; c = sin_get(in); hex = 1; }
                }
                for (;;) {
                    if (c != EOF && n < lim && (hex ? digit_val(c) < 16 : (c >= '0' && c <= '9'))) { buf[n++] = (char)c; digits = 1; c = sin_get(in); }
                    else if (c == '.' && !dot && n < lim) { dot = 1; buf[n++] = '.'; c = sin_get(in); }
                    else break;
                }
                if (digits && n < lim && (c | 32) == (hex ? 'p' : 'e')) {
                    buf[n++] = (char)c; c = sin_get(in);
                    if ((c == '-' || c == '+') && n < lim) { buf[n++] = (char)c; c = sin_get(in); }
                    while (c >= '0' && c <= '9' && n < lim) { buf[n++] = (char)c; c = sin_get(in); }
                }
            }
            sin_unget(in, c);
            buf[n] = 0;
            char *e;
            double v = str_to_d(buf, &e);
            if (e == buf) return conversions || assigned ? assigned : (c == EOF ? EOF : assigned);
            if (!suppress) {
                void *p = va_arg(ap, void *);
                if (size >= 1) *(double *)p = v; else *(float *)p = (float)v;
                assigned++;
            }
            conversions++;
            continue;
        }
        return assigned;                                   /* unknown conversion */
    }
    return assigned;
}

static int scan_string(const char *s, const char *fmt, va_list ap, int wide)
{
    str_src ss = { (const u8 *)s };
    scan_in in = { str_get, str_unget, &ss, 0 };
    return vscan(&in, fmt, ap, wide);
}
static int scan_stream(void *f, const char *fmt, va_list ap, int wide)
{
    file_src fs = { f, (fgetc_fn)crt("fgetc"), (ungetc_fn)crt("ungetc"), EOF };
    scan_in in = { file_get, file_unget, &fs, 0 };
    proc_flush_stdout();
    return vscan(&in, fmt, ap, wide);
}
static char *u8_of(const wchar *w)
{
    size_t l = wcslen(w);
    char *u = proc_alloc(l * 3 + 1);
    if (u) u[utf16_to_utf8(w, l, u, l * 3)] = 0;
    return u;
}
static int WINAPI crt___stdio_common_vsscanf(u64 opt, const char *s, size_t n, const char *fmt, void *loc, va_list ap)
{
    (void)opt; (void)loc;
    if (n != (size_t)-1 && n < 0x100000) {
        char *c = proc_alloc(n + 1);
        if (!c) return EOF;
        memcpy(c, s, n); c[n] = 0;
        size_t k = strlen(c); (void)k;
        int r = scan_string(c, fmt, ap, 0);
        proc_free(c);
        return r;
    }
    return scan_string(s, fmt, ap, 0);
}
static int WINAPI crt___stdio_common_vswscanf(u64 opt, const wchar *s, size_t n, const wchar *fmt, void *loc, va_list ap)
{
    (void)opt; (void)loc; (void)n;
    char *a = u8_of(s), *f = u8_of(fmt);
    int r = a && f ? scan_string(a, f, ap, 1) : EOF;
    proc_free(a); proc_free(f);
    return r;
}
static int WINAPI crt___stdio_common_vfscanf(u64 opt, void *f, const char *fmt, void *loc, va_list ap)
{
    (void)opt; (void)loc;
    return scan_stream(f, fmt, ap, 0);
}
static int WINAPI crt___stdio_common_vfwscanf(u64 opt, void *f, const wchar *fmt, void *loc, va_list ap)
{
    (void)opt; (void)loc;
    char *u = u8_of(fmt);
    int r = u ? scan_stream(f, u, ap, 1) : EOF;
    proc_free(u);
    return r;
}
static int WINAPI crt_vsscanf(const char *s, const char *fmt, va_list ap) { return scan_string(s, fmt, ap, 0); }
static int crt_sscanf(const char *s, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = scan_string(s, fmt, ap, 0); va_end(ap); return r; }
static int crt_scanf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = scan_stream(stream(0), fmt, ap, 0); va_end(ap); return r; }
static int WINAPI crt_vscanf(const char *fmt, va_list ap) { return scan_stream(stream(0), fmt, ap, 0); }
static int crt_fscanf(void *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = scan_stream(f, fmt, ap, 0); va_end(ap); return r; }
static int WINAPI crt_vfscanf(void *f, const char *fmt, va_list ap) { return scan_stream(f, fmt, ap, 0); }
static int crt_swscanf(const wchar *s, const wchar *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    char *a = u8_of(s), *f = u8_of(fmt);
    int r = a && f ? scan_string(a, f, ap, 1) : EOF;
    proc_free(a); proc_free(f);
    va_end(ap);
    return r;
}

/* ==== strings ================================================================================= */
wchar nls_upper(wchar c), nls_lower(wchar c);                       /* win32/nls/user/chars.c */
void nls_ctype(wchar c, u16 t[3]);
static wchar wlow(wchar c) { return nls_lower(c); }
static wchar wup(wchar c) { return nls_upper(c); }
static wchar *WINAPI crt_wcsncpy(wchar *d, const wchar *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
static wchar *WINAPI crt_wcsncat(wchar *d, const wchar *s, size_t n) { wchar *e = d + wcslen(d); while (n-- && *s) *e++ = *s++; *e = 0; return d; }
static int WINAPI crt__wcsicmp(const wchar *a, const wchar *b)
{
    for (;; a++, b++) { wchar x = wlow(*a), y = wlow(*b); if (x != y) return (int)x - (int)y; if (!x) return 0; }
}
static int WINAPI crt__wcsnicmp(const wchar *a, const wchar *b, size_t n)
{
    for (; n; n--, a++, b++) { wchar x = wlow(*a), y = wlow(*b); if (x != y) return (int)x - (int)y; if (!x) return 0; }
    return 0;
}
static wchar *WINAPI crt_wcsrchr(const wchar *s, wchar c) { const wchar *r = NULL; for (;; s++) { if (*s == c) r = s; if (!*s) return (wchar *)r; } }
static wchar *WINAPI crt_wcsstr(const wchar *h, const wchar *n)
{
    size_t l = wcslen(n);
    if (!l) return (wchar *)h;
    for (; *h; h++) if (*h == *n && !memcmp(h, n, l * 2)) return (wchar *)h;
    return NULL;
}
static size_t WINAPI crt_wcsspn(const wchar *s, const wchar *a) { size_t n = 0; for (; s[n]; n++) { const wchar *p = a; while (*p && *p != s[n]) p++; if (!*p) break; } return n; }
static size_t WINAPI crt_wcscspn(const wchar *s, const wchar *a) { size_t n = 0; for (; s[n]; n++) { const wchar *p = a; while (*p && *p != s[n]) p++; if (*p) break; } return n; }
static wchar *WINAPI crt_wcspbrk(const wchar *s, const wchar *a) { s += crt_wcscspn(s, a); return *s ? (wchar *)s : NULL; }
static size_t WINAPI crt_wcsnlen(const wchar *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
static wchar *WINAPI crt__wcsdup(const wchar *s) { size_t n = (wcslen(s) + 1) * 2; wchar *d = proc_alloc(n); if (d) memcpy(d, s, n); else set_errno(ENOMEM); return d; }
static wchar *WINAPI crt__wcslwr(wchar *s) { for (wchar *p = s; *p; p++) *p = wlow(*p); return s; }
static wchar *WINAPI crt__wcsupr(wchar *s) { for (wchar *p = s; *p; p++) *p = wup(*p); return s; }
static char *WINAPI crt__strlwr(char *s) { for (char *p = s; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32; return s; }
static char *WINAPI crt__strupr(char *s) { for (char *p = s; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32; return s; }
static char *WINAPI crt__strrev(char *s) { size_t n = strlen(s); for (size_t i = 0; i < n / 2; i++) { char t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t; } return s; }
static wchar *WINAPI crt__wcsrev(wchar *s) { size_t n = wcslen(s); for (size_t i = 0; i < n / 2; i++) { wchar t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t; } return s; }
static wchar *WINAPI crt_wcstok(wchar *s, const wchar *d, wchar **save)
{
    if (!s) s = *save;
    if (!s) return NULL;
    s += crt_wcsspn(s, d);
    if (!*s) { *save = NULL; return NULL; }
    wchar *e = s + crt_wcscspn(s, d);
    if (*e) { *e = 0; *save = e + 1; } else *save = NULL;
    return s;
}
wchar *WINAPI crt_wcstok_ms(wchar *s, const wchar *d);
wchar *WINAPI crt_wcstok_ms(wchar *s, const wchar *d) { static wchar *save; return crt_wcstok(s, d, &save); }
static char *WINAPI crt_strtok_s(char *s, const char *d, char **save)
{
    if (!s) s = *save;
    if (!s) return NULL;
    while (*s && strchr(d, *s)) s++;
    if (!*s) { *save = s; return NULL; }
    char *e = s;
    while (*e && !strchr(d, *e)) e++;
    if (*e) *e++ = 0;
    *save = e;
    return s;
}
static wchar *WINAPI crt_wmemcpy(wchar *d, const wchar *s, size_t n) { memcpy(d, s, n * 2); return d; }
static wchar *WINAPI crt_wmemmove(wchar *d, const wchar *s, size_t n) { memmove(d, s, n * 2); return d; }
static wchar *WINAPI crt_wmemset(wchar *d, wchar c, size_t n) { for (size_t i = 0; i < n; i++) d[i] = c; return d; }
static int WINAPI crt_wmemcmp(const wchar *a, const wchar *b, size_t n) { for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; return 0; }
static wchar *WINAPI crt_wmemchr(const wchar *s, wchar c, size_t n) { for (size_t i = 0; i < n; i++) if (s[i] == c) return (wchar *)s + i; return NULL; }
static int WINAPI crt_wcscoll(const wchar *a, const wchar *b) { while (*a && *a == *b) { a++; b++; } return (int)*a - (int)*b; }
static int WINAPI crt_strcoll(const char *a, const char *b) { return strcmp(a, b); }
static size_t WINAPI crt_strxfrm(char *d, const char *s, size_t n) { size_t l = strlen(s); if (l < n) memcpy(d, s, l + 1); return l; }
static size_t WINAPI crt_wcsxfrm(wchar *d, const wchar *s, size_t n) { size_t l = wcslen(s); if (l < n) memcpy(d, s, (l + 1) * 2); return l; }
static int WINAPI crt__stricoll(const char *a, const char *b) { return stricmp_(a, b); }
static int WINAPI crt_towlower(int c) { return wlow((wchar)c); }
static int WINAPI crt_towupper(int c) { return wup((wchar)c); }
static int wtype(int c) { u16 t[3]; if (c < 0 || c > 0xFFFF) return 0; nls_ctype((wchar)c, t); return t[0]; }
static int WINAPI crt_iswalpha(int c) { return c < 128 ? (c | 32) >= 'a' && (c | 32) <= 'z' : (wtype(c) & 0x100) != 0; }
static int WINAPI crt_iswdigit(int c) { return c < 128 ? c >= '0' && c <= '9' : (wtype(c) & 4) != 0; }
static int WINAPI crt_iswalnum(int c) { return crt_iswalpha(c) || crt_iswdigit(c); }
static int WINAPI crt_iswspace(int c) { return c < 128 ? is_space(c) : (wtype(c) & 8) != 0; }
static int WINAPI crt_iswupper(int c) { return c < 128 ? c >= 'A' && c <= 'Z' : (wtype(c) & 1) != 0; }
static int WINAPI crt_iswlower(int c) { return c < 128 ? c >= 'a' && c <= 'z' : (wtype(c) & 2) != 0; }
static int WINAPI crt_iswxdigit(int c) { return digit_val(c) < 16 && c < 128; }
static int WINAPI crt_iswpunct(int c) { return c < 128 ? c > 32 && c < 127 && !crt_iswalnum(c) : (wtype(c) & 0x10) != 0; }
static int WINAPI crt_iswcntrl(int c) { return c < 128 ? (c >= 0 && c < 32) || c == 127 : (wtype(c) & 0x20) != 0; }
static int WINAPI crt_iswprint(int c) { return c < 128 ? c >= 32 && c != 127 : wtype(c) && !crt_iswcntrl(c); }
static int WINAPI crt_iswgraph(int c) { return crt_iswprint(c) && !crt_iswspace(c); }
static int WINAPI crt_iswblank(int c) { return c == ' ' || c == '\t'; }
static int WINAPI crt_isblank(int c) { return c == ' ' || c == '\t'; }
static int WINAPI crt_iswctype(int c, unsigned short m)
{
    int r = 0;
    if ((m & 0x1) && crt_iswupper(c)) r |= 0x1;
    if ((m & 0x2) && crt_iswlower(c)) r |= 0x2;
    if ((m & 0x4) && crt_iswdigit(c)) r |= 0x4;
    if ((m & 0x8) && crt_iswspace(c)) r |= 0x8;
    if ((m & 0x10) && crt_iswpunct(c)) r |= 0x10;
    if ((m & 0x20) && crt_iswcntrl(c)) r |= 0x20;
    if ((m & 0x40) && crt_iswblank(c)) r |= 0x40;
    if ((m & 0x80) && crt_iswxdigit(c)) r |= 0x80;
    if ((m & 0x100) && crt_iswalpha(c)) r |= 0x100;
    return r;
}

/* secure string functions: they report errors instead of overflowing */
static int WINAPI crt_strcpy_s(char *d, size_t n, const char *s)
{
    if (!d || !n) return EINVAL;
    if (!s) { d[0] = 0; return EINVAL; }
    size_t l = strlen(s);
    if (l >= n) { d[0] = 0; return ERANGE; }
    memcpy(d, s, l + 1);
    return 0;
}
static int WINAPI crt_strcat_s(char *d, size_t n, const char *s)
{
    if (!d || !n) return EINVAL;
    size_t dl = strlen(d);
    if (dl >= n || !s) { d[0] = 0; return EINVAL; }
    return crt_strcpy_s(d + dl, n - dl, s) ? (d[0] = 0, ERANGE) : 0;
}
static int WINAPI crt_strncpy_s(char *d, size_t n, const char *s, size_t c)
{
    if (!d || !n) return EINVAL;
    if (!s) { d[0] = 0; return c ? EINVAL : 0; }
    size_t l = 0;
    while (l < c && s[l]) l++;
    if (l >= n) {
        if (c == (size_t)-1) { memcpy(d, s, n - 1); d[n - 1] = 0; return STRUNCATE; }
        d[0] = 0; return ERANGE;
    }
    memcpy(d, s, l); d[l] = 0;
    return 0;
}
static int WINAPI crt_strncat_s(char *d, size_t n, const char *s, size_t c)
{
    if (!d || !n) return EINVAL;
    size_t dl = strlen(d);
    if (dl >= n) { d[0] = 0; return EINVAL; }
    int r = crt_strncpy_s(d + dl, n - dl, s, c);
    if (r && r != STRUNCATE) d[0] = 0;
    return r;
}
static int WINAPI crt_wcscpy_s(wchar *d, size_t n, const wchar *s)
{
    if (!d || !n) return EINVAL;
    if (!s) { d[0] = 0; return EINVAL; }
    size_t l = wcslen(s);
    if (l >= n) { d[0] = 0; return ERANGE; }
    memcpy(d, s, (l + 1) * 2);
    return 0;
}
static int WINAPI crt_wcscat_s(wchar *d, size_t n, const wchar *s)
{
    if (!d || !n) return EINVAL;
    size_t dl = wcslen(d);
    if (dl >= n || !s) { d[0] = 0; return EINVAL; }
    return crt_wcscpy_s(d + dl, n - dl, s) ? (d[0] = 0, ERANGE) : 0;
}
static int WINAPI crt_wcsncpy_s(wchar *d, size_t n, const wchar *s, size_t c)
{
    if (!d || !n) return EINVAL;
    if (!s) { d[0] = 0; return c ? EINVAL : 0; }
    size_t l = 0;
    while (l < c && s[l]) l++;
    if (l >= n) {
        if (c == (size_t)-1) { memcpy(d, s, (n - 1) * 2); d[n - 1] = 0; return STRUNCATE; }
        d[0] = 0; return ERANGE;
    }
    memcpy(d, s, l * 2); d[l] = 0;
    return 0;
}
static int WINAPI crt_wcsncat_s(wchar *d, size_t n, const wchar *s, size_t c)
{
    if (!d || !n) return EINVAL;
    size_t dl = wcslen(d);
    if (dl >= n) { d[0] = 0; return EINVAL; }
    return crt_wcsncpy_s(d + dl, n - dl, s, c);
}
static int WINAPI crt_memcpy_s(void *d, size_t n, const void *s, size_t c)
{
    if (!c) return 0;
    if (!d) return EINVAL;
    if (!s || n < c) { memset(d, 0, n); return !s ? EINVAL : ERANGE; }
    memcpy(d, s, c);
    return 0;
}
static int WINAPI crt_memmove_s(void *d, size_t n, const void *s, size_t c)
{
    if (!c) return 0;
    if (!d || !s) return EINVAL;
    if (n < c) return ERANGE;
    memmove(d, s, c);
    return 0;
}
static size_t WINAPI crt_strnlen_s(const char *s, size_t n) { if (!s) return 0; size_t i = 0; while (i < n && s[i]) i++; return i; }
static int WINAPI crt_strerror_s(char *b, size_t n, int e)
{
    typedef char *(WINAPI *se)(int);
    se f = (se)crt("strerror");
    return crt_strncpy_s(b, n, f ? f(e) : "Unknown error", (size_t)-1) == ERANGE ? ERANGE : 0;
}
static wchar *WINAPI crt__wcserror(int e)
{
    static wchar w[96];
    typedef char *(WINAPI *se)(int);
    se f = (se)crt("strerror");
    const char *s = f ? f(e) : "Unknown error";
    size_t i = 0;
    for (; s[i] && i < 95; i++) w[i] = (u8)s[i];
    w[i] = 0;
    return w;
}

/* multibyte <-> wide ("C" locale: bytes are Latin-1) */
static size_t WINAPI crt_mbstowcs(wchar *d, const char *s, size_t n)
{
    size_t l = strlen(s);
    if (!d) return l;
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = (u8)s[i];
    if (i < n) d[i] = 0;
    return i;
}
static size_t WINAPI crt_wcstombs(char *d, const wchar *s, size_t n)
{
    size_t l = wcslen(s);
    for (size_t i = 0; i < l; i++) if (s[i] > 255) { set_errno(42); return (size_t)-1; }   /* EILSEQ */
    if (!d) return l;
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = (char)s[i];
    if (i < n) d[i] = 0;
    return i;
}
static int WINAPI crt_mbstowcs_s(size_t *ret, wchar *d, size_t dn, const char *s, size_t n)
{
    size_t l = strlen(s);
    if (n != (size_t)-1 && n < l) l = n;
    if (d && dn <= l) { if (dn) d[0] = 0; return ERANGE; }
    if (d) { for (size_t i = 0; i < l; i++) d[i] = (u8)s[i]; d[l] = 0; }
    if (ret) *ret = l + 1;
    return 0;
}
static int WINAPI crt_wcstombs_s(size_t *ret, char *d, size_t dn, const wchar *s, size_t n)
{
    size_t l = wcslen(s);
    if (n != (size_t)-1 && n < l) l = n;
    if (d && dn <= l) { if (dn) d[0] = 0; return ERANGE; }
    if (d) { for (size_t i = 0; i < l; i++) d[i] = s[i] < 256 ? (char)s[i] : '?'; d[l] = 0; }
    if (ret) *ret = l + 1;
    return 0;
}
static int WINAPI crt_mbtowc(wchar *d, const char *s, size_t n) { if (!s) return 0; if (!n) return -1; if (d) *d = (u8)*s; return *s != 0; }
static int WINAPI crt_wctomb(char *d, wchar c) { if (!d) return 0; if (c > 255) { set_errno(42); return -1; } *d = (char)c; return 1; }
static int WINAPI crt_mblen(const char *s, size_t n) { if (!s) return 0; return n && *s ? 1 : 0; }
static size_t WINAPI crt_mbrtowc(wchar *d, const char *s, size_t n, void *st) { (void)st; if (!s) return 0; if (!n) return (size_t)-2; if (d) *d = (u8)*s; return *s ? 1 : 0; }
static size_t WINAPI crt_wcrtomb(char *d, wchar c, void *st) { (void)st; if (!d) return 1; if (c > 255) { set_errno(42); return (size_t)-1; } *d = (char)c; return 1; }
static size_t WINAPI crt_mbrlen(const char *s, size_t n, void *st) { (void)st; return crt_mbrtowc(NULL, s, n, NULL); }
static int WINAPI crt_mbsinit(const void *st) { (void)st; return 1; }
static unsigned short WINAPI crt_btowc(int c) { return c == EOF ? 0xFFFF : (u8)c; }
static int WINAPI crt_wctob(unsigned short c) { return c < 256 ? c : EOF; }
static size_t WINAPI crt_mbsrtowcs(wchar *d, const char **s, size_t n, void *st)
{
    (void)st;
    size_t r = crt_mbstowcs(d, *s, n);
    if (d && r < n) *s = NULL; else if (d) *s += r;
    return r;
}
static size_t WINAPI crt_wcsrtombs(char *d, const wchar **s, size_t n, void *st)
{
    (void)st;
    size_t r = crt_wcstombs(d, *s, n);
    if (d && r != (size_t)-1) { if (r < n) *s = NULL; else *s += r; }
    return r;
}

/* ==== environment ================================================================================= */
const char *env_get(const char *name);
static struct { char name[64]; wchar *value; } wenv_cache[32];
static ulock_t env_cache_lock;
static wchar *WINAPI crt__wgetenv(const wchar *name)
{
    char n[64];
    size_t k = utf16_to_utf8(name, wcslen(name), n, sizeof n - 1); n[k] = 0;
    const char *v = env_get(n);
    if (!v) return NULL;
    size_t l = strlen(v);
    wchar *w = proc_alloc((l + 1) * 2);
    if (!w) return NULL;
    w[utf8_to_utf16(v, l, w, l + 1)] = 0;
    ulock(&env_cache_lock);                                /* keep it alive (and free an older copy) */
    int slot = 0;
    for (int i = 0; i < 32; i++) if (!stricmp_(wenv_cache[i].name, n) || !wenv_cache[i].name[0]) { slot = i; break; }
    if (wenv_cache[slot].value && !stricmp_(wenv_cache[slot].name, n) && !wcslen(wenv_cache[slot].value) == !l &&
        !memcmp(wenv_cache[slot].value, w, (l + 1) * 2)) { proc_free(w); w = wenv_cache[slot].value; }
    else { strcpy(wenv_cache[slot].name, n); wenv_cache[slot].value = w; }
    uunlock(&env_cache_lock);
    return w;
}
static int WINAPI crt_getenv_s(size_t *ret, char *b, size_t n, const char *name)
{
    const char *v = env_get(name);
    if (!v) { if (ret) *ret = 0; if (b && n) b[0] = 0; return 0; }
    size_t l = strlen(v) + 1;
    if (ret) *ret = l;
    if (!b) return 0;
    if (n < l) { if (n) b[0] = 0; return ERANGE; }
    memcpy(b, v, l);
    return 0;
}
static int WINAPI crt__wgetenv_s(size_t *ret, wchar *b, size_t n, const wchar *name)
{
    const wchar *v = crt__wgetenv(name);
    size_t l = v ? wcslen(v) + 1 : 0;
    if (ret) *ret = l;
    if (b && n) b[0] = 0;
    if (!b || !v) return 0;
    if (n < l) return ERANGE;
    memcpy(b, v, l * 2);
    return 0;
}
static int WINAPI crt__dupenv_s(char **out, size_t *len, const char *name)
{
    const char *v = env_get(name);
    *out = NULL;
    if (len) *len = 0;
    if (!v) return 0;
    size_t l = strlen(v) + 1;
    *out = proc_alloc(l);
    if (!*out) return ENOMEM;
    memcpy(*out, v, l);
    if (len) *len = l;
    return 0;
}
static int WINAPI crt__wdupenv_s(wchar **out, size_t *len, const wchar *name)
{
    wchar *v = crt__wgetenv(name);
    *out = NULL;
    if (len) *len = 0;
    if (!v) return 0;
    *out = crt__wcsdup(v);
    if (len) *len = wcslen(v) + 1;
    return *out ? 0 : ENOMEM;
}
typedef int (STDCALL *setenv_fn)(const char *, const char *);
static int WINAPI crt__putenv_s(const char *n, const char *v)
{
    setenv_fn f = (setenv_fn)k32("SetEnvironmentVariableA");
    return f && f(n, *v ? v : NULL) ? 0 : EINVAL;
}
static int WINAPI crt__putenv(const char *s)
{
    const char *eq = strchr(s, '=');
    if (!eq || eq == s || eq - s > 255) return -1;
    char n[256];
    memcpy(n, s, (size_t)(eq - s)); n[eq - s] = 0;
    return crt__putenv_s(n, eq + 1) ? -1 : 0;
}
static int WINAPI crt__wputenv(const wchar *s) { char *u = u8_of(s); int r = u ? crt__putenv(u) : -1; proc_free(u); return r; }

/* ==== heap extras ================================================================================ */
static void *WINAPI crt__recalloc(void *p, size_t n, size_t sz)
{
    if (sz && n > (size_t)-1 / sz) { set_errno(ENOMEM); return NULL; }
    size_t old = p ? proc_size(p) : 0, nb = n * sz;
    void *q = proc_realloc(p, nb ? nb : 1);
    if (q && nb > old) memset((u8 *)q + old, 0, nb - old);
    return q;
}
static void *WINAPI crt__expand(void *p, size_t n) { return n <= proc_size(p) ? p : NULL; }
static void *WINAPI crt__aligned_offset_malloc(size_t n, size_t al, size_t off)
{
    if (al < 16) al = 16;
    u8 *raw = proc_alloc(n + al + 8 + off);
    if (!raw) return NULL;
    u8 *p = (u8 *)((((uintptr_t)raw + 8 + off + al - 1) & ~(uintptr_t)(al - 1)) - off);
    ((void **)p)[-1] = raw;
    return p;
}
static void *WINAPI crt__aligned_malloc2(size_t n, size_t al) { return crt__aligned_offset_malloc(n, al, 0); }
static void WINAPI crt__aligned_free2(void *p) { if (p) proc_free(((void **)p)[-1]); }
static void *WINAPI crt__aligned_realloc(void *p, size_t n, size_t al)
{
    if (!p) return crt__aligned_malloc2(n, al);
    if (!n) { crt__aligned_free2(p); return NULL; }
    void *q = crt__aligned_malloc2(n, al);
    if (!q) return NULL;
    u8 *raw = ((u8 **)p)[-1];
    size_t old = proc_size(raw) - (size_t)((u8 *)p - raw);
    memcpy(q, p, old < n ? old : n);
    crt__aligned_free2(p);
    return q;
}
static size_t WINAPI crt__aligned_msize(void *p, size_t al, size_t off) { (void)al; (void)off; u8 *raw = ((u8 **)p)[-1]; return proc_size(raw) - (size_t)((u8 *)p - raw); }

/* ==== sorting and arithmetic ===================================================================== */
typedef int (WINAPI *cmp_fn)(const void *, const void *);
typedef int (WINAPI *cmp_s_fn)(void *, const void *, const void *);
static void swap_bytes(u8 *a, u8 *b, size_t n)
{
    if (a == b) return;
    while (n >= 8) { u64 t; memcpy(&t, a, 8); memcpy(a, b, 8); memcpy(b, &t, 8); a += 8; b += 8; n -= 8; }
    while (n--) { u8 t = *a; *a++ = *b; *b++ = t; }
}
/* introsort-ish: quicksort (median of three), insertion sort for small parts, heap sort if too deep */
typedef struct { cmp_fn c; cmp_s_fn cs; void *ctx; } cmpctx;
static int do_cmp(cmpctx *k, const void *a, const void *b) { return k->c ? k->c(a, b) : k->cs(k->ctx, a, b); }
static void sift(u8 *b, size_t root, size_t n, size_t sz, cmpctx *k)
{
    for (;;) {
        size_t c = root * 2 + 1;
        if (c >= n) return;
        if (c + 1 < n && do_cmp(k, b + c * sz, b + (c + 1) * sz) < 0) c++;
        if (do_cmp(k, b + root * sz, b + c * sz) >= 0) return;
        swap_bytes(b + root * sz, b + c * sz, sz);
        root = c;
    }
}
static void sort_part(u8 *b, size_t n, size_t sz, cmpctx *k, int depth)
{
    while (n > 12) {
        if (depth-- <= 0) {                                /* heap sort */
            for (size_t i = n / 2; i-- > 0; ) sift(b, i, n, sz, k);
            for (size_t i = n - 1; i > 0; i--) { swap_bytes(b, b + i * sz, sz); sift(b, 0, i, sz, k); }
            return;
        }
        u8 *lo = b, *mid = b + (n / 2) * sz, *hi = b + (n - 1) * sz;
        if (do_cmp(k, mid, lo) < 0) swap_bytes(mid, lo, sz);
        if (do_cmp(k, hi, mid) < 0) { swap_bytes(hi, mid, sz); if (do_cmp(k, mid, lo) < 0) swap_bytes(mid, lo, sz); }
        swap_bytes(mid, b + (n - 2) * sz, sz);            /* pivot at n-2 */
        u8 *piv = b + (n - 2) * sz;
        size_t i = 0, j = n - 2;
        for (;;) {
            while (do_cmp(k, b + (++i) * sz, piv) < 0) ;
            while (j > 0 && do_cmp(k, piv, b + (--j) * sz) < 0) ;
            if (i >= j) break;
            swap_bytes(b + i * sz, b + j * sz, sz);
        }
        swap_bytes(b + i * sz, piv, sz);
        size_t left = i, right = n - i - 1;
        if (left < right) { sort_part(b, left, sz, k, depth); b += (i + 1) * sz; n = right; }
        else { sort_part(b + (i + 1) * sz, right, sz, k, depth); n = left; }
    }
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && do_cmp(k, b + (j - 1) * sz, b + j * sz) > 0; j--) swap_bytes(b + (j - 1) * sz, b + j * sz, sz);
}
static void WINAPI crt_qsort(void *base, size_t n, size_t sz, cmp_fn c)
{
    cmpctx k = { c, NULL, NULL };
    if (n > 1 && sz) sort_part(base, n, sz, &k, 64);
}
static void WINAPI crt_qsort_s(void *base, size_t n, size_t sz, cmp_s_fn c, void *ctx)
{
    cmpctx k = { NULL, c, ctx };
    if (n > 1 && sz) sort_part(base, n, sz, &k, 64);
}
static void *WINAPI crt__lfind(const void *key, const void *base, unsigned *n, unsigned sz, cmp_fn c)
{
    for (unsigned i = 0; i < *n; i++) if (!c(key, (const u8 *)base + i * sz)) return (u8 *)base + i * sz;
    return NULL;
}
static void *WINAPI crt_bsearch_s(const void *key, const void *base, size_t n, size_t sz, cmp_s_fn c, void *ctx)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int r = c(ctx, key, (const u8 *)base + mid * sz);
        if (!r) return (u8 *)base + mid * sz;
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    return NULL;
}
typedef struct { int q, r; } div_t_;
typedef struct { long long q, r; } lldiv_t_;
static u64 WINAPI crt_div(int a, int b) { div_t_ d = { a / b, a % b }; u64 r; memcpy(&r, &d, 8); return r; }
static lldiv_t_ *WINAPI crt_lldiv(lldiv_t_ *out, long long a, long long b) { out->q = a / b; out->r = a % b; return out; }
static unsigned rand_s_state;
static int WINAPI crt_rand_s(unsigned *r)
{
    u32 a, b, c, d, v = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if ((c >> 30) & 1) { u8 ok = 0; for (int i = 0; i < 10 && !ok; i++) __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=q"(ok)); if (ok) { *r = v; return 0; } }
    rand_s_state = rand_s_state * 1103515245u + 12345u + (u32)rdtsc_();
    *r = rand_s_state ^ (u32)(rdtsc_() >> 7);
    return 0;
}
static unsigned WINAPI crt__rotl(unsigned v, int s) { s &= 31; return (v << s) | (v >> ((32 - s) & 31)); }
static unsigned WINAPI crt__rotr(unsigned v, int s) { s &= 31; return (v >> s) | (v << ((32 - s) & 31)); }
static u64 WINAPI crt__rotl64(u64 v, int s) { s &= 63; return (v << s) | (v >> ((64 - s) & 63)); }
static u64 WINAPI crt__rotr64(u64 v, int s) { s &= 63; return (v >> s) | (v << ((64 - s) & 63)); }
static unsigned short WINAPI crt__byteswap_ushort(unsigned short v) { return (unsigned short)((v >> 8) | (v << 8)); }
static unsigned long WINAPI crt__byteswap_ulong(unsigned long v) { return __builtin_bswap32((u32)v); }
static u64 WINAPI crt__byteswap_uint64(u64 v) { return __builtin_bswap64(v); }

/* ==== time ==========================================================================================
 * Local time with daylight saving, by the rules of the year in question (win32/nls/user/tz.c). The TZ environment
 * variable works as in Microsoft's library: "CET-1CEST" (three letters, hours west, a daylight name), with US rules. */
typedef struct { int sec, min, hour, mday, mon, year, wday, yday, isdst; } tm_;
static tm_ tm_buf;                                         /* like the CRT: one per... process here */
s32  tz_bias_utc(s64 ft, int *id);
s32  tz_local_choices(s64 ft, s32 *std, s32 *day, int *id);
void tz_names(s32 *bias, s32 *dst, char std[64], char day[64]);
static long tz_timezone, tz_dstbias;
static int tz_daylight;
static char tz_std[64] = "UTC", tz_dst[64] = "UTC";
static char *tz_strs[2] = { tz_std, tz_dst };
static int tz_from_env, tz_done;                           /* TZ is set: bias tz_timezone, US daylight saving if tz_daylight */
static void WINAPI crt__tzset(void)
{
    const char *e = env_get("TZ");
    tz_from_env = 0; tz_done = 1;
    if (e && *e) {
        int n = 0, sign = 1, v[3] = { 0, 0, 0 };
        while (n < 3 && e[n] && e[n] != ',') n++;
        memcpy(tz_std, e, (size_t)n); tz_std[n] = 0;
        e += n;
        if (*e == '-' || *e == '+') sign = *e++ == '-' ? -1 : 1;
        for (int k = 0; k < 3; k++) { while (*e >= '0' && *e <= '9') v[k] = v[k] * 10 + *e++ - '0'; if (*e != ':') break; e++; }
        for (n = 0; n < 3 && e[n]; n++) tz_dst[n] = e[n];
        tz_dst[n] = 0;
        tz_timezone = sign * (v[0] * 3600l + v[1] * 60 + v[2]);
        tz_daylight = n > 0; tz_dstbias = -3600;
        tz_from_env = 1;
        return;
    }
    s32 b, d;
    tz_names(&b, &d, tz_std, tz_dst);
    tz_timezone = b * 60l; tz_daylight = d != 0; tz_dstbias = d * 60l;
}
static void tz_ready(void) { if (!tz_done) crt__tzset(); }
int to_tm(long long t, tm_ *r);
static int us_dst(long long s)                             /* s: seconds of local standard time; second Sunday of March, 2:00, to the first one of November */
{
    tm_ t;
    to_tm(s, &t);
    int sun = t.mday - t.wday;                             /* this week's Sunday, as a day of this month */
    if (t.mon == 2) return sun > 14 || (sun >= 8 && (t.wday || t.hour >= 2));
    if (t.mon == 10) return sun < 1 || (sun <= 7 && !t.wday && t.hour < 1);
    return t.mon > 2 && t.mon < 10;
}
#define UNIX_FT(s) (((s) + 11644473600ll) * 10000000ll)
static long tz_at(long long utc, int *dst)                 /* UTC - local time in seconds, at a time */
{
    int id;
    tz_ready();
    if (tz_from_env) { *dst = tz_daylight && us_dst(utc - tz_timezone); return tz_timezone - (*dst ? 3600 : 0); }
    long b = tz_bias_utc(UNIX_FT(utc), &id) * 60l;
    *dst = id == 2;
    return b;
}
static long long local_to_utc(long long s, int isdst)      /* mktime: s = local time as if it were UTC; isdst < 0: find out */
{
    s32 std, day;
    int id;
    long b;
    tz_ready();
    if (tz_from_env) { std = (s32)(tz_timezone / 60); int d = isdst < 0 ? tz_daylight && us_dst(s) : isdst > 0 && tz_daylight; return s + tz_timezone - (d ? 3600 : 0); }
    b = tz_local_choices(UNIX_FT(s), &std, &day, &id);
    if (isdst > 0) return s + (id ? day : std) * 60l;
    if (isdst == 0) return s + std * 60l;
    if (id == 2 && b == day && tz_bias_utc(UNIX_FT(s + std * 60l), &id) == std) return s + std * 60l;      /* it occurs twice: the second one, like Microsoft's */
    return s + b * 60l;
}
static int *WINAPI crt___daylight(void) { return &tz_daylight; }
static long *WINAPI crt___timezone(void) { return &tz_timezone; }
static char **WINAPI crt___tzname(void) { return tz_strs; }
static long *WINAPI crt___dstbias(void) { return &tz_dstbias; }
static int WINAPI crt__get_timezone(long *t) { tz_ready(); *t = tz_timezone; return 0; }
static int WINAPI crt__get_daylight(int *d) { tz_ready(); *d = tz_daylight; return 0; }
static int WINAPI crt__get_dstbias(long *d) { tz_ready(); *d = tz_dstbias; return 0; }
static int WINAPI crt__get_tzname(size_t *ret, char *b, size_t n, int i)
{
    if (i < 0 || i > 1) return EINVAL;
    tz_ready();
    size_t l = strlen(tz_strs[i]) + 1;
    if (ret) *ret = l;
    if (b && n >= l) strcpy(b, tz_strs[i]);
    else if (b) return ERANGE;
    return 0;
}

int to_tm(long long t, tm_ *r)
{
    long long days = t / 86400, rem = t % 86400;
    if (rem < 0) { rem += 86400; days--; }
    r->hour = (int)(rem / 3600); r->min = (int)(rem / 60 % 60); r->sec = (int)(rem % 60);
    r->wday = (int)((days + 4) % 7); if (r->wday < 0) r->wday += 7;
    long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    y += m <= 2;
    r->year = (int)(y - 1900); r->mon = m - 1; r->mday = d;
    static const short cum[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int leap = (y % 4 == 0 && y % 100) || y % 400 == 0;
    r->yday = cum[m - 1] + d - 1 + (leap && m > 2);
    r->isdst = 0;
    return 0;
}
static long long from_tm(tm_ *t)
{
    long long y = (long long)t->year + 1900, m = t->mon;
    y += m / 12; m %= 12; if (m < 0) { m += 12; y--; }
    long long yy = y - (m < 2), era = (yy >= 0 ? yy : yy - 399) / 400, yoe = yy - era * 400;
    long long doy = (153 * (m + (m > 1 ? -2 : 10)) + 2) / 5 + t->mday - 1;
    long long days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    long long s = days * 86400 + (long long)t->hour * 3600 + (long long)t->min * 60 + t->sec;
    to_tm(s, t);                                           /* normalise the fields like mktime does */
    return s;
}
static tm_ *WINAPI crt__gmtime64(const long long *t) { if (!t || *t < 0) { set_errno(EINVAL); return NULL; } to_tm(*t, &tm_buf); return &tm_buf; }
static tm_ *WINAPI crt__gmtime32(const int *t) { long long v = *t; return crt__gmtime64(&v); }
static int WINAPI crt__gmtime64_s(tm_ *r, const long long *t) { if (!r || !t || *t < 0) return EINVAL; to_tm(*t, r); return 0; }
static int WINAPI crt__gmtime32_s(tm_ *r, const int *t) { long long v = *t; return crt__gmtime64_s(r, &v); }
static void crt_to_local(long long t, tm_ *r) { int d; long b = tz_at(t, &d); to_tm(t - b, r); r->isdst = d; }
static tm_ *WINAPI crt__localtime64(const long long *t) { if (!t || *t < 0) { set_errno(EINVAL); return NULL; } crt_to_local(*t, &tm_buf); return &tm_buf; }
static tm_ *WINAPI crt__localtime32(const int *t) { long long v = *t; return crt__localtime64(&v); }
static int WINAPI crt__localtime64_s(tm_ *r, const long long *t) { if (!r || !t || *t < 0) return EINVAL; crt_to_local(*t, r); return 0; }
static int WINAPI crt__localtime32_s(tm_ *r, const int *t) { long long v = *t; return crt__localtime64_s(r, &v); }
static long long WINAPI crt__mkgmtime64(tm_ *t) { return from_tm(t); }
static int WINAPI crt__mkgmtime32(tm_ *t) { return (int)from_tm(t); }
static long long WINAPI crt__mktime64(tm_ *t)
{
    int dst = t->isdst;
    long long s = local_to_utc(from_tm(t), dst);
    if (s < 0) return -1;
    crt_to_local(s, t);
    return s;
}
static int WINAPI crt__mktime32(tm_ *t) { return (int)crt__mktime64(t); }
static long long WINAPI crt__time64(long long *t)
{
    long long v = (long long)((filetime_now() - 116444736000000000ull) / 10000000ull);
    if (t) *t = v;
    return v;
}
static int WINAPI crt__time32(int *t) { int v = (int)crt__time64(NULL); if (t) *t = v; return v; }
static double WINAPI crt__difftime64(long long a, long long b) { return (double)(a - b); }
static double WINAPI crt__difftime32(int a, int b) { return (double)a - (double)b; }
static const char *const wd_names[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const mon_names[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                         "September", "October", "November", "December" };
static char asc_buf[32];
static char *WINAPI crt_asctime(const tm_ *t)
{
    fmt_snprintf(asc_buf, sizeof asc_buf, "%.3s %.3s %2d %02d:%02d:%02d %d\n", wd_names[(t->wday % 7 + 7) % 7],
                 mon_names[(t->mon % 12 + 12) % 12], t->mday, t->hour, t->min, t->sec, t->year + 1900);
    return asc_buf;
}
static int WINAPI crt_asctime_s(char *b, size_t n, const tm_ *t) { if (!b || n < 26) return EINVAL; strcpy(b, crt_asctime(t)); return 0; }
static char *WINAPI crt__ctime64(const long long *t) { tm_ *r = crt__localtime64(t); return r ? crt_asctime(r) : NULL; }
static char *WINAPI crt__ctime32(const int *t) { long long v = *t; return crt__ctime64(&v); }
static int WINAPI crt__ctime64_s(char *b, size_t n, const long long *t) { tm_ r; if (crt__localtime64_s(&r, t)) return EINVAL; return crt_asctime_s(b, n, &r); }

static size_t do_strftime(char *out, size_t max, const char *f, const tm_ *t)
{
    size_t n = 0;
    char tmp[64];
    for (; *f; f++) {
        const char *s = tmp;
        if (*f != '%') { tmp[0] = *f; tmp[1] = 0; }
        else {
            f++;
            if (*f == '#' || *f == 'E' || *f == 'O') f++;
            int y = t->year + 1900;
            switch (*f) {
            case 'a': fmt_snprintf(tmp, sizeof tmp, "%.3s", wd_names[(t->wday % 7 + 7) % 7]); break;
            case 'A': s = wd_names[(t->wday % 7 + 7) % 7]; break;
            case 'b': case 'h': fmt_snprintf(tmp, sizeof tmp, "%.3s", mon_names[(t->mon % 12 + 12) % 12]); break;
            case 'B': s = mon_names[(t->mon % 12 + 12) % 12]; break;
            case 'c': fmt_snprintf(tmp, sizeof tmp, "%02d/%02d/%02d %02d:%02d:%02d", t->mon + 1, t->mday, y % 100, t->hour, t->min, t->sec); break;
            case 'C': fmt_snprintf(tmp, sizeof tmp, "%02d", y / 100); break;
            case 'd': fmt_snprintf(tmp, sizeof tmp, "%02d", t->mday); break;
            case 'D': case 'x': fmt_snprintf(tmp, sizeof tmp, "%02d/%02d/%02d", t->mon + 1, t->mday, y % 100); break;
            case 'e': fmt_snprintf(tmp, sizeof tmp, "%2d", t->mday); break;
            case 'F': fmt_snprintf(tmp, sizeof tmp, "%d-%02d-%02d", y, t->mon + 1, t->mday); break;
            case 'g': case 'G': case 'V': {
                int wd = (t->wday + 6) % 7, wk = (t->yday - wd + 10) / 7, gy = y;
                if (wk < 1) { gy--; wk = 52; } else if (wk > 52) { int leap = (y % 4 == 0 && y % 100) || y % 400 == 0; if (t->yday - wd + 3 >= 365 + leap) { gy++; wk = 1; } }
                if (*f == 'V') fmt_snprintf(tmp, sizeof tmp, "%02d", wk);
                else if (*f == 'G') fmt_snprintf(tmp, sizeof tmp, "%d", gy);
                else fmt_snprintf(tmp, sizeof tmp, "%02d", gy % 100);
                break;
            }
            case 'H': fmt_snprintf(tmp, sizeof tmp, "%02d", t->hour); break;
            case 'I': fmt_snprintf(tmp, sizeof tmp, "%02d", t->hour % 12 ? t->hour % 12 : 12); break;
            case 'j': fmt_snprintf(tmp, sizeof tmp, "%03d", t->yday + 1); break;
            case 'm': fmt_snprintf(tmp, sizeof tmp, "%02d", t->mon + 1); break;
            case 'M': fmt_snprintf(tmp, sizeof tmp, "%02d", t->min); break;
            case 'n': s = "\n"; break;
            case 'p': s = t->hour < 12 ? "AM" : "PM"; break;
            case 'r': fmt_snprintf(tmp, sizeof tmp, "%02d:%02d:%02d %s", t->hour % 12 ? t->hour % 12 : 12, t->min, t->sec, t->hour < 12 ? "AM" : "PM"); break;
            case 'R': fmt_snprintf(tmp, sizeof tmp, "%02d:%02d", t->hour, t->min); break;
            case 'S': fmt_snprintf(tmp, sizeof tmp, "%02d", t->sec); break;
            case 't': s = "\t"; break;
            case 'T': case 'X': fmt_snprintf(tmp, sizeof tmp, "%02d:%02d:%02d", t->hour, t->min, t->sec); break;
            case 'u': fmt_snprintf(tmp, sizeof tmp, "%d", t->wday ? t->wday : 7); break;
            case 'U': fmt_snprintf(tmp, sizeof tmp, "%02d", (t->yday + 7 - t->wday) / 7); break;
            case 'w': fmt_snprintf(tmp, sizeof tmp, "%d", t->wday); break;
            case 'W': fmt_snprintf(tmp, sizeof tmp, "%02d", (t->yday + 7 - (t->wday + 6) % 7) / 7); break;
            case 'y': fmt_snprintf(tmp, sizeof tmp, "%02d", y % 100); break;
            case 'Y': fmt_snprintf(tmp, sizeof tmp, "%d", y); break;
            case 'z': { tm_ c = *t; long long u = from_tm(&c); long o = (long)((u - local_to_utc(u, t->isdst)) / 60); fmt_snprintf(tmp, sizeof tmp, "%c%02ld%02ld", o < 0 ? '-' : '+', (o < 0 ? -o : o) / 60, (o < 0 ? -o : o) % 60); break; }
            case 'Z': tz_ready(); s = tz_strs[t->isdst > 0]; break;
            case '%': s = "%"; break;
            default: if (!*f) return 0; tmp[0] = '%'; tmp[1] = *f; tmp[2] = 0; break;
            }
        }
        size_t l = strlen(s);
        if (n + l >= max) { if (max) out[0] = 0; return 0; }
        memcpy(out + n, s, l);
        n += l;
    }
    out[n] = 0;
    return n;
}
static size_t WINAPI crt_strftime(char *o, size_t m, const char *f, const tm_ *t) { return do_strftime(o, m, f, t); }
static size_t WINAPI crt__strftime_l(char *o, size_t m, const char *f, const tm_ *t, void *l) { (void)l; return do_strftime(o, m, f, t); }
static size_t WINAPI crt_wcsftime(wchar *o, size_t m, const wchar *f, const tm_ *t)
{
    char *uf = u8_of(f), tmp[1024];
    size_t r = uf ? do_strftime(tmp, sizeof tmp, uf, t) : 0;
    proc_free(uf);
    if (!r || r + 1 > m) { if (m) o[0] = 0; return 0; }
    return to_wide(tmp, r, o, m);
}
static long WINAPI crt_clock(void) { return (long)tick_ms(); }

/* ==== math on the x87 unit ===================================================================== */
typedef long double ld;
static ld x_fyl2x(ld x, ld y) { ld r; __asm__("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
static ld x_fyl2xp1(ld x, ld y) { ld r; __asm__("fyl2xp1" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
static ld x_frndint(ld x) { ld r; __asm__("frndint" : "=t"(r) : "0"(x)); return r; }
static ld x_f2xm1(ld x) { ld r; __asm__("f2xm1" : "=t"(r) : "0"(x)); return r; }
static ld x_fpatan(ld y, ld x) { ld r; __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
static ld x_fsqrt(ld x) { ld r; __asm__("fsqrt" : "=t"(r) : "0"(x)); return r; }
static ld x_fprem(ld x, ld y)
{
    ld r; u16 sw;
    do __asm__("fprem; fnstsw %%ax" : "=t"(r), "=a"(sw) : "0"(x), "u"(y)); while ((sw & 0x400) && ((x = r), 1));
    return r;
}
static ld x_fprem1(ld x, ld y)
{
    ld r; u16 sw;
    do __asm__("fprem1; fnstsw %%ax" : "=t"(r), "=a"(sw) : "0"(x), "u"(y)); while ((sw & 0x400) && ((x = r), 1));
    return r;
}
#define LN2L    0.693147180559945309417232121458176568L
#define LOG2EL  1.442695040888963407359924681001892137L
#define LG2L    0.301029995663981195213738894724493027L
static int isnan_(double x) { return x != x; }
static int isinf_(double x) { return x == __builtin_inf() || x == -__builtin_inf(); }
static ld exp2l_(ld x)
{
    if (x != x) return x;
    if (x > 16384) return __builtin_infl();
    if (x < -16500) return 0;
    ld i = x_frndint(x);
    return x_fscale(x_f2xm1(x - i) + 1.0L, i);
}
static double WINAPI crt_exp(double x) { return (double)exp2l_((ld)x * LOG2EL); }
static double WINAPI crt_exp2(double x) { return (double)exp2l_(x); }
static double WINAPI crt_log(double x) { if (x < 0) return __builtin_nan(""); if (x == 0) return -__builtin_inf(); return (double)x_fyl2x(x, LN2L); }
static double WINAPI crt_log2(double x) { if (x < 0) return __builtin_nan(""); if (x == 0) return -__builtin_inf(); return (double)x_fyl2x(x, 1.0L); }
static double WINAPI crt_log10(double x) { if (x < 0) return __builtin_nan(""); if (x == 0) return -__builtin_inf(); return (double)x_fyl2x(x, LG2L); }
static double WINAPI crt_log1p(double x)
{
    if (x < -1) return __builtin_nan("");
    if (x == -1) return -__builtin_inf();
    if (x > -0.29 && x < 0.29) return (double)x_fyl2xp1(x, LN2L);
    return (double)x_fyl2x(1.0L + x, LN2L);
}
static double WINAPI crt_expm1(double x)
{
    if (x > -0.5 && x < 0.5) { ld t = (ld)x * LOG2EL; return (double)x_f2xm1(t); }
    return (double)(exp2l_((ld)x * LOG2EL) - 1.0L);
}
static double WINAPI crt_pow(double x, double y)
{
    if (y == 0) return 1.0;
    if (x == 1.0) return 1.0;
    if (isnan_(x) || isnan_(y)) return x + y;
    ld yi = x_frndint(y);
    int yint = yi == (ld)y, yodd = yint && x_fprem(y, 2.0L) != 0;
    if (x == 0) {
        if (y < 0) return yodd ? (1.0 / x) : __builtin_inf();
        return yodd ? x : 0.0;
    }
    if (isinf_(y)) {
        double ax = x < 0 ? -x : x;
        if (ax == 1) return 1.0;
        return (ax > 1) == (y > 0) ? __builtin_inf() : 0.0;
    }
    if (isinf_(x)) {
        if (x > 0) return y > 0 ? x : 0.0;
        if (y > 0) return yodd ? x : -x;
        return yodd ? -0.0 : 0.0;
    }
    int neg = 0;
    ld ax = x;
    if (x < 0) {
        if (!yint) return __builtin_nan("");
        neg = yodd; ax = -ax;
    }
    if (yint && y >= -64 && y <= 64) {                     /* exact for small integer powers */
        long long n = (long long)y;
        int inv = n < 0;
        if (inv) n = -n;
        ld r = 1.0L, b = ax;
        while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
        if (inv) r = 1.0L / r;
        return (double)(neg ? -r : r);
    }
    ld r = exp2l_((ld)y * x_fyl2x(ax, 1.0L));
    return (double)(neg ? -r : r);
}
static double WINAPI crt_sqrt(double x) { return x < 0 ? __builtin_nan("") : (double)x_fsqrt(x); }
static double WINAPI crt_cbrt(double x)
{
    if (x == 0 || isnan_(x) || isinf_(x)) return x;
    ld a = x < 0 ? -(ld)x : (ld)x, r = exp2l_(x_fyl2x(a, 1.0L) / 3.0L);
    r = r - (r * r * r - a) / (3.0L * r * r);              /* one Newton step */
    return (double)(x < 0 ? -r : r);
}
static double WINAPI crt_sin(double x) { ld r; if (isinf_(x)) return __builtin_nan(""); __asm__("fsin" : "=t"(r) : "0"((ld)x)); return (double)r; }
static double WINAPI crt_cos(double x) { ld r; if (isinf_(x)) return __builtin_nan(""); __asm__("fcos" : "=t"(r) : "0"((ld)x)); return (double)r; }
static double WINAPI crt_tan(double x) { ld r, one; if (isinf_(x)) return __builtin_nan(""); __asm__("fptan" : "=t"(one), "=u"(r) : "0"((ld)x)); (void)one; return (double)r; }
static double WINAPI crt_atan2(double y, double x) { return (double)x_fpatan(y, x); }
static double WINAPI crt_atan(double x) { return (double)x_fpatan(x, 1.0L); }
static double WINAPI crt_asin(double x) { if (x < -1 || x > 1) return __builtin_nan(""); return (double)x_fpatan(x, x_fsqrt(1.0L - (ld)x * x)); }
static double WINAPI crt_acos(double x) { if (x < -1 || x > 1) return __builtin_nan(""); return (double)x_fpatan(x_fsqrt(1.0L - (ld)x * x), x); }
static double WINAPI crt_sinh(double x) { if (x > -1e-5 && x < 1e-5) return x; ld e = exp2l_((ld)x * LOG2EL); return (double)((e - 1.0L / e) / 2); }
static double WINAPI crt_cosh(double x) { ld e = exp2l_((ld)x * LOG2EL); return (double)((e + 1.0L / e) / 2); }
static double WINAPI crt_tanh(double x)
{
    if (x > 22) return 1.0;
    if (x < -22) return -1.0;
    if (x > -1e-5 && x < 1e-5) return x;
    ld e = exp2l_(2.0L * x * LOG2EL);
    return (double)((e - 1) / (e + 1));
}
static double WINAPI crt_asinh(double x) { ld a = x < 0 ? -(ld)x : x; ld r = x_fyl2x(a + x_fsqrt(a * a + 1), LN2L); return (double)(x < 0 ? -r : r); }
static double WINAPI crt_acosh(double x) { if (x < 1) return __builtin_nan(""); return (double)x_fyl2x(x + x_fsqrt((ld)x * x - 1), LN2L); }
static double WINAPI crt_atanh(double x) { if (x <= -1 || x >= 1) return x == 1 ? __builtin_inf() : x == -1 ? -__builtin_inf() : __builtin_nan(""); return (double)(0.5L * x_fyl2x((1.0L + x) / (1.0L - x), LN2L)); }
static double WINAPI crt_fmod(double x, double y) { if (y == 0 || isinf_(x) || isnan_(x) || isnan_(y)) return __builtin_nan(""); if (isinf_(y)) return x; return (double)x_fprem(x, y); }
static double WINAPI crt_remainder(double x, double y) { if (y == 0) return __builtin_nan(""); return (double)x_fprem1(x, y); }
static double WINAPI crt_hypot(double x, double y)
{
    if (isinf_(x) || isinf_(y)) return __builtin_inf();
    return (double)x_fsqrt((ld)x * x + (ld)y * y);
}
static double WINAPI crt_trunc(double x) { if (isnan_(x) || x >= 4503599627370496.0 || x <= -4503599627370496.0) return x; double t = (double)(long long)x; return t == 0 && x < 0 ? -0.0 : t; }
static double WINAPI crt_floor(double x) { double t = crt_trunc(x); return t > x ? t - 1 : t; }
static double WINAPI crt_ceil(double x) { double t = crt_trunc(x); return t < x ? t + 1 : (t == 0 && x < 0 ? -0.0 : t); }
static double WINAPI crt_round(double x) { double t = crt_trunc(x); double d = x - t; if (d >= 0.5) t += 1; else if (d <= -0.5) t -= 1; return t; }
static double WINAPI crt_rint(double x)
{
    if (isnan_(x) || x >= 4503599627370496.0 || x <= -4503599627370496.0) return x;
    volatile double big = x < 0 ? -4503599627370496.0 : 4503599627370496.0;
    double r = (x + big) - big;
    return r == 0 ? (x < 0 ? -0.0 : 0.0) : r;
}
static long WINAPI crt_lround(double x) { return (long)crt_round(x); }
static long long WINAPI crt_llround(double x) { return (long long)crt_round(x); }
static long WINAPI crt_lrint(double x) { return (long)crt_rint(x); }
static long long WINAPI crt_llrint(double x) { return (long long)crt_rint(x); }
static double WINAPI crt_fabs(double x) { u64 b; memcpy(&b, &x, 8); b &= ~(1ull << 63); memcpy(&x, &b, 8); return x; }
static double WINAPI crt_copysign(double x, double y) { u64 a, b; memcpy(&a, &x, 8); memcpy(&b, &y, 8); a = (a & ~(1ull << 63)) | (b & (1ull << 63)); memcpy(&x, &a, 8); return x; }
static double WINAPI crt__chgsign(double x) { return -x; }
static double WINAPI crt_modf(double x, double *ip) { double t = crt_trunc(x); if (ip) *ip = t; return isinf_(x) ? crt_copysign(0, x) : x - t; }
static double WINAPI crt_ldexp(double x, int e) { if (x == 0 || isinf_(x) || isnan_(x)) return x; return (double)x_fscale(x, e); }
static double WINAPI crt_frexp(double x, int *e)
{
    *e = 0;
    if (x == 0 || isnan_(x) || isinf_(x)) return x;
    u64 b; memcpy(&b, &x, 8);
    int ex = (int)((b >> 52) & 0x7FF);
    if (!ex) { x *= 18014398509481984.0; memcpy(&b, &x, 8); *e = (int)((b >> 52) & 0x7FF) - 1022 - 54; }   /* subnormal: scale by 2^54 */
    else *e = ex - 1022;
    b = (b & ~(0x7FFull << 52)) | (1022ull << 52);
    memcpy(&x, &b, 8);
    return x;
}
static double WINAPI crt_scalbn(double x, int e) { return crt_ldexp(x, e); }
static double WINAPI crt_logb(double x) { int e; if (x == 0) return -__builtin_inf(); crt_frexp(x, &e); return e - 1; }
static int WINAPI crt_ilogb(double x) { int e; if (x == 0) return -2147483647 - 1; crt_frexp(x, &e); return e - 1; }
static double WINAPI crt_fmin(double a, double b) { return isnan_(a) ? b : isnan_(b) ? a : a < b ? a : b; }
static double WINAPI crt_fmax(double a, double b) { return isnan_(a) ? b : isnan_(b) ? a : a > b ? a : b; }
static double WINAPI crt_fdim(double a, double b) { return a > b ? a - b : 0.0; }
static double WINAPI crt_fma(double a, double b, double c) { return (double)((ld)a * b + c); }
static double WINAPI crt_nan(const char *s) { (void)s; return __builtin_nan(""); }
static double WINAPI crt_nextafter(double x, double y)
{
    if (isnan_(x) || isnan_(y)) return x + y;
    if (x == y) return y;
    if (x == 0) { u64 b = 1; double r; memcpy(&r, &b, 8); return y > 0 ? r : -r; }
    u64 b; memcpy(&b, &x, 8);
    if ((x < y) == (x > 0)) b++; else b--;
    memcpy(&x, &b, 8);
    return x;
}
/* erf and erfc in the x87 format: a series of positive terms up to 3, a continued fraction above */
static ld erfc_cf(ld x)                                    /* x > 0: erfc(x) */
{
    ld f = 0;
    for (int k = 120; k > 0; k--) f = (k * 0.5L) / (x + f);
    return exp2l_(-x * x * LOG2EL) / ((x + f) * 1.772453850905516027298L);
}
static ld erf_series(ld x)
{
    ld t = x, sum = x, x2 = x * x;
    for (int n = 1; n < 200; n++) { t *= 2 * x2 / (2 * n + 1); sum += t; if (t < sum * 1e-21L) break; }
    return sum * exp2l_(-x2 * LOG2EL) * 1.128379167095512573896L;
}
static double WINAPI crt_erf(double x)
{
    if (isnan_(x)) return x;
    double ax = x < 0 ? -x : x;
    ld r = ax > 6 ? 1.0L : ax < 3 ? erf_series(ax) : 1 - erfc_cf(ax);
    return (double)(x < 0 ? -r : r);
}
static double WINAPI crt_erfc(double x)
{
    if (isnan_(x)) return x;
    if (x > 27.3) return 0;
    return (double)(x < 0.5 ? 1 - (x < 0 ? -(ld)-crt_erf(x) : erf_series(x)) : x < 2 ? 1 - erf_series(x) : erfc_cf(x));
}
static double WINAPI crt_tgamma(double x)
{
    if (x == crt_floor(x) && x <= 0) return __builtin_nan("");
    if (x < 0.5) return 3.14159265358979323846 / (crt_sin(3.14159265358979323846 * x) * crt_tgamma(1 - x));
    static const double g[] = { 0.99999999999980993, 676.5203681218851, -1259.1392167224028, 771.32342877765313,
                                -176.61502916214059, 12.507343278686905, -0.13857109526572012, 9.9843695780195716e-6, 1.5056327351493116e-7 };
    x -= 1;
    double a = g[0], t = x + 7.5;
    for (int i = 1; i < 9; i++) a += g[i] / (x + i);
    return 2.5066282746310002 * crt_pow(t, x + 0.5) * crt_exp(-t) * a;
}
static double WINAPI crt_lgamma(double x)
{
    if (isinf_(x)) return __builtin_inf();
    if (x > 20) {                                          /* Stirling's series (tgamma overflows at 171) */
        ld v = x, v2 = v * v;
        return (double)((v - 0.5L) * x_fyl2x(v, LN2L) - v + 0.918938533204672741780L + (1 / 12.0L - (1 / 360.0L - (1 / 1260.0L - 1 / (1680 * v2)) / v2) / v2) / v);
    }
    double g = crt_tgamma(x);
    return isnan_(g) && !isnan_(x) ? __builtin_inf() : crt_log(g < 0 ? -g : g);
}
static int WINAPI crt__isnan(double x) { return isnan_(x); }
static int WINAPI crt__finite(double x) { return !isnan_(x) && !isinf_(x); }
static int WINAPI crt__fpclass(double x)
{
    u64 b; memcpy(&b, &x, 8);
    int neg = (int)(b >> 63), ex = (int)((b >> 52) & 0x7FF);
    u64 m = b & ((1ull << 52) - 1);
    if (ex == 0x7FF) return m ? ((m >> 51) ? 2 : 1) : (neg ? 4 : 0x200);   /* _FPCLASS_QNAN, SNAN, NINF, PINF */
    if (!ex) return m ? (neg ? 0x10 : 0x80) : (neg ? 0x20 : 0x40);         /* ND, PD, NZ, PZ */
    return neg ? 8 : 0x100;                                                /* NN, PN */
}
/* ucrt classification: FP_INFINITE 1, FP_NAN 2, FP_NORMAL -1, FP_SUBNORMAL -2, FP_ZERO 0 */
static short dclass(double x)
{
    u64 b; memcpy(&b, &x, 8);
    int ex = (int)((b >> 52) & 0x7FF);
    u64 m = b & ((1ull << 52) - 1);
    if (ex == 0x7FF) return m ? 2 : 1;
    if (!ex) return m ? -2 : 0;
    return -1;
}
static short WINAPI crt__dclass(double x) { return dclass(x); }
static short WINAPI crt__fdclass(float x) { return dclass(x); }
static short WINAPI crt__dtest(double *x) { return dclass(*x); }
static short WINAPI crt__fdtest(float *x) { return dclass(*x); }
static int WINAPI crt__dsign(double x) { u64 b; memcpy(&b, &x, 8); return (int)(b >> 63); }
static int WINAPI crt__fdsign(float x) { u32 b; memcpy(&b, &x, 4); return (int)(b >> 31); }
static double WINAPI crt__copysign(double x, double y) { return crt_copysign(x, y); }
static double WINAPI crt__hypot(double x, double y) { return crt_hypot(x, y); }
static double WINAPI crt__logb(double x) { return crt_logb(x); }
static double WINAPI crt__nextafter(double x, double y) { return crt_nextafter(x, y); }
static double WINAPI crt__scalb(double x, long e) { return crt_ldexp(x, (int)e); }
/* float versions */
#define F1(n) static float WINAPI crt_##n##f(float x) { return (float)crt_##n(x); }
#define F2(n) static float WINAPI crt_##n##f(float x, float y) { return (float)crt_##n(x, y); }
F1(sin) F1(cos) F1(tan) F1(asin) F1(acos) F1(atan) F1(sinh) F1(cosh) F1(tanh) F1(exp) F1(exp2) F1(log) F1(log2) F1(log10)
F1(sqrt) F1(cbrt) F1(floor) F1(ceil) F1(trunc) F1(round) F1(rint) F1(fabs) F1(log1p) F1(expm1) F1(asinh) F1(acosh) F1(atanh)
F1(erf) F1(erfc) F1(tgamma) F1(lgamma)
F2(atan2) F2(pow) F2(fmod) F2(hypot) F2(copysign) F2(fmin) F2(fmax) F2(remainder) F2(fdim)
static float WINAPI crt_ldexpf(float x, int e) { return (float)crt_ldexp(x, e); }
static float WINAPI crt_frexpf(float x, int *e) { return (float)crt_frexp(x, e); }
static float WINAPI crt_modff(float x, float *ip) { double i; float r = (float)crt_modf(x, &i); *ip = (float)i; return r; }
static long WINAPI crt_lroundf(float x) { return crt_lround(x); }
static float WINAPI crt_nanf(const char *s) { (void)s; return __builtin_nanf(""); }
static float WINAPI crt_fmaf(float a, float b, float c) { return (float)((double)a * b + c); }

#ifdef __i386__
/* the _CI* functions (sys32.S) take their arguments from the x87 stack */
#define CI(n) double ci_fn_##n(double x); double ci_fn_##n(double x) { return crt_##n(x); }
CI(sin) CI(cos) CI(tan) CI(asin) CI(acos) CI(atan) CI(sinh) CI(cosh) CI(tanh) CI(exp) CI(log) CI(log10) CI(sqrt)
#undef CI
#define CI(n) double ci_fn_##n(double x, double y); double ci_fn_##n(double x, double y) { return crt_##n(x, y); }
CI(atan2) CI(fmod) CI(pow)
#else
/* ==== setjmp / longjmp (x64 _JUMP_BUFFER) ========================================================= */
__asm__(
    ".text\n"
    ".globl crt__setjmp\n"
    "crt__setjmp:\n"
    "  mov %rdx, (%rcx)\n"            /* Frame */
    "  mov %rbx, 8(%rcx)\n"
    "  lea 8(%rsp), %rax\n"
    "  mov %rax, 0x10(%rcx)\n"        /* Rsp after return */
    "  mov %rbp, 0x18(%rcx)\n"
    "  mov %rsi, 0x20(%rcx)\n"
    "  mov %rdi, 0x28(%rcx)\n"
    "  mov %r12, 0x30(%rcx)\n"
    "  mov %r13, 0x38(%rcx)\n"
    "  mov %r14, 0x40(%rcx)\n"
    "  mov %r15, 0x48(%rcx)\n"
    "  mov (%rsp), %rax\n"
    "  mov %rax, 0x50(%rcx)\n"        /* Rip */
    "  stmxcsr 0x58(%rcx)\n"
    "  fnstcw 0x5C(%rcx)\n"
    "  movdqu %xmm6, 0x60(%rcx)\n"
    "  movdqu %xmm7, 0x70(%rcx)\n"
    "  movdqu %xmm8, 0x80(%rcx)\n"
    "  movdqu %xmm9, 0x90(%rcx)\n"
    "  movdqu %xmm10, 0xA0(%rcx)\n"
    "  movdqu %xmm11, 0xB0(%rcx)\n"
    "  movdqu %xmm12, 0xC0(%rcx)\n"
    "  movdqu %xmm13, 0xD0(%rcx)\n"
    "  movdqu %xmm14, 0xE0(%rcx)\n"
    "  movdqu %xmm15, 0xF0(%rcx)\n"
    "  xor %eax, %eax\n"
    "  ret\n"
    ".globl crt_longjmp\n"
    "crt_longjmp:\n"
    "  mov %edx, %eax\n"
    "  test %eax, %eax\n"
    "  jnz 1f\n"
    "  inc %eax\n"
    "1:\n"
    "  mov 8(%rcx), %rbx\n"
    "  mov 0x18(%rcx), %rbp\n"
    "  mov 0x20(%rcx), %rsi\n"
    "  mov 0x28(%rcx), %rdi\n"
    "  mov 0x30(%rcx), %r12\n"
    "  mov 0x38(%rcx), %r13\n"
    "  mov 0x40(%rcx), %r14\n"
    "  mov 0x48(%rcx), %r15\n"
    "  ldmxcsr 0x58(%rcx)\n"
    "  fnclex\n"
    "  fldcw 0x5C(%rcx)\n"
    "  movdqu 0x60(%rcx), %xmm6\n"
    "  movdqu 0x70(%rcx), %xmm7\n"
    "  movdqu 0x80(%rcx), %xmm8\n"
    "  movdqu 0x90(%rcx), %xmm9\n"
    "  movdqu 0xA0(%rcx), %xmm10\n"
    "  movdqu 0xB0(%rcx), %xmm11\n"
    "  movdqu 0xC0(%rcx), %xmm12\n"
    "  movdqu 0xD0(%rcx), %xmm13\n"
    "  movdqu 0xE0(%rcx), %xmm14\n"
    "  movdqu 0xF0(%rcx), %xmm15\n"
    "  mov 0x10(%rcx), %rsp\n"
    "  jmp *0x50(%rcx)\n");
int crt__setjmp(void *buf, void *frame);
void crt_longjmp(void *buf, int v);
#endif

/* ==== export table ============================================================================== */
#define X(n) { #n, (void *)crt_##n }
#define A(name, fn) { name, (void *)fn }
const export_t ucrt_exports[] = {
    /* exit */
    X(_initialize_onexit_table), X(_register_onexit_function), X(_execute_onexit_table), X(__dllonexit),
    X(_crt_atexit), X(_crt_at_quick_exit), X(quick_exit), X(_seh_filter_exe), A("_seh_filter_dll", crt__seh_filter_exe),
    /* runtime state */
    X(__p__pgmptr), X(__p__wpgmptr), X(_get_pgmptr), X(_get_wpgmptr), X(_set_errno), X(_get_errno), X(__doserrno),
    X(_get_doserrno), X(_set_doserrno), X(__threadid), X(__threadhandle), X(_getpid), A("getpid", crt__getpid),
    X(_set_new_handler), X(_query_new_handler), X(_callnewh), X(_set_new_mode), X(_query_new_mode),
    X(_invalid_parameter), X(_invoke_watson), X(_assert), X(_wassert), X(_set_invalid_parameter_handler), X(_get_invalid_parameter_handler),
    X(_set_thread_local_invalid_parameter_handler), A("_get_thread_local_invalid_parameter_handler", crt__get_invalid_parameter_handler),
    X(_set_abort_behavior), X(_set_error_mode), X(_get_narrow_winmain_command_line), X(_get_wide_winmain_command_line),
    X(_controlfp_s), X(_clearfp), X(_statusfp), X(fegetround),
    /* numbers */
    X(strtol), X(strtoul), X(strtoll), X(strtoull), A("_strtoi64", crt_strtoll), A("_strtoui64", crt_strtoull),
    A("strtoimax", crt_strtoll), A("strtoumax", crt_strtoull), A("_strtol_l", crt_strtol), A("_strtoul_l", crt_strtoul),
    A("_strtoi64_l", crt_strtoll), A("_strtoui64_l", crt_strtoull), X(atoi), A("atol", crt_atoi), X(atoll),
    A("_atoi64", crt_atoll), A("_atol_l", crt_atoi), A("_atoi_l", crt_atoi),
    X(strtod), X(strtof), A("strtold", crt_strtod), X(atof), X(_strtod_l), A("_atof_l", crt__strtod_l), X(_atodbl),
    X(wcstol), X(wcstoul), X(wcstoll), X(wcstoull), A("_wcstoi64", crt_wcstoll), A("_wcstoui64", crt_wcstoull),
    X(wcstod), X(wcstof), A("wcstold", crt_wcstod), X(_wtoi), A("_wtol", crt__wtoi), X(_wtoi64), A("_wtoll", crt__wtoi64), X(_wtof),
    X(_itoa), A("itoa", crt__itoa), A("_ltoa", crt__itoa), X(_ultoa), X(_i64toa), X(_ui64toa), X(_itoa_s),
    A("_ltoa_s", crt__itoa_s), X(_i64toa_s), X(_ui64toa_s), X(_itow), A("_ltow", crt__itow), X(_ultow), X(_i64tow),
    X(_ui64tow), X(_itow_s),
    /* printf */
    X(__stdio_common_vfprintf), X(__stdio_common_vsprintf), X(__stdio_common_vsprintf_s), X(__stdio_common_vsnprintf_s),
    X(__stdio_common_vfwprintf), X(__stdio_common_vswprintf), X(__stdio_common_vswprintf_p), X(__stdio_common_vswprintf_s), X(__stdio_common_vsnwprintf_s),
    A("__stdio_common_vfprintf_s", crt___stdio_common_vfprintf), A("__stdio_common_vfprintf_p", crt___stdio_common_vfprintf),
    A("__stdio_common_vfwprintf_s", crt___stdio_common_vfwprintf), A("__stdio_common_vsprintf_p", crt___stdio_common_vsprintf),
    A("vswprintf", crt_vswprintf_c99), A("_vswprintf", crt_vswprintf_ms), X(_vsnwprintf), X(swprintf), A("_swprintf", crt_swprintf),
    X(_snwprintf), A("_swprintf_c", crt__swprintf_c99), A("_vswprintf_c", crt_vswprintf_c99), X(vfwprintf), X(vwprintf),
    X(wprintf), X(fwprintf), X(_vscwprintf), X(_scwprintf), X(vsprintf_s), X(sprintf_s), X(_vsnprintf_s), X(_snprintf_s),
    X(vswprintf_s), X(swprintf_s), X(vfprintf_s), X(fprintf_s), X(printf_s), X(vprintf_s), X(fputws), X(_putws), X(fputwc),
    A("putwc", crt_fputwc), X(putwchar), A("perror", crt_perror_),
    /* scanf */
    X(__stdio_common_vsscanf), X(__stdio_common_vswscanf), X(__stdio_common_vfscanf), X(__stdio_common_vfwscanf),
    X(vsscanf), X(sscanf), X(scanf), X(vscanf), X(fscanf), X(vfscanf), X(swscanf), A("sscanf_s", crt_sscanf),
    A("scanf_s", crt_scanf), A("fscanf_s", crt_fscanf), A("swscanf_s", crt_swscanf),
    /* strings */
    X(wcsncpy), X(wcsncat), X(_wcsicmp), X(_wcsnicmp), A("wcsicmp", crt__wcsicmp), A("_wcsicoll", crt__wcsicmp),
    X(wcsrchr), X(wcsstr), X(wcsspn), X(wcscspn), X(wcspbrk), X(wcsnlen), X(_wcsdup), A("wcsdup", crt__wcsdup),
    X(_wcslwr), X(_wcsupr), X(_strlwr), X(_strupr), A("strlwr", crt__strlwr), A("strupr", crt__strupr), X(_strrev),
    X(_wcsrev), X(wcstok), A("_wcstok", crt_wcstok_ms), X(strtok_s), A("strtok_r", crt_strtok_s), X(wmemcpy), X(wmemmove),
    X(wmemset), X(wmemcmp), X(wmemchr), X(wcscoll), X(strcoll), X(strxfrm), X(wcsxfrm), X(_stricoll), A("_strcoll_l", crt_strcoll),
    X(towlower), X(towupper), X(iswalpha), X(iswdigit), X(iswalnum), X(iswspace), X(iswupper), X(iswlower), X(iswxdigit),
    X(iswpunct), X(iswprint), X(iswgraph), X(iswcntrl), X(iswblank), X(isblank), X(iswctype), A("is_wctype", crt_iswctype),
    X(strcpy_s), X(strcat_s), X(strncpy_s), X(strncat_s), X(wcscpy_s), X(wcscat_s), X(wcsncpy_s), X(wcsncat_s),
    X(memcpy_s), X(memmove_s), X(strnlen_s), A("wcsnlen_s", crt_wcsnlen), X(strerror_s), X(_wcserror),
    X(mbstowcs), X(wcstombs), X(mbstowcs_s), X(wcstombs_s), X(mbtowc), X(wctomb), X(mblen), X(mbrtowc), X(wcrtomb),
    X(mbrlen), X(mbsinit), X(btowc), X(wctob), X(mbsrtowcs), X(wcsrtombs),
    /* environment */
    X(_wgetenv), X(getenv_s), X(_wgetenv_s), X(_dupenv_s), X(_wdupenv_s), X(_putenv), X(_putenv_s), X(_wputenv), A("putenv", crt__putenv),
    /* heap */
    X(_recalloc), X(_expand), X(_aligned_offset_malloc), A("_aligned_malloc", crt__aligned_malloc2),
    A("_aligned_free", crt__aligned_free2), X(_aligned_realloc), X(_aligned_msize),
    /* sorting, arithmetic */
    X(qsort), X(qsort_s), X(_lfind), X(bsearch_s), X(div), A("ldiv", crt_div), X(lldiv), A("imaxdiv", crt_lldiv), X(rand_s),
    X(_rotl), X(_rotr), X(_rotl64), X(_rotr64), X(_byteswap_ushort), X(_byteswap_ulong), X(_byteswap_uint64),
    /* time */
    X(_tzset), A("tzset", crt__tzset), X(__daylight), X(__timezone), X(__tzname), X(__dstbias), X(_get_timezone),
    X(_get_daylight), X(_get_dstbias), X(_get_tzname), A("_daylight", &tz_daylight), A("_timezone", &tz_timezone),
    A("_tzname", tz_strs), X(_gmtime64), A("gmtime", ON64(crt__gmtime64, crt__gmtime32)), X(_gmtime32), X(_gmtime64_s), X(_gmtime32_s),
    X(_localtime64), A("localtime", ON64(crt__localtime64, crt__localtime32)), X(_localtime32),
    X(_localtime64_s), X(_localtime32_s), X(_mktime64), A("mktime", ON64(crt__mktime64, crt__mktime32)),
    X(_mktime32), X(_mkgmtime64), A("_mkgmtime", ON64(crt__mkgmtime64, crt__mkgmtime32)), X(_mkgmtime32),
    X(_time64), A("time", ON64(crt__time64, crt__time32)), X(_time32), X(_difftime64), A("difftime", ON64(crt__difftime64, crt__difftime32)), X(_difftime32),
    X(asctime), X(asctime_s), X(_ctime64), A("ctime", ON64(crt__ctime64, crt__ctime32)), X(_ctime32), X(_ctime64_s), X(strftime),
    X(_strftime_l), X(wcsftime), X(clock),
    /* math */
    X(exp), X(exp2), X(log), X(log2), X(log10), X(log1p), X(expm1), X(pow), X(sqrt), X(cbrt), X(sin), X(cos), X(tan),
    X(atan2), X(atan), X(asin), X(acos), X(sinh), X(cosh), X(tanh), X(asinh), X(acosh), X(atanh), X(fmod),
    X(remainder), X(hypot), X(trunc), X(floor), X(ceil), X(round), X(rint), A("nearbyint", crt_rint), X(lround),
    X(llround), X(lrint), X(llrint), X(fabs), X(copysign), X(_chgsign), X(modf), X(ldexp), X(frexp), X(scalbn),
    A("scalbln", crt_scalbn), X(logb), X(ilogb), X(fmin), X(fmax), X(fdim), X(fma), X(nan), X(nextafter),
    A("nexttoward", crt_nextafter), X(erf), X(erfc), X(tgamma), X(lgamma), X(_isnan), X(_finite), X(_fpclass), X(_dclass),
    X(_fdclass), X(_dtest), X(_fdtest), X(_dsign), X(_fdsign), X(_copysign), X(_hypot), X(_logb), X(_nextafter), X(_scalb),
    X(sinf), X(cosf), X(tanf), X(asinf), X(acosf), X(atanf), X(sinhf), X(coshf), X(tanhf), X(expf), X(exp2f), X(logf),
    X(log2f), X(log10f), X(sqrtf), X(cbrtf), X(floorf), X(ceilf), X(truncf), X(roundf), X(rintf), X(fabsf), X(log1pf),
    X(expm1f), X(asinhf), X(acoshf), X(atanhf), X(erff), X(erfcf), X(tgammaf), X(lgammaf), X(atan2f), X(powf),
    X(fmodf), X(hypotf), X(copysignf), X(fminf), X(fmaxf), X(remainderf), X(fdimf), X(ldexpf), X(frexpf), X(modff),
    X(lroundf), X(nanf), X(fmaf), A("_hypotf", crt_hypotf), A("_copysignf", crt_copysignf),
    /* setjmp */
#ifndef __i386__                                          /* (i386.c) */
    A("_setjmp", crt__setjmp), A("_setjmpex", crt__setjmp), A("setjmp", crt__setjmp), A("__intrinsic_setjmp", crt__setjmp), A("__intrinsic_setjmpex", crt__setjmp), A("longjmp", crt_longjmp),
#endif
    
    { NULL, NULL }
};
#include "ucrtmath.h"
