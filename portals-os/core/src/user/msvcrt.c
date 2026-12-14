/*
 * msvcrt.c - the built-in C runtime (msvcrt.dll, and the same functions
 * under the ucrtbase / api-ms-win-crt-* names that newer programs import).
 *
 * Programs built by mingw-w64 bring most of their C library with them and
 * import only a core set from msvcrt: startup helpers (__getmainargs,
 * _initterm, _onexit ...), stdio streams, the heap and string functions.
 * Functions are named crt_<name> here and listed under their real name in
 * the export table at the bottom.
 */
#include "user.h"
#include "crtfile.h"                            /* files other than the console: crtfile.c */

#define EOF (-1)
#define EBADF 9
#define ENOMEM 12
#define EINVAL 22
#define ENOENT 2
#define ERANGE 34
#define EAGAIN_ 11

/* ---- data the runtime exports ------------------------------------------ */
typedef struct { char *ptr; int cnt; char *base; int flag; int file; int charbuf; int bufsiz; char *tmpfname; } FILE_;
static FILE_ iob[3];                            /* stdin, stdout, stderr (48 bytes each, like msvcrt) */
static int crt_commode, crt_fmode, crt_argc, crt_mb_cur_max = 1;
static char **crt_argv;
static wchar **crt_wargv;
static char *crt_env0[] = { NULL };
static wchar *crt_wenv0[] = { NULL };
static char **crt_env = crt_env0;
static wchar **crt_wenv = crt_wenv0;
static char **crt_initenv = crt_env0, **crt_environ = crt_env0;
static wchar **crt_winitenv = crt_wenv0, **crt_wenviron = crt_wenv0;
static char *crt_acmdln;
static wchar *crt_wcmdln;
static unsigned short ctype_table[257];
static unsigned short *crt_pctype = ctype_table + 1;
static int lc_handle[6];

/* Build the character class table used by isalpha() and friends. */
static void ctype_init(void)
{
    for (int c = 0; c < 256; c++) {
        unsigned short m = 0;
        if (c >= 'A' && c <= 'Z') m |= 0x101;                    /* _UPPER | _ALPHA */
        if (c >= 'a' && c <= 'z') m |= 0x102;                    /* _LOWER | _ALPHA */
        if (c >= '0' && c <= '9') m |= 0x004;                    /* _DIGIT */
        if ((c >= 9 && c <= 13) || c == ' ') m |= 0x008;         /* _SPACE */
        if (c == ' ' || c == '\t') m |= 0x040;                   /* _BLANK */
        if (c < 32 || c == 127) m |= 0x020;                      /* _CONTROL */
        if (c > 32 && c < 127 && !(m & 0x107)) m |= 0x010;       /* _PUNCT */
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) m |= 0x080;  /* _HEX */
        ctype_table[c + 1] = m;
    }
}

const char *env_strings(void);
const char *env_get(const char *name);

/* environ / _wenviron: arrays built from the process environment */
static void env_arrays(void)
{
    const char *e = env_strings();
    int n = 0;
    for (const char *q = e; *q; q += strlen(q) + 1) n++;
    char **a = proc_alloc((size_t)(n + 1) * sizeof(char *));
    wchar **w = proc_alloc((size_t)(n + 1) * sizeof(wchar *));
    if (!a || !w) return;
    int i = 0;
    for (const char *q = e; *q && i < n; q += strlen(q) + 1, i++) {
        size_t l = strlen(q);
        a[i] = proc_alloc(l + 1);
        w[i] = proc_alloc((l + 1) * 2);
        if (!a[i] || !w[i]) break;
        memcpy(a[i], q, l + 1);
        size_t k = utf8_to_utf16(q, l, w[i], l + 1);
        w[i][k] = 0;
    }
    a[i] = NULL; w[i] = NULL;
    crt_env = crt_initenv = crt_environ = a;
    crt_wenv = crt_winitenv = crt_wenviron = w;
}

void crt_init(void)
{
    memset(iob, 0, sizeof iob);
    for (int i = 0; i < 3; i++) { iob[i].file = i; iob[i].flag = i ? 2 : 1; }   /* _IOWRT / _IOREAD */
    crt_commode = crt_fmode = 0;
    crt_argc = cur->argc;
    crt_argv = cur->argv;
    crt_wargv = cur->wargv;
    crt_acmdln = cur->cmdline;
    crt_wcmdln = cur->cmdlineW;
    env_arrays();
    ctype_init();
    crtf_init();
}

static int *WINAPI crt__errno(void) { return &TEB_ERRNO(teb()); }
static void set_errno(int e) { TEB_ERRNO(teb()) = e; }
static char *WINAPI crt_getenv(const char *n) { return (char *)env_get(n); }

/* msvcrt's internal locks (_lock/_unlock): recursive, one per number */
static struct { ulock_t l; u32 owner; int depth; } crt_locks[40];
static void WINAPI crt__lock(int n)
{
    if (n < 0 || n >= 40) return;
    u32 me = current_tid_u();
    if (crt_locks[n].owner == me) { crt_locks[n].depth++; return; }
    ulock(&crt_locks[n].l);
    crt_locks[n].owner = me;
    crt_locks[n].depth = 1;
}
static void WINAPI crt__unlock(int n)
{
    if (n < 0 || n >= 40 || crt_locks[n].owner != current_tid_u()) return;
    if (--crt_locks[n].depth == 0) { crt_locks[n].owner = 0; uunlock(&crt_locks[n].l); }
}

/* threads the C runtime way */
typedef u32 (WINAPI *thread_fn)(void *);
void WINAPI thread_exit_current(u32 code);
static u64 WINAPI crt__beginthreadex(void *sec, unsigned stack, thread_fn fn, void *arg, unsigned flags, unsigned *tid)
{
    (void)sec;
    u32 t = 0;
    u64 h = sys_create_thread((u64)fn, (u64)arg, stack, flags, &t);
    if (!h) { set_errno(EAGAIN_); return 0; }
    if (tid) *tid = t;
    return h;
}
static void WINAPI crt__endthreadex(unsigned code) { thread_exit_current(code); }
typedef void (WINAPI *thread_fn0)(void *);
static u64 WINAPI crt__beginthread(thread_fn0 fn, unsigned stack, void *arg)
{
    u64 h = sys_create_thread((u64)fn, (u64)arg, stack, 0, NULL);
    if (!h) { set_errno(EAGAIN_); return ~0ull; }
    return h;
}
static void WINAPI crt__endthread(void) { thread_exit_current(0); }

/* ---- startup and exit --------------------------------------------------- */
static int WINAPI crt___getmainargs(int *argc, char ***argv, char ***env, int wild, void *si)
{
    (void)wild; (void)si;
    *argc = crt_argc; *argv = crt_argv; *env = crt_env;
    return 0;
}
static int WINAPI crt___wgetmainargs(int *argc, wchar ***argv, wchar ***env, int wild, void *si)
{
    (void)wild; (void)si;
    *argc = crt_argc; *argv = crt_wargv; *env = crt_wenv;
    return 0;
}
static void WINAPI crt___set_app_type(int t) { (void)t; }
static void WINAPI crt___setusermatherr(void *f) { (void)f; }
static int  *WINAPI crt___p___argc(void) { return &crt_argc; }
static char ***WINAPI crt___p___argv(void) { return &crt_argv; }
static wchar ***WINAPI crt___p___wargv(void) { return &crt_wargv; }
static char ***WINAPI crt___p__environ(void) { return &crt_environ; }
static wchar ***WINAPI crt___p__wenviron(void) { return &crt_wenviron; }
static int  *WINAPI crt___p__fmode(void) { return &crt_fmode; }
static int  *WINAPI crt___p__commode(void) { return &crt_commode; }
static char **WINAPI crt___p__acmdln(void) { return &crt_acmdln; }
static wchar **WINAPI crt___p__wcmdln(void) { return &crt_wcmdln; }
static int WINAPI crt_zero(void) { return 0; }                      /* many "configure" calls */
static int WINAPI crt_zero1(int a) { (void)a; return 0; }
static char **WINAPI crt__get_initial_narrow_environment(void) { return crt_env; }
static wchar **WINAPI crt__get_initial_wide_environment(void) { return crt_wenv; }
static void *WINAPI crt_null1(void *a) { (void)a; return NULL; }
static void WINAPI crt_noop1(void *a) { (void)a; }

typedef void (WINAPI *vfn)(void);
typedef int (WINAPI *ifn)(void);
static void WINAPI crt__initterm(vfn *a, vfn *b) { for (; a < b; a++) if (*a) (*a)(); }
static int WINAPI crt__initterm_e(ifn *a, ifn *b)
{
    for (; a < b; a++) if (*a) { int r = (*a)(); if (r) return r; }
    return 0;
}

static onexit_fn WINAPI crt__onexit(onexit_fn f)
{
    crt__lock(8);
    onexit_fn r = NULL;
    if (cur->n_onexit < MAX_ONEXIT) { cur->onexit[cur->n_onexit++] = f; r = f; }
    crt__unlock(8);
    return r;
}
static int WINAPI crt_atexit(onexit_fn f) { return crt__onexit(f) ? 0 : -1; }
static onexit_fn WINAPI crt___dllonexit(onexit_fn f, void *b, void *e) { (void)b; (void)e; return crt__onexit(f); }
static int WINAPI crt__register_onexit_function(void *t, onexit_fn f) { (void)t; return crt_atexit(f); }

static void WINAPI crt_exit(int code) { proc_exit(code); }
static void WINAPI crt__exit(int code) { cur->exiting = 1; proc_exit(code); }
static void WINAPI crt__cexit(void)
{
    if (!cur->exiting) { cur->exiting = 1; while (cur->n_onexit > 0) cur->onexit[--cur->n_onexit](); }
    proc_flush_stdout();
}
static void WINAPI crt__c_exit(void) { proc_flush_stdout(); }
static void WINAPI crt_abort(void)
{
    proc_flush_stdout();
    con_puts("\nabnormal program termination\n");
    cur->exiting = 1;
    proc_exit(3);
}
static void WINAPI crt__amsg_exit(int n)
{
    proc_flush_stdout();
    kprintf("\nruntime error R60%02d\n", n);
    cur->exiting = 1;
    proc_exit(255);
}
static void WINAPI crt__invalid_parameter_noinfo(void) { crt_abort(); }
static void *WINAPI crt_signal(int sig, void *h) { (void)sig; (void)h; return NULL; }   /* SIG_DFL */
static int WINAPI crt_raise(int sig) { if (sig == 22) crt_abort(); return 0; }
int WINAPI __C_specific_handler(void *rec, u64 frame, void *ctx, void *disp);
static unsigned WINAPI crt__controlfp(unsigned n, unsigned m) { (void)n; (void)m; return 0x9001F; }
static void WINAPI crt__fpreset(void) { }

/* ---- locale (only "C") -------------------------------------------------- */
static struct {
    char *s[10]; char c[8]; wchar *w[8];
} lconv_c = {
    { ".", "", "", "", "", "", "", "", "", "" },
    { 127, 127, 127, 127, 127, 127, 127, 127 },
    { (wchar *)L".", (wchar *)L"", (wchar *)L"", (wchar *)L"", (wchar *)L"", (wchar *)L"", (wchar *)L"", (wchar *)L"" }
};
static void *WINAPI crt_localeconv(void) { return &lconv_c; }
static char *WINAPI crt_setlocale(int cat, const char *l) { (void)cat; (void)l; return "C"; }
static unsigned WINAPI crt____lc_codepage_func(void) { return 0; }      /* 0 = plain "C" locale */
static int WINAPI crt____mb_cur_max_func(void) { return 1; }
static int *WINAPI crt____lc_handle_func(void) { return lc_handle; }
static unsigned short *WINAPI crt___pctype_func(void) { return crt_pctype; }
static int WINAPI crt__isctype(int c, int m) { return (c >= -1 && c < 256) ? (ctype_table[c + 1] & m) : 0; }

/* ---- heap --------------------------------------------------------------- */
static void *WINAPI crt_malloc(size_t n) { void *p = proc_alloc(n ? n : 1); if (!p) set_errno(ENOMEM); return p; }
static void  WINAPI crt_free(void *p) { proc_free(p); }
static void *WINAPI crt_realloc(void *p, size_t n) { return proc_realloc(p, n); }
static size_t WINAPI crt__msize(void *p) { return proc_size(p); }
static void *WINAPI crt_calloc(size_t a, size_t b)
{
    if (b && a > (size_t)-1 / b) { set_errno(ENOMEM); return NULL; }
    void *p = crt_malloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}
static void *WINAPI crt__aligned_malloc(size_t n, size_t al)
{
    if (al < 16) al = 16;
    u8 *raw = proc_alloc(n + al + 8);
    if (!raw) return NULL;
    u8 *p = (u8 *)(((uintptr_t)raw + 8 + al - 1) & ~(uintptr_t)(al - 1));
    ((void **)p)[-1] = raw;
    return p;
}
static void WINAPI crt__aligned_free(void *p) { if (p) proc_free(((void **)p)[-1]); }

/* ---- streams ------------------------------------------------------------ */
static int fd_of(FILE_ *f) { return (f >= iob && f < iob + 3) ? (int)(f - iob) : -1; }
static void *WINAPI crt___iob_func(void) { return iob; }
static void *WINAPI crt___acrt_iob_func(unsigned i) { return i < 3 ? &iob[i] : NULL; }

typedef struct { int fd; char b[128]; int n; } outsink;
static void sink_out(void *ctx, char c)
{
    outsink *o = ctx;
    o->b[o->n++] = c;
    if (o->n == (int)sizeof o->b) { proc_write(o->fd, o->b, o->n); o->n = 0; }
}

/* exp3: 1 for the classic msvcrt.dll functions (3-digit exponents), 0 for ucrt */
static int stream_vprintf(FILE_ *f, const char *fmt, va_list ap, int exp3)
{
    int fd = fd_of(f);
    if (fd < 0 && crtf_is(f)) return crtf_vfprintf(f, fmt, ap, exp3);
    if (fd < 1) { set_errno(EBADF); return -1; }
    outsink o; o.fd = fd; o.n = 0;
    fmt_exp_digits = exp3 ? 3 : 2;
    int r = fmt_vformat(sink_out, &o, fmt, ap);
    fmt_exp_digits = 2;
    if (o.n) proc_write(fd, o.b, o.n);
    return r;
}

static int vsn(char *b, size_t n, const char *fmt, va_list ap, int exp3)
{
    fmt_exp_digits = exp3 ? 3 : 2;
    int r = fmt_vsnprintf(b, n, fmt, ap);
    fmt_exp_digits = 2;
    return r;
}

static int WINAPI crt_vfprintf(FILE_ *f, const char *fmt, va_list ap) { return stream_vprintf(f, fmt, ap, 1); }
static int WINAPI crt_vprintf(const char *fmt, va_list ap) { return stream_vprintf(&iob[1], fmt, ap, 1); }
static int WINAPI crt_fprintf(FILE_ *f, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = stream_vprintf(f, fmt, ap, 1); va_end(ap); return r;
}
static int WINAPI crt_printf(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = stream_vprintf(&iob[1], fmt, ap, 1); va_end(ap); return r;
}

static int WINAPI crt_vsprintf(char *b, const char *fmt, va_list ap) { return vsn(b, (size_t)1 << 30, fmt, ap, 1); }
static int WINAPI crt_vsnprintf(char *b, size_t n, const char *fmt, va_list ap) { return vsn(b, n, fmt, ap, 1); }
/* Microsoft's _vsnprintf: -1 when the text does not fit */
static int WINAPI crt__vsnprintf(char *b, size_t n, const char *fmt, va_list ap)
{
    int r = vsn(b, n, fmt, ap, 1);
    return r >= (int)n ? -1 : r;
}
static int WINAPI crt__vscprintf(const char *fmt, va_list ap) { char c; return vsn(&c, 0, fmt, ap, 1); }
static int WINAPI crt_sprintf(char *b, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = crt_vsprintf(b, fmt, ap); va_end(ap); return r;
}
static int WINAPI crt_snprintf(char *b, size_t n, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = vsn(b, n, fmt, ap, 1); va_end(ap); return r;
}
static int WINAPI crt__snprintf(char *b, size_t n, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = crt__vsnprintf(b, n, fmt, ap); va_end(ap); return r;
}
static int WINAPI crt__scprintf(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = crt__vscprintf(fmt, ap); va_end(ap); return r;
}

/* ucrt: every printf variant funnels into these two */
static int WINAPI crt___stdio_common_vfprintf(u64 opt, FILE_ *f, const char *fmt, void *loc, va_list ap)
{
    (void)opt; (void)loc;
    return stream_vprintf(f, fmt, ap, 0);
}
static int WINAPI crt___stdio_common_vsprintf(u64 opt, char *b, size_t n, const char *fmt, void *loc, va_list ap)
{
    (void)loc;
    int r = vsn(b, b ? n : 0, fmt, ap, 0);
    if (opt & 2) return r;              /* _CRT_INTERNAL_PRINTF_STANDARD_SNPRINTF_BEHAVIOR */
    return (b && r >= (int)n) ? -1 : r;
}

static size_t WINAPI crt_fwrite(const void *p, size_t sz, size_t n, FILE_ *f)
{
    int fd = fd_of(f);
    if (fd < 0 && crtf_is(f)) return crtf_fwrite(p, sz, n, f);
    if (fd < 1) { set_errno(EBADF); return 0; }
    proc_write(fd, p, sz * n);
    return n;
}
static int WINAPI crt_fputc(int c, FILE_ *f)
{
    char ch = (char)c;
    return crt_fwrite(&ch, 1, 1, f) ? (u8)c : EOF;
}
static int WINAPI crt_putchar(int c) { return crt_fputc(c, &iob[1]); }
static int WINAPI crt_fputs(const char *s, FILE_ *f) { return crt_fwrite(s, 1, strlen(s), f) || !*s ? 0 : EOF; }
static int WINAPI crt_puts(const char *s) { proc_write(1, s, strlen(s)); proc_write(1, "\n", 1); return 0; }
static int WINAPI crt_fflush(FILE_ *f)
{
    if (f && fd_of(f) < 0) return crtf_fflush(f);
    if (!f) crtf_flushall();
    proc_flush_stdout();
    return 0;
}
static int WINAPI crt__flushall(void) { crtf_flushall(); proc_flush_stdout(); return 0; }
static int WINAPI crt__fileno(FILE_ *f) { return fd_of(f) >= 0 ? fd_of(f) : crtf_is(f) ? f->file : -1; }
static int WINAPI crt__isatty(int fd) { return fd >= 0 && fd < 3; }
static int WINAPI crt__ismbblead(unsigned c) { (void)c; return 0; }      /* single-byte code page: never a lead byte */
static int WINAPI crt__ismbbtrail(unsigned c) { (void)c; return 0; }
static int WINAPI crt__setmode(int fd, int m) { (void)fd; (void)m; return 0x4000; }   /* was _O_TEXT */
static int WINAPI crt_setvbuf(FILE_ *f, char *b, int m, size_t n) { return fd_of(f) < 0 ? crtf_setvbuf(f, b, m, n) : 0; }
static void WINAPI crt_setbuf(FILE_ *f, char *b) { if (fd_of(f) < 0) crtf_setvbuf(f, b, b ? 0 : 4, 512); }
static void *WINAPI crt__get_osfhandle(int fd) { return fd >= 0 && fd < 3 ? (void *)(u64)(0x100 + 4 * fd) : crtf_get_osfhandle(fd); }
static void *WINAPI crt_fopen(const char *n, const char *m) { return crtf_fopen(n, m); }
static int WINAPI crt_fclose(FILE_ *f) { return fd_of(f) >= 0 ? 0 : crtf_fclose(f); }
static int WINAPI crt_ferror(FILE_ *f) { return fd_of(f) < 0 ? crtf_ferror(f) : 0; }
static int WINAPI crt_feof(FILE_ *f) { return fd_of(f) < 0 ? crtf_feof(f) : f == &iob[0] && (f->flag & 0x10); }

static int WINAPI crt__write(int fd, const void *b, unsigned n)
{
    if (fd > 2) return crtf_write(fd, b, n);
    if (fd != 1 && fd != 2) { set_errno(EBADF); return -1; }
    proc_write(fd, b, n);
    return (int)n;
}

/* stdin, text mode: "\r\n" from the console becomes "\n" */
static int WINAPI crt_fgetc(FILE_ *f)
{
    if (fd_of(f) < 0) return crtf_fgetc(f);
    if (f != &iob[0]) { set_errno(EBADF); return EOF; }
    char c;
    do {
        if (k32_read_stdin(&c, 1) != 1) { f->flag |= 0x10; return EOF; }   /* _IOEOF */
    } while (c == '\r');
    return (u8)c;
}
static int WINAPI crt_getchar(void) { return crt_fgetc(&iob[0]); }
static char *WINAPI crt_fgets(char *s, int n, FILE_ *f)
{
    int i = 0;
    while (i < n - 1) {
        int c = crt_fgetc(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (i == 0) return NULL;
    s[i] = 0;
    return s;
}
static int WINAPI crt__read(int fd, void *b, unsigned n)
{
    if (fd > 2) return crtf_read(fd, b, n);
    if (fd != 0) { set_errno(EBADF); return -1; }
    return k32_read_stdin(b, (int)n);
}

/* ---- strings and characters --------------------------------------------- */
static int WINAPI crt_isalpha(int c) { return crt__isctype(c, 0x103); }
static int WINAPI crt_isdigit(int c) { return crt__isctype(c, 0x4); }
static int WINAPI crt_isalnum(int c) { return crt__isctype(c, 0x107); }
static int WINAPI crt_isspace(int c) { return crt__isctype(c, 0x8); }
static int WINAPI crt_isupper(int c) { return crt__isctype(c, 0x1); }
static int WINAPI crt_islower(int c) { return crt__isctype(c, 0x2); }
static int WINAPI crt_isxdigit(int c) { return crt__isctype(c, 0x80); }
static int WINAPI crt_ispunct(int c) { return crt__isctype(c, 0x10); }
static int WINAPI crt_iscntrl(int c) { return crt__isctype(c, 0x20); }
static int WINAPI crt_isprint(int c) { return c >= 32 && c < 127; }
static int WINAPI crt_isgraph(int c) { return c > 32 && c < 127; }
static int WINAPI crt_tolower(int c) { return tolower_(c); }
static int WINAPI crt_toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

static int WINAPI crt__strnicmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int x = tolower_((u8)*a), y = tolower_((u8)*b);
        if (x != y) return x - y;
        if (!x) return 0;
    }
    return 0;
}
static char *WINAPI crt_strncat(char *d, const char *s, size_t n)
{
    char *e = d + strlen(d);
    while (n-- && *s) *e++ = *s++;
    *e = 0;
    return d;
}
static size_t WINAPI crt_strnlen(const char *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
static void *WINAPI crt_memchr(const void *s, int c, size_t n)
{
    const u8 *p = s;
    for (; n; n--, p++) if (*p == (u8)c) return (void *)p;
    return NULL;
}
static char *WINAPI crt__strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = crt_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}
static size_t WINAPI crt_strspn(const char *s, const char *a) { size_t n = 0; while (s[n] && strchr(a, s[n])) n++; return n; }
static size_t WINAPI crt_strcspn(const char *s, const char *a) { size_t n = 0; while (s[n] && !strchr(a, s[n])) n++; return n; }
static char *WINAPI crt_strpbrk(const char *s, const char *a) { s += crt_strcspn(s, a); return *s ? (char *)s : NULL; }
static char *WINAPI crt_strtok(char *s, const char *d)
{
    char **save = &TEB_STRTOK(teb());
    if (!s) s = *save;
    if (!s) return NULL;
    s += crt_strspn(s, d);
    if (!*s) { *save = NULL; return NULL; }
    char *e = s + crt_strcspn(s, d);
    if (*e) { *e = 0; *save = e + 1; } else *save = NULL;
    return s;
}
static const char *err_names[] = {
    "No error", "Operation not permitted", "No such file or directory", "No such process",
    "Interrupted function call", "Input/output error", "No such device or address", "Arg list too long",
    "Exec format error", "Bad file descriptor", "No child processes", "Resource temporarily unavailable",
    "Not enough space", "Permission denied", "Bad address" };
static char *WINAPI crt_strerror(int e) { return (char *)(e >= 0 && e < 15 ? err_names[e] : (e == EINVAL ? "Invalid argument" : e == ERANGE ? "Result too large" : "Unknown error")); }

static int WINAPI crt_atoi(const char *s) { return (int)strtol(s, NULL, 10); }
static long WINAPI crt_strtol(const char *s, char **e, int b) { return strtol(s, e, b); }
static unsigned long WINAPI crt_strtoul(const char *s, char **e, int b) { return (unsigned long)strtoull(s, e, b); }
static long long WINAPI crt_strtoll(const char *s, char **e, int b)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = *s == '-';
    if (neg) s++;
    long long v = (long long)strtoull(s, e, b);
    return neg ? -v : v;
}
static unsigned long long WINAPI crt_strtoull(const char *s, char **e, int b) { return strtoull(s, e, b); }
static long long WINAPI crt_atoll(const char *s) { return crt_strtoll(s, NULL, 10); }
static int WINAPI crt_abs(int v) { return v < 0 ? -v : v; }
static long long WINAPI crt_llabs(long long v) { return v < 0 ? -v : v; }

static double WINAPI crt_strtod(const char *s, char **end)
{
    const char *p = s;
    double v = 0, scale = 1;
    int neg = 0, digits = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); digits++; }
    if (*p == '.') { p++; while (*p >= '0' && *p <= '9') { scale /= 10; v += (*p++ - '0') * scale; digits++; } }
    if (digits && (*p == 'e' || *p == 'E')) {
        const char *q = p + 1;
        int eneg = 0, ex = 0;
        if (*q == '-' || *q == '+') eneg = *q++ == '-';
        if (*q >= '0' && *q <= '9') {
            while (*q >= '0' && *q <= '9') ex = ex * 10 + (*q++ - '0');
            while (ex-- > 0) v = eneg ? v / 10 : v * 10;
            p = q;
        }
    }
    if (end) *end = (char *)(digits ? p : s);
    return neg ? -v : v;
}
static double WINAPI crt_atof(const char *s) { return crt_strtod(s, NULL); }

/* wide strings */
static wchar *WINAPI crt_wcscpy(wchar *d, const wchar *s) { wchar *r = d; while ((*d++ = *s++)) ; return r; }
static wchar *WINAPI crt_wcscat(wchar *d, const wchar *s) { crt_wcscpy(d + wcslen(d), s); return d; }
static int WINAPI crt_wcscmp(const wchar *a, const wchar *b) { while (*a && *a == *b) { a++; b++; } return *a - *b; }
static int WINAPI crt_wcsncmp(const wchar *a, const wchar *b, size_t n)
{
    for (; n; n--, a++, b++) { if (*a != *b) return *a - *b; if (!*a) return 0; }
    return 0;
}
static wchar *WINAPI crt_wcschr(const wchar *s, wchar c) { for (;; s++) { if (*s == c) return (wchar *)s; if (!*s) return NULL; } }

/* ---- misc --------------------------------------------------------------- */
static unsigned rand_state = 1;
static void WINAPI crt_srand(unsigned s) { rand_state = s; }
static int WINAPI crt_rand(void) { rand_state = rand_state * 214013u + 2531011u; return (rand_state >> 16) & 0x7FFF; }

static long long WINAPI crt_time64(long long *t)
{
    long long v = (long long)((filetime_now() - 116444736000000000ull) / 10000000ull);
    if (t) *t = v;
    return v;
}
static long WINAPI crt_clock(void) { return (long)tick_ms(); }   /* CLOCKS_PER_SEC = 1000 */

typedef int (WINAPI *cmp_fn)(const void *, const void *);
static void WINAPI crt_qsort(void *base, size_t n, size_t sz, cmp_fn cmp)
{
    /* Shell sort: short, no recursion, fine for the sizes small programs use */
    u8 *b = base;
    for (size_t gap = n / 2; gap > 0; gap /= 2)
        for (size_t i = gap; i < n; i++)
            for (size_t j = i; j >= gap && cmp(b + (j - gap) * sz, b + j * sz) > 0; j -= gap)
                for (size_t k = 0; k < sz; k++) { u8 t = b[j * sz + k]; b[j * sz + k] = b[(j - gap) * sz + k]; b[(j - gap) * sz + k] = t; }
}
static void *WINAPI crt_bsearch(const void *key, const void *base, size_t n, size_t sz, cmp_fn cmp)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const u8 *e = (const u8 *)base + mid * sz;
        int c = cmp(key, e);
        if (c == 0) return (void *)e;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return NULL;
}

/* a little math (mingw-w64 brings most of libm itself) */
static double WINAPI crt_sqrt(double x) { return __builtin_sqrt(x); }
static double WINAPI crt_fabs(double x) { return x < 0 ? -x : x; }
static double WINAPI crt_floor(double x)
{
    if (x != x || x >= 4503599627370496.0 || x <= -4503599627370496.0) return x;
    double t = (double)(long long)x;
    return t > x ? t - 1 : t;
}
static double WINAPI crt_ceil(double x) { return -crt_floor(-x); }
static double WINAPI crt_fmod(double x, double y)
{
    if (y == 0) return 0.0 / 0.0;
    double q = x / y;
    q = q < 0 ? -crt_floor(-q) : crt_floor(q);
    return x - q * y;
}

/* ---- export table ------------------------------------------------------- */
#define X(n) { #n, (void *)crt_##n }
#define L(n) { #n, (void *)n }                /* straight from libc.c */
#define D(n, v) { n, (void *)&(v) }           /* data export */
const export_t msvcrt_exports[] = {
    { "__C_specific_handler", (void *)__C_specific_handler }, X(___lc_codepage_func), X(___lc_handle_func), X(___mb_cur_max_func),
    X(__acrt_iob_func), X(__dllonexit), X(__getmainargs), X(__iob_func), X(__p___argc), X(__p___argv),
    X(__p___wargv), X(__p__acmdln), X(__p__commode), X(__p__environ), X(__p__fmode), X(__p__wcmdln),
    X(__p__wenviron), X(__pctype_func), X(__set_app_type), X(__setusermatherr), X(__stdio_common_vfprintf),
    X(__stdio_common_vsprintf), X(__wgetmainargs), X(_aligned_free), X(_aligned_malloc), X(_amsg_exit),
    X(_c_exit), X(_cexit), X(_controlfp), X(_errno), X(_exit), X(_fileno), X(_flushall), X(_fpreset),
    X(_get_initial_narrow_environment), X(_get_initial_wide_environment), X(_get_osfhandle),
    X(_initterm), X(_initterm_e), X(_invalid_parameter_noinfo), X(_isatty), X(_ismbblead), X(_ismbbtrail), X(_isctype), X(_lock), X(_msize),
    X(_onexit), X(_read), X(getenv), X(_beginthreadex), X(_endthreadex), X(_beginthread), X(_endthread), X(_unlock), X(_register_onexit_function), X(_scprintf), X(_setmode), X(_snprintf), X(_strdup),
    X(_strnicmp), X(_vscprintf), X(_vsnprintf), X(_write), X(abort), X(abs), X(atexit), X(atof), X(atoi),
    X(atoll), X(bsearch), X(calloc), X(ceil), X(clock), X(exit), X(fabs), X(fclose), X(feof), X(ferror),
    X(fflush), X(fgetc), X(fgets), X(floor), X(fmod), X(fopen), X(fprintf), X(fputc), X(fputs), X(free),
    X(fwrite), X(getchar), X(isalnum), X(isalpha), X(iscntrl), X(isdigit), X(isgraph), X(islower),
    X(isprint), X(ispunct), X(isspace), X(isupper), X(isxdigit), X(llabs), X(localeconv), X(malloc),
    X(memchr), X(printf), X(putchar), X(puts), X(qsort), X(raise), X(rand), X(realloc), X(setbuf),
    X(setlocale), X(setvbuf), X(signal), X(snprintf), X(sprintf), X(sqrt), X(srand), X(strcspn),
    X(strerror), X(strncat), X(strnlen), X(strpbrk), X(strspn), X(strtod), X(strtok), X(strtol), X(strtoll),
    X(strtoul), X(strtoull), X(tolower), X(toupper), X(vfprintf), X(vprintf), X(vsnprintf), X(vsprintf),
    X(wcscat), X(wcschr), X(wcscmp), X(wcscpy), X(wcsncmp),
    L(memcmp), L(memcpy), L(memmove), L(memset), L(strcat), L(strchr), L(strcmp), L(strcpy), L(strlen),
    L(strncmp), L(strncpy), L(strrchr), L(strstr), L(wcslen),
    /* other names for the same functions */
    { "_lock_file", (void *)crt_noop1 }, { "_unlock_file", (void *)crt_noop1 },
    { "_stricmp", (void *)stricmp_ }, { "stricmp", (void *)stricmp_ }, { "_strcmpi", (void *)stricmp_ },
    { "strdup", (void *)crt__strdup }, { "strnicmp", (void *)crt__strnicmp },
    { "putc", (void *)crt_fputc }, { "getc", (void *)crt_fgetc }, { "fileno", (void *)crt__fileno },
    { "isatty", (void *)crt__isatty }, { "labs", (void *)crt_abs }, { "atol", (void *)crt_atoi },
    { "_atoi64", (void *)crt_atoll }, { "_strtoi64", (void *)crt_strtoll }, { "_strtoui64", (void *)crt_strtoull },
    { "time", (void *)crt_time64 }, { "_time64", (void *)crt_time64 }, { "terminate", (void *)crt_abort },
    { "_Exit", (void *)crt__exit }, { "quick_exit", (void *)crt__exit }, { "_crt_atexit", (void *)crt_atexit },
    { "_set_app_type", (void *)crt___set_app_type }, { "_setusermatherr", (void *)crt___setusermatherr },
    { "_configure_narrow_argv", (void *)crt_zero1 }, { "_configure_wide_argv", (void *)crt_zero1 },
    { "_initialize_narrow_environment", (void *)crt_zero }, { "_initialize_wide_environment", (void *)crt_zero },
    { "_initialize_onexit_table", (void *)crt_zero1 }, { "_execute_onexit_table", (void *)crt_zero1 },
    { "_set_fmode", (void *)crt_zero1 }, { "_set_new_mode", (void *)crt_zero1 },
    { "_configthreadlocale", (void *)crt_zero1 }, { "_seh_filter_exe", (void *)crt_zero },
    { "_set_invalid_parameter_handler", (void *)crt_null1 }, { "_register_thread_local_exe_atexit_callback", (void *)crt_null1 },
    { "_crt_at_quick_exit", (void *)crt_zero1 }, { "__p__pctype", (void *)crt___pctype_func },
    /* data */
    D("_commode", crt_commode), D("_fmode", crt_fmode), D("__initenv", crt_initenv), D("__winitenv", crt_winitenv),
    D("_environ", crt_environ), D("_wenviron", crt_wenviron), D("__argc", crt_argc), D("__argv", crt_argv),
    D("__wargv", crt_wargv), D("_acmdln", crt_acmdln), D("_wcmdln", crt_wcmdln), D("_iob", iob),
    D("__mb_cur_max", crt_mb_cur_max), D("_pctype", crt_pctype),
    { NULL, NULL }
};

/* ---- the built-in DLL registry ------------------------------------------ */
static const dll_t dlls[] = {
    { "kernel32.dll", kernel32_exports },
    { "msvcrt.dll",   msvcrt_exports },
    { "ntdll.dll",    ntdll_exports },
    { "ucrtbase.dll", msvcrt_exports },
};
/* More functions of the same DLLs, in other files; searched first. */
extern const export_t ldr_kernel32_exports[], k32x_exports[], ldr_ntdll_exports[], ntapi_exports[], ucrt_exports[];
static const export_t *const k32_tables[] = { ldr_kernel32_exports, k32x_exports, kernel32_exports, NULL };
static const export_t *const crt_tables[] = { ucrt_exports, msvcrt_exports, crtfile_exports, NULL };
static const export_t *const nt_tables[]  = { ldr_ntdll_exports, ntapi_exports, ntdll_exports, NULL };

/* The export tables of a built-in DLL, in search order (NULL-terminated):
 * its own, then those of every other USER_DLL with the same name (so a
 * file can add functions to kernel32.dll, ntdll.dll or user32.dll without
 * touching their tables: src/user/rsrc.c, advapi32.c, win32/gui/user/dialog.c...). */
static const dll_t *const *udll_first(void), *const *udll_last(void);
const export_t *const *dll_tables(const dll_t *d)
{
    static struct { const dll_t *d; const export_t *t[16]; } cache[64];
    static volatile int n_cache;
    static ulock_t lk;
    for (int i = 0; i < n_cache; i++) if (cache[i].d == d) return cache[i].t;
    ulock(&lk);
    int i = 0;
    while (i < n_cache && cache[i].d != d) i++;
    if (i == n_cache && i < 64) {
        const export_t *const *base = d == &dlls[0] ? k32_tables : (d == &dlls[1] || d == &dlls[3]) ? crt_tables :
                                      d == &dlls[2] ? nt_tables : NULL;
        int k = 0;
        if (base) for (; base[k] && k < 15; k++) cache[i].t[k] = base[k];
        else cache[i].t[k++] = d->exports;
        for (const dll_t *const *a = udll_first(); a < udll_last(); a++)
            if (*a && *a != d && k < 15 && !stricmp_((*a)->name, d->name)) cache[i].t[k++] = (*a)->exports;
        cache[i].t[k] = NULL;
        cache[i].d = d;
        __asm__ volatile("" ::: "memory");
        n_cache = i + 1;
    }
    uunlock(&lk);
    return i < 64 ? cache[i].t : k32_tables;
}
/* other user-mode DLLs (USER_DLL in user.h) are collected by the linker here */
__attribute__((used, section(".udll$a"))) static const dll_t *const udll_start = NULL;
__attribute__((used, section(".udll$z"))) static const dll_t *const udll_end = NULL;
static const dll_t *const *udll_first(void) { const dll_t *const *a = &udll_start + 1; __asm__("" : "+r"(a)); return a; }
static const dll_t *const *udll_last(void) { const dll_t *const *b = &udll_end; __asm__("" : "+r"(b)); return b; }

static int is_ours(const dll_t *d)
{
    if (d >= dlls && d < dlls + sizeof dlls / sizeof dlls[0]) return 1;
    const dll_t *const *a = &udll_start + 1, *const *b = &udll_end;
    __asm__("" : "+r"(a), "+r"(b));
    for (; a < b; a++) if (*a == d) return 1;
    return 0;
}

/* Map a DLL name from an import table to one of our tables. Newer programs
 * import the C runtime as ucrtbase.dll or api-ms-win-crt-*.dll and kernel
 * functions as kernelbase.dll or api-ms-win-core-*.dll. */
const dll_t *find_dll(const char *name)
{
    char n[64];
    int i = 0;
    for (; name[i] && i < 63; i++) n[i] = (char)tolower_((u8)name[i]);
    n[i] = 0;
    if (i < 4 || strcmp(n + i - 4, ".dll") != 0) { if (i < 59) strcat(n, ".dll"); }
    for (size_t k = 0; k < sizeof dlls / sizeof dlls[0]; k++)
        if (strcmp(n, dlls[k].name) == 0) return &dlls[k];
    const dll_t *const *a = &udll_start + 1, *const *b = &udll_end;
    __asm__("" : "+r"(a), "+r"(b));
    for (; a < b; a++) if (*a && stricmp_((*a)->name, n) == 0) return *a;
    if (strcmp(n, "kernelbase.dll") == 0 || strncmp(n, "api-ms-win-core-", 16) == 0) return &dlls[0];
    if (strncmp(n, "api-ms-win-crt-", 15) == 0) return &dlls[3];
    if (strncmp(n, "msvcr", 5) == 0) return &dlls[1];
    return NULL;
}

static void *lookup(const export_t *e, const char *name)
{
    for (; e->name; e++) if (strcmp(e->name, name) == 0) return e->addr;
    return NULL;
}

static void *lookup_all(const dll_t *d, const char *name)
{
    for (const export_t *const *t = dll_tables(d); *t; t++) { void *r = lookup(*t, name); if (r) return r; }
    return NULL;
}

void *find_export(const dll_t *dll, const char *name)
{
    if (!is_ours(dll)) return NULL;                     /* a handle given to GetProcAddress must be one of ours */
    void *r = lookup_all(dll, name);
    /* kernel32 forwards many functions to ntdll (and the other way round);
     * ntdll also has a C library (memcpy, strlen, _wcsicmp ...) */
    if (!r && dll == &dlls[0]) r = lookup_all(&dlls[2], name);
    if (!r && dll == &dlls[2]) r = lookup_all(&dlls[0], name);
    if (!r && dll == &dlls[2]) r = lookup_all(&dlls[1], name);
    return r;
}
