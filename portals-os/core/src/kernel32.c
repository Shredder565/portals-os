/*
 * kernel32.c - the built-in subset of the Windows kernel32 API (and a few
 * ntdll functions), plus the time sources they use.
 *
 * All functions use the Microsoft x64 calling convention (WINAPI). Names and
 * behaviour follow the Windows documentation; where Portals has no real
 * equivalent yet (files, threads, processes) the function fails the way
 * Windows does for a missing resource, rather than crashing.
 */
#include "core.h"

typedef int BOOL;
typedef u32 DWORD;
typedef void *HANDLE;
#define TRUE  1
#define FALSE 0

#define H_STDIN   ((HANDLE)0x100)
#define H_STDOUT  ((HANDLE)0x104)
#define H_STDERR  ((HANDLE)0x108)
#define H_HEAP    ((HANDLE)0x48454150)          /* "HEAP" */
#define INVALID_HANDLE ((HANDLE)~0ull)

#define ERROR_FILE_NOT_FOUND      2
#define ERROR_INVALID_HANDLE      6
#define ERROR_NOT_ENOUGH_MEMORY   8
#define ERROR_INVALID_PARAMETER   87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_MOD_NOT_FOUND       126
#define ERROR_PROC_NOT_FOUND      127
#define ERROR_ENVVAR_NOT_FOUND    203
#define ERROR_NOT_SUPPORTED       50

static void set_err(DWORD e) { if (cur) { cur->last_error = e; *(u32 *)(cur->teb + 0x68) = e; } }

/* ==== time ===============================================================
 * GetTickCount counts the 1000 Hz timer interrupts; QueryPerformanceCounter
 * reads the CPU time stamp counter, whose speed timer.c measured. */
static BOOL WINAPI QueryPerformanceCounter(long long *c) { *c = (long long)rdtsc_(); return TRUE; }
static BOOL WINAPI QueryPerformanceFrequency(long long *f) { *f = (long long)g_tsc_hz; return TRUE; }
static DWORD WINAPI GetTickCount(void) { return (DWORD)tick_ms(); }
static u64 WINAPI GetTickCount64(void) { return tick_ms(); }
static void WINAPI Sleep(DWORD ms) { proc_flush_stdout(); if (ms) sleep_ms(ms); }
static DWORD WINAPI SleepEx(DWORD ms, BOOL alertable) { (void)alertable; Sleep(ms); return 0; }
static void WINAPI GetSystemTimeAsFileTime(u64 *ft) { *ft = filetime_now(); }

typedef struct { u16 wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
static void WINAPI GetSystemTime(SYSTEMTIME *st)
{
    u64 ft = filetime_now();
    u64 ms = ft / 10000, days = ms / 86400000ull, rem = ms % 86400000ull;
    long long z = (long long)days - 134774 + 719468;          /* civil-from-days (1970 based) */
    long long era = z / 146097, doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    st->wYear = (u16)(yoe + era * 400 + (m <= 2));
    st->wMonth = (u16)m; st->wDay = (u16)d;
    st->wDayOfWeek = (u16)((days + 1) % 7);                    /* 1601-01-01 was a Monday */
    st->wHour = (u16)(rem / 3600000); st->wMinute = (u16)(rem / 60000 % 60);
    st->wSecond = (u16)(rem / 1000 % 60); st->wMilliseconds = (u16)(rem % 1000);
}

typedef struct { int Bias; wchar StdName[32]; SYSTEMTIME StdDate; int StdBias; wchar DayName[32]; SYSTEMTIME DayDate; int DayBias; } TZI;
static DWORD WINAPI GetTimeZoneInformation(TZI *tz) { memset(tz, 0, sizeof *tz); return 0; }

/* ==== console and standard handles ====================================== */
static HANDLE WINAPI GetStdHandle(DWORD n)
{
    switch ((int)n) { case -10: return H_STDIN; case -11: return H_STDOUT; case -12: return H_STDERR; }
    set_err(ERROR_INVALID_HANDLE);
    return INVALID_HANDLE;
}
static BOOL WINAPI SetStdHandle(DWORD n, HANDLE h) { (void)n; (void)h; return TRUE; }

static int out_fd(HANDLE h) { return h == H_STDOUT ? 1 : h == H_STDERR ? 2 : 0; }

static BOOL WINAPI WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *ovl)
{
    (void)ovl;
    int fd = out_fd(h);
    if (!fd) { set_err(ERROR_INVALID_HANDLE); if (written) *written = 0; return FALSE; }
    proc_write(fd, buf, n);
    if (written) *written = n;
    return TRUE;
}

static BOOL WINAPI WriteConsoleA(HANDLE h, const void *buf, DWORD n, DWORD *written, void *r)
{
    return WriteFile(h, buf, n, written, r);
}

static BOOL WINAPI WriteConsoleW(HANDLE h, const wchar *buf, DWORD n, DWORD *written, void *r)
{
    (void)r;
    int fd = out_fd(h);
    if (!fd) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    char tmp[256];
    for (DWORD i = 0; i < n; ) {
        DWORD chunk = n - i > 60 ? 60 : n - i;
        size_t k = utf16_to_utf8(buf + i, chunk, tmp, sizeof tmp);
        proc_write(fd, tmp, k);
        i += chunk;
    }
    if (written) *written = n;
    return TRUE;
}

/* Keyboard input, one line at a time, delivered as "text\r\n" like a console. */
static char inbuf[260];
static int in_len, in_pos;

static int fill_input(void)
{
    if (in_pos < in_len) return 1;
    proc_flush_stdout();
    int n = con_readline(inbuf, 256);
    if (n < 0) return 0;                       /* no keyboard: end of input */
    inbuf[n++] = '\r'; inbuf[n++] = '\n';
    in_len = n; in_pos = 0;
    return 1;
}

int k32_read_stdin(char *buf, int n)      /* used by msvcrt too */
{
    if (!fill_input()) return 0;
    int k = 0;
    while (k < n && in_pos < in_len) buf[k++] = inbuf[in_pos++];
    return k;
}

static BOOL WINAPI ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *ovl)
{
    (void)ovl;
    if (h != H_STDIN) { set_err(ERROR_INVALID_HANDLE); if (got) *got = 0; return FALSE; }
    int k = k32_read_stdin(buf, (int)n);
    if (got) *got = (DWORD)k;
    return TRUE;
}

static BOOL WINAPI ReadConsoleA(HANDLE h, void *buf, DWORD n, DWORD *got, void *ctl)
{
    return ReadFile(h, buf, n, got, ctl);
}

static BOOL WINAPI ReadConsoleW(HANDLE h, wchar *buf, DWORD n, DWORD *got, void *ctl)
{
    (void)ctl;
    if (h != H_STDIN) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    char tmp[260];
    int k = k32_read_stdin(tmp, n < 256 ? (int)n : 256);
    for (int i = 0; i < k; i++) buf[i] = (u8)tmp[i];
    if (got) *got = (DWORD)k;
    return TRUE;
}

static DWORD WINAPI GetFileType(HANDLE h)
{
    if (h == H_STDIN || h == H_STDOUT || h == H_STDERR) return 2;   /* FILE_TYPE_CHAR */
    set_err(ERROR_INVALID_HANDLE);
    return 0;
}
static BOOL WINAPI GetConsoleMode(HANDLE h, DWORD *m) { if (!GetFileType(h)) return FALSE; *m = h == H_STDIN ? 0x7 : 0x3; return TRUE; }
static BOOL WINAPI SetConsoleMode(HANDLE h, DWORD m) { (void)m; return GetFileType(h) != 0; }
static BOOL WINAPI SetConsoleCtrlHandler(void *fn, BOOL add) { (void)fn; (void)add; return TRUE; }
static u32  WINAPI GetConsoleCP(void) { return 65001; }
static BOOL WINAPI SetConsoleCP(u32 cp) { (void)cp; return TRUE; }
static BOOL WINAPI SetConsoleTitleA(const char *t) { (void)t; return TRUE; }
static BOOL WINAPI SetConsoleTextAttribute(HANDLE h, u16 a) { (void)h; proc_flush_stdout(); con_set_attr((u8)a); return TRUE; }

typedef struct { short x, y; } COORD;
typedef struct { COORD size, cursor; u16 attr; short left, top, right, bottom; COORD max; } CSBI;
static BOOL WINAPI GetConsoleScreenBufferInfo(HANDLE h, CSBI *b)
{
    if (!out_fd(h)) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    int c, r, x, y;
    proc_flush_stdout();
    con_get_size(&c, &r, &x, &y);
    b->size.x = b->max.x = (short)c; b->size.y = b->max.y = (short)r;
    b->cursor.x = (short)x; b->cursor.y = (short)y;
    b->attr = con_get_attr();
    b->left = 0; b->top = 0; b->right = (short)(c - 1); b->bottom = (short)(r - 1);
    return TRUE;
}
static BOOL WINAPI FlushFileBuffers(HANDLE h) { if (out_fd(h)) proc_flush_stdout(); return TRUE; }
static BOOL WINAPI CloseHandle(HANDLE h) { (void)h; return TRUE; }

static HANDLE WINAPI CreateFileA(const char *n, DWORD a, DWORD s, void *sa, DWORD c, DWORD f, HANDLE t)
{
    (void)n; (void)a; (void)s; (void)sa; (void)c; (void)f; (void)t;
    set_err(ERROR_FILE_NOT_FOUND);              /* no file access for programs yet */
    return INVALID_HANDLE;
}
static HANDLE WINAPI CreateFileW(const wchar *n, DWORD a, DWORD s, void *sa, DWORD c, DWORD f, HANDLE t)
{
    return CreateFileA((const char *)n, a, s, sa, c, f, t);
}
static DWORD WINAPI SetFilePointer(HANDLE h, long d, long *hi, DWORD m)
{
    (void)h; (void)d; (void)hi; (void)m; set_err(ERROR_INVALID_HANDLE); return 0xFFFFFFFF;
}

static void WINAPI OutputDebugStringA(const char *s) { proc_flush_stdout(); kprintf("[debug] %s", s); }
static void WINAPI OutputDebugStringW(const wchar *s) { proc_flush_stdout(); kprintf("[debug] %ls", s); }

/* ==== process, startup, errors ========================================== */
static void WINAPI ExitProcess(u32 code) { proc_exit((int)code); }

static BOOL WINAPI TerminateProcess(HANDLE h, u32 code)
{
    if (h != (HANDLE)~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    cur->exiting = 1;
    proc_exit((int)code);
}

static char  *WINAPI GetCommandLineA(void) { return cur->cmdline; }
static wchar *WINAPI GetCommandLineW(void) { return cur->cmdlineW; }
static DWORD  WINAPI GetLastError(void) { return cur->last_error; }
static void   WINAPI SetLastError(DWORD e) { set_err(e); }
static HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)~0ull; }
static HANDLE WINAPI GetCurrentThread(void) { return (HANDLE)~1ull; }
static DWORD  WINAPI GetCurrentProcessId(void) { return 4; }
static DWORD  WINAPI GetCurrentThreadId(void) { return 8; }
static BOOL   WINAPI IsDebuggerPresent(void) { return FALSE; }
static BOOL   WINAPI IsProcessorFeaturePresent(DWORD f) { return f == 6 || f == 7 || f == 10; } /* SSE, SSE2 */
static void  *WINAPI EncodePointer(void *p) { return p; }
static void  *WINAPI DecodePointer(void *p) { return p; }

static void *unhandled_filter;
static void *WINAPI SetUnhandledExceptionFilter(void *f) { void *o = unhandled_filter; unhandled_filter = f; return o; }
static long  WINAPI UnhandledExceptionFilter(void *e) { (void)e; return 1; }

static void WINAPI RaiseException(DWORD code, DWORD flags, DWORD n, const u64 *args)
{
    (void)flags; (void)n; (void)args;
    proc_flush_stdout();
    kprintf("\n[portals] %s raised exception 0x%X (structured exceptions are not supported yet)\n", cur->name, code);
    cur->exiting = 1;
    proc_exit((int)code);
}

typedef struct {
    u32 cb; u32 pad0; char *lpReserved, *lpDesktop, *lpTitle;
    u32 dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    u16 wShowWindow, cbReserved2; u32 pad1; u8 *lpReserved2; HANDLE hStdInput, hStdOutput, hStdError;
} STARTUPINFO;                                   /* same layout for A and W */
static void WINAPI GetStartupInfoA(STARTUPINFO *si) { memset(si, 0, sizeof *si); si->cb = sizeof *si; }
static void WINAPI GetStartupInfoW(STARTUPINFO *si) { GetStartupInfoA(si); }

typedef struct {
    u16 arch, reserved; u32 page_size; void *min_addr, *max_addr; u64 cpu_mask;
    u32 n_cpus, cpu_type, alloc_gran; u16 level, revision;
} SYSTEM_INFO;
static void WINAPI GetSystemInfo(SYSTEM_INFO *si)
{
    memset(si, 0, sizeof *si);
    si->arch = 9;                                 /* PROCESSOR_ARCHITECTURE_AMD64 */
    si->page_size = 4096;
    si->min_addr = (void *)0x10000;
    si->max_addr = (void *)0x7FFFFFFEFFFFull;
    si->cpu_mask = 1; si->n_cpus = 1; si->cpu_type = 8664; si->alloc_gran = 65536;
    si->level = 6;
}

/* Portals reports itself as Windows 10 to programs that check. */
static DWORD WINAPI GetVersion(void) { return (19045u << 16) | 10; }
typedef struct { u32 size, major, minor, build, platform; } OSVER;
static BOOL WINAPI GetVersionExA(OSVER *v)
{
    u32 size = v->size;
    memset((u8 *)v + 4, 0, size > 4 ? size - 4 : 0);
    v->major = 10; v->minor = 0; v->build = 19045; v->platform = 2;
    return TRUE;
}

/* ==== memory ============================================================= */
static HANDLE WINAPI GetProcessHeap(void) { return H_HEAP; }
static HANDLE WINAPI HeapCreate(DWORD o, size_t i, size_t m) { (void)o; (void)i; (void)m; return H_HEAP; }
static BOOL   WINAPI HeapDestroy(HANDLE h) { (void)h; return TRUE; }

static void *WINAPI HeapAlloc(HANDLE h, DWORD flags, size_t n)
{
    (void)h;
    void *p = proc_alloc(n ? n : 1);
    if (!p) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (flags & 0x8) memset(p, 0, n);             /* HEAP_ZERO_MEMORY */
    return p;
}
static BOOL WINAPI HeapFree(HANDLE h, DWORD flags, void *p) { (void)h; (void)flags; proc_free(p); return TRUE; }
static void *WINAPI HeapReAlloc(HANDLE h, DWORD flags, void *p, size_t n)
{
    (void)h;
    size_t old = proc_size(p);
    if (flags & 0x10) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }   /* REALLOC_IN_PLACE_ONLY */
    void *q = proc_realloc(p, n ? n : 1);
    if (q && (flags & 0x8) && n > old) memset((u8 *)q + old, 0, n - old);
    return q;
}
static size_t WINAPI HeapSize(HANDLE h, DWORD f, void *p) { (void)h; (void)f; return proc_size(p); }
static BOOL   WINAPI HeapValidate(HANDLE h, DWORD f, void *p) { (void)h; (void)f; (void)p; return TRUE; }
static BOOL   WINAPI HeapSetInformation(HANDLE h, int c, void *i, size_t l) { (void)h; (void)c; (void)i; (void)l; return TRUE; }

static void *WINAPI LocalAlloc(u32 flags, size_t n) { return HeapAlloc(H_HEAP, (flags & 0x40) ? 8 : 0, n); }
static void *WINAPI LocalFree(void *p) { proc_free(p); return NULL; }
static void *WINAPI GlobalAlloc(u32 flags, size_t n) { return LocalAlloc(flags, n); }
static void *WINAPI GlobalFree(void *p) { return LocalFree(p); }

/* Windows page protection constants <-> our page rights. */
static int prot_to_vm(DWORD prot)
{
    if (prot & 0x01) return 0;                                         /* PAGE_NOACCESS */
    return VM_PRESENT | ((prot & 0xCC) ? VM_WRITE : 0) | ((prot & 0xF0) ? VM_EXEC : 0);
}
static DWORD vm_to_prot(int vm)
{
    if (!(vm & VM_PRESENT)) return 0x01;
    if (vm & VM_EXEC) return (vm & VM_WRITE) ? 0x40 : 0x20;
    return (vm & VM_WRITE) ? 0x04 : 0x02;
}

/* Is [a, a+n) inside memory this program owns (image, stack, VirtualAlloc)? */
static int owns_range(u64 a, size_t n)
{
    if (a >= (u64)cur->image && a + n <= (u64)cur->image + cur->image_pages * 4096) return 1;
    if (a >= (u64)cur->stack && a + n <= (u64)cur->stack + cur->stack_pages * 4096) return 1;
    for (vregion *v = cur->vregions; v; v = v->next)
        if (a >= v->base && a + n <= v->base + v->pages * 4096) return 1;
    return 0;
}

static void *WINAPI VirtualAlloc(void *addr, size_t size, DWORD type, DWORD prot)
{
    (void)type;
    u64 a = (u64)addr;
    if (a && owns_range(a, size)) {                      /* commit inside a region we gave out */
        vm_protect(a & ~4095ull, size + (a & 4095), prot_to_vm(prot));
        return (void *)(a & ~4095ull);
    }
    if (!size || size > 512ull * 1024 * 1024) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    vregion *v = kmalloc(sizeof *v);
    if (!v) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    v->pages = (size + 4095) / 4096;
    v->base = page_alloc(v->pages);                      /* zeroed, like Windows */
    if (!v->base) { kfree(v); set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    vm_protect(v->base, v->pages * 4096, prot_to_vm(prot));
    v->next = cur->vregions;
    cur->vregions = v;
    return (void *)v->base;
}

static BOOL WINAPI VirtualFree(void *addr, size_t size, DWORD type)
{
    (void)size;
    if (!(type & 0x8000)) return TRUE;                  /* MEM_DECOMMIT: keep it */
    for (vregion **pp = &cur->vregions; *pp; pp = &(*pp)->next) {
        if ((*pp)->base == (u64)addr) {
            vregion *v = *pp;
            *pp = v->next;
            vm_protect(v->base, v->pages * 4096, VM_DEFAULT);
            page_free(v->base, v->pages);
            kfree(v);
            return TRUE;
        }
    }
    set_err(ERROR_INVALID_PARAMETER);
    return FALSE;
}

/* Change page rights; only on memory the program owns. The mingw-w64
 * runtime uses this to patch its read-only data at startup. */
static BOOL WINAPI VirtualProtect(void *a, size_t n, DWORD prot, DWORD *old)
{
    if (!owns_range((u64)a, n ? n : 1)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (old) *old = vm_to_prot(vm_query((u64)a));
    vm_protect((u64)a, n, prot_to_vm(prot));
    return TRUE;
}

typedef struct {
    void *BaseAddress, *AllocationBase; u32 AllocationProtect; u16 PartitionId, pad;
    size_t RegionSize; u32 State, Protect, Type, pad2;
} MBI;
static size_t WINAPI VirtualQuery(const void *addr, MBI *m, size_t len)
{
    if (len < sizeof(MBI)) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    u64 a = (u64)addr & ~4095ull, base = a, end = a + 4096;
    u32 type = 0x20000;                                 /* MEM_PRIVATE */
    if (a >= (u64)cur->image && a < (u64)cur->image + cur->image_pages * 4096) {
        base = (u64)cur->image; end = base + cur->image_pages * 4096; type = 0x1000000;   /* MEM_IMAGE */
    } else if (a >= (u64)cur->stack && a < (u64)cur->stack + cur->stack_pages * 4096) {
        base = (u64)cur->stack; end = base + cur->stack_pages * 4096;
    } else {
        for (vregion *v = cur->vregions; v; v = v->next)
            if (a >= v->base && a < v->base + v->pages * 4096) { base = v->base; end = v->base + v->pages * 4096; }
    }
    memset(m, 0, sizeof *m);
    m->BaseAddress = (void *)a;
    m->AllocationBase = (void *)base;
    m->AllocationProtect = 0x40;
    /* the region ends where the page rights change */
    DWORD prot = vm_to_prot(vm_query(a));
    u64 e = a + 4096;
    while (e < end && vm_to_prot(vm_query(e)) == prot) e += 4096;
    m->RegionSize = e - a;
    m->State = 0x1000;                                  /* MEM_COMMIT */
    m->Protect = prot;
    m->Type = type;
    return sizeof *m;
}

/* ==== modules ============================================================ */
static const char *base_name(const char *s)
{
    const char *b = s;
    for (; *s; s++) if (*s == '\\' || *s == '/' || *s == ':') b = s + 1;
    return b;
}

static void *WINAPI GetModuleHandleA(const char *name)
{
    if (!name) return cur->image;
    const char *b = base_name(name);
    if (stricmp_(b, cur->name) == 0) return cur->image;
    const dll_t *d = find_dll(b);
    if (!d) set_err(ERROR_MOD_NOT_FOUND);
    return (void *)d;
}

static void w2a(const wchar *w, char *out, int max)
{
    int i = 0;
    for (; w && w[i] && i < max - 1; i++) out[i] = (char)(w[i] < 128 ? w[i] : '?');
    out[i] = 0;
}

static void *WINAPI GetModuleHandleW(const wchar *name)
{
    if (!name) return cur->image;
    char tmp[128]; w2a(name, tmp, sizeof tmp);
    return GetModuleHandleA(tmp);
}

static BOOL WINAPI GetModuleHandleExW(DWORD flags, const wchar *name, void **mod)
{
    if (flags & 4) { *mod = cur->image; return TRUE; }   /* FROM_ADDRESS: assume the program */
    *mod = GetModuleHandleW(name);
    return *mod != NULL;
}

static void *WINAPI LoadLibraryA(const char *name)
{
    const dll_t *d = find_dll(base_name(name));
    if (!d) set_err(ERROR_MOD_NOT_FOUND);       /* only built-in DLLs exist for now */
    return (void *)d;
}
static void *WINAPI LoadLibraryW(const wchar *name) { char tmp[128]; w2a(name, tmp, sizeof tmp); return LoadLibraryA(tmp); }
static void *WINAPI LoadLibraryExA(const char *n, HANDLE f, DWORD fl) { (void)f; (void)fl; return LoadLibraryA(n); }
static void *WINAPI LoadLibraryExW(const wchar *n, HANDLE f, DWORD fl) { (void)f; (void)fl; return LoadLibraryW(n); }
static BOOL  WINAPI FreeLibrary(void *h) { (void)h; return TRUE; }

static void *WINAPI GetProcAddress(void *h, const char *name)
{
    void *r = NULL;
    if ((uintptr_t)name >= 0x10000 && h && h != cur->image) {
        /* a built-in DLL handle is a pointer to its dll_t */
        r = find_export((const dll_t *)h, name);
    }
    if (!r) set_err(ERROR_PROC_NOT_FOUND);
    return r;
}

static DWORD WINAPI GetModuleFileNameA(void *h, char *buf, DWORD size)
{
    char path[160];
    if (h && h != cur->image) fmt_snprintf(path, sizeof path, "C:\\Windows\\System32\\%s", ((const dll_t *)h)->name);
    else fmt_snprintf(path, sizeof path, "C:%s", cur->path);
    DWORD n = (DWORD)strlen(path);
    if (!size) return 0;
    if (n >= size) { memcpy(buf, path, size - 1); buf[size - 1] = 0; set_err(ERROR_INSUFFICIENT_BUFFER); return size; }
    memcpy(buf, path, n + 1);
    return n;
}

static DWORD WINAPI GetModuleFileNameW(void *h, wchar *buf, DWORD size)
{
    char tmp[160];
    DWORD n = GetModuleFileNameA(h, tmp, sizeof tmp);
    if (!size) return 0;
    DWORD k = n < size ? n : size - 1;
    for (DWORD i = 0; i < k; i++) buf[i] = (u8)tmp[i];
    buf[k] = 0;
    if (n >= size) { set_err(ERROR_INSUFFICIENT_BUFFER); return size; }
    return n;
}

/* ==== thread-local storage and locks (single thread for now) =========== */
static u64 tls_used;                       /* bitmap of the 64 TLS slots */
static u64 *tls_slots(void) { return (u64 *)(cur->teb + 0x1480); }   /* TEB.TlsSlots */

static DWORD WINAPI TlsAlloc(void)
{
    for (int i = 0; i < 64; i++)
        if (!(tls_used & (1ull << i))) { tls_used |= 1ull << i; tls_slots()[i] = 0; return (DWORD)i; }
    return 0xFFFFFFFF;                     /* TLS_OUT_OF_INDEXES */
}
static void *WINAPI TlsGetValue(DWORD i) { if (i >= 64) { set_err(ERROR_INVALID_PARAMETER); return NULL; } set_err(0); return (void *)tls_slots()[i]; }
static BOOL  WINAPI TlsSetValue(DWORD i, void *v) { if (i >= 64) { set_err(ERROR_INVALID_PARAMETER); return FALSE; } tls_slots()[i] = (u64)v; return TRUE; }
static BOOL  WINAPI TlsFree(DWORD i) { if (i >= 64) return FALSE; tls_used &= ~(1ull << i); return TRUE; }
static DWORD WINAPI FlsAlloc(void *cb) { (void)cb; return TlsAlloc(); }

/* One thread only, so locks never wait. They still exist so programs run. */
static void WINAPI CS_noop(void *cs) { (void)cs; }
static BOOL WINAPI CS_init_spin(void *cs, DWORD spin) { (void)cs; (void)spin; return TRUE; }
static BOOL WINAPI CS_init_ex(void *cs, DWORD spin, DWORD fl) { (void)cs; (void)spin; (void)fl; return TRUE; }
static BOOL WINAPI CS_try(void *cs) { (void)cs; return TRUE; }
static void WINAPI InitializeSListHead(void *h) { memset(h, 0, 16); }
static void *WINAPI InterlockedFlushSList(void *h) { void *r = *(void **)h; memset(h, 0, 16); return r; }

/* ==== text conversion ==================================================== */
static int WINAPI MultiByteToWideChar(u32 cp, DWORD fl, const char *s, int n, wchar *out, int outn)
{
    (void)fl;
    if (!s) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    size_t len = n < 0 ? strlen(s) + 1 : (size_t)n;
    size_t need;
    if (cp == 65001) need = utf8_to_utf16(s, len, NULL, 0);
    else need = len;                                    /* ANSI: Latin-1 one-to-one */
    if (outn == 0) return (int)need;
    if ((int)need > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (cp == 65001) utf8_to_utf16(s, len, out, outn);
    else for (size_t i = 0; i < len; i++) out[i] = (u8)s[i];
    return (int)need;
}

static int WINAPI WideCharToMultiByte(u32 cp, DWORD fl, const wchar *s, int n, char *out, int outn,
                                      const char *defc, BOOL *used)
{
    (void)fl;
    if (!s) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    size_t len = n < 0 ? wcslen(s) + 1 : (size_t)n;
    if (used) *used = FALSE;
    if (cp == 65001) {
        size_t need = utf16_to_utf8(s, len, NULL, 0);
        if (outn == 0) return (int)need;
        if ((int)need > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
        return (int)utf16_to_utf8(s, len, out, outn);
    }
    if (outn == 0) return (int)len;
    if ((int)len > outn) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    for (size_t i = 0; i < len; i++) {
        if (s[i] < 256) out[i] = (char)s[i];
        else { out[i] = defc ? *defc : '?'; if (used) *used = TRUE; }
    }
    return (int)len;
}

static u32 WINAPI GetACP(void) { return 65001; }
static u32 WINAPI GetOEMCP(void) { return 65001; }
static BOOL WINAPI IsValidCodePage(u32 cp) { return cp == 65001 || cp == 1252 || cp == 437 || cp == 20127; }
typedef struct { u32 MaxCharSize; u8 DefaultChar[2]; u8 LeadByte[12]; } CPINFO;
static BOOL WINAPI GetCPInfo(u32 cp, CPINFO *ci) { memset(ci, 0, sizeof *ci); ci->MaxCharSize = cp == 65001 ? 4 : 1; ci->DefaultChar[0] = '?'; return TRUE; }
static BOOL WINAPI IsDBCSLeadByteEx(u32 cp, u8 c) { (void)cp; (void)c; return FALSE; }
static BOOL WINAPI IsDBCSLeadByte(u8 c) { (void)c; return FALSE; }

/* ==== environment ======================================================== */
static const char env_block[] = "OS=Portals\0PATH=C:\\PORTALS\\APPS\0PORTALS_VERSION=" PORTALS_VERSION "\0\0";
static wchar env_blockW[sizeof env_block];

static const char *env_find(const char *name)
{
    for (const char *e = env_block; *e; e += strlen(e) + 1) {
        size_t n = strlen(name);
        int match = 1;
        for (size_t i = 0; i < n; i++) if (tolower_((u8)e[i]) != tolower_((u8)name[i])) { match = 0; break; }
        if (match && e[n] == '=') return e + n + 1;
    }
    return NULL;
}

static DWORD WINAPI GetEnvironmentVariableA(const char *name, char *buf, DWORD size)
{
    const char *v = env_find(name);
    if (!v) { set_err(ERROR_ENVVAR_NOT_FOUND); return 0; }
    DWORD n = (DWORD)strlen(v);
    if (n + 1 > size) return n + 1;
    memcpy(buf, v, n + 1);
    return n;
}

static DWORD WINAPI GetEnvironmentVariableW(const wchar *name, wchar *buf, DWORD size)
{
    char nm[128]; w2a(name, nm, sizeof nm);
    const char *v = env_find(nm);
    if (!v) { set_err(ERROR_ENVVAR_NOT_FOUND); return 0; }
    DWORD n = (DWORD)strlen(v);
    if (n + 1 > size) return n + 1;
    for (DWORD i = 0; i <= n; i++) buf[i] = (u8)v[i];
    return n;
}

static BOOL WINAPI SetEnvironmentVariableA(const char *n, const char *v) { (void)n; (void)v; return TRUE; }
static BOOL WINAPI SetEnvironmentVariableW(const wchar *n, const wchar *v) { (void)n; (void)v; return TRUE; }
static char *WINAPI GetEnvironmentStringsA(void) { return (char *)env_block; }
static wchar *WINAPI GetEnvironmentStringsW(void)
{
    for (size_t i = 0; i < sizeof env_block; i++) env_blockW[i] = (u8)env_block[i];
    return env_blockW;
}
static BOOL WINAPI FreeEnvironmentStrings(void *p) { (void)p; return TRUE; }

/* ==== ntdll odds and ends ================================================ */
static void WINAPI RtlCaptureContext(void *ctx) { memset(ctx, 0, 1232); }   /* CONTEXT is 1232 bytes */
static void *WINAPI RtlLookupFunctionEntry(u64 pc, u64 *base, void *h) { (void)pc; (void)h; if (base) *base = 0; return NULL; }
static void *WINAPI RtlPcToFileHeader(void *pc, void **base)
{
    u64 a = (u64)pc;
    *base = (a >= (u64)cur->image && a < (u64)cur->image + cur->image_pages * 4096) ? cur->image : NULL;
    return *base;
}

/* Forget per-program state before the next program starts. */
void k32_reset(void)
{
    tls_used = 0;
    unhandled_filter = NULL;
    in_len = in_pos = 0;
}

/* ==== export tables ====================================================== */
#define E(f) { #f, (void *)f }
const export_t kernel32_exports[] = {
    { "AcquireSRWLockExclusive", (void *)CS_noop }, E(CloseHandle), E(CreateFileA), E(CreateFileW),
    { "DeleteCriticalSection", (void *)CS_noop }, E(DecodePointer), E(EncodePointer),
    { "EnterCriticalSection", (void *)CS_noop }, E(ExitProcess), E(FlushFileBuffers),
    { "FlsAlloc", (void *)FlsAlloc }, { "FlsFree", (void *)TlsFree }, { "FlsGetValue", (void *)TlsGetValue },
    { "FlsSetValue", (void *)TlsSetValue },
    { "FreeEnvironmentStringsA", (void *)FreeEnvironmentStrings }, { "FreeEnvironmentStringsW", (void *)FreeEnvironmentStrings },
    E(FreeLibrary), E(GetACP), E(GetCPInfo), E(GetCommandLineA), E(GetCommandLineW), E(GetConsoleCP),
    E(GetConsoleMode), E(GetConsoleScreenBufferInfo), { "GetConsoleOutputCP", (void *)GetConsoleCP }, E(GetCurrentProcess),
    E(GetCurrentProcessId), E(GetCurrentThread), E(GetCurrentThreadId),
    E(GetEnvironmentStringsA), E(GetEnvironmentStringsW), { "GetEnvironmentStrings", (void *)GetEnvironmentStringsA },
    E(GetEnvironmentVariableA), E(GetEnvironmentVariableW), E(GetFileType), E(GetLastError),
    { "GetLocalTime", (void *)GetSystemTime }, E(GetModuleFileNameA), E(GetModuleFileNameW),
    E(GetModuleHandleA), E(GetModuleHandleExW), E(GetModuleHandleW), { "GetNativeSystemInfo", (void *)GetSystemInfo },
    E(GetOEMCP), E(GetProcAddress), E(GetProcessHeap), E(GetStartupInfoA), E(GetStartupInfoW), E(GetStdHandle),
    E(GetSystemInfo), E(GetSystemTime), E(GetSystemTimeAsFileTime),
    { "GetSystemTimePreciseAsFileTime", (void *)GetSystemTimeAsFileTime }, E(GetTickCount), E(GetTickCount64),
    E(GetTimeZoneInformation), E(GetVersion), E(GetVersionExA), { "GetVersionExW", (void *)GetVersionExA },
    E(GlobalAlloc), E(GlobalFree), E(HeapAlloc), E(HeapCreate), E(HeapDestroy), E(HeapFree), E(HeapReAlloc),
    E(HeapSetInformation), E(HeapSize), E(HeapValidate),
    { "InitializeCriticalSection", (void *)CS_noop }, { "InitializeCriticalSectionAndSpinCount", (void *)CS_init_spin },
    { "InitializeCriticalSectionEx", (void *)CS_init_ex }, { "InitializeSRWLock", (void *)CS_noop },
    E(InitializeSListHead), E(InterlockedFlushSList), E(IsDBCSLeadByte), E(IsDBCSLeadByteEx), E(IsDebuggerPresent),
    E(IsProcessorFeaturePresent), E(IsValidCodePage), { "LeaveCriticalSection", (void *)CS_noop },
    E(LoadLibraryA), E(LoadLibraryExA), E(LoadLibraryExW), E(LoadLibraryW), E(LocalAlloc), E(LocalFree),
    E(MultiByteToWideChar), E(OutputDebugStringA), E(OutputDebugStringW),
    E(QueryPerformanceCounter), E(QueryPerformanceFrequency), E(RaiseException), E(ReadConsoleA), E(ReadConsoleW),
    E(ReadFile), { "ReleaseSRWLockExclusive", (void *)CS_noop }, { "ReleaseSRWLockShared", (void *)CS_noop },
    { "AcquireSRWLockShared", (void *)CS_noop }, E(RtlCaptureContext), E(RtlLookupFunctionEntry), E(RtlPcToFileHeader),
    E(SetConsoleCP), E(SetConsoleCtrlHandler), E(SetConsoleMode), { "SetConsoleOutputCP", (void *)SetConsoleCP },
    E(SetConsoleTextAttribute), E(SetConsoleTitleA), E(SetEnvironmentVariableA), E(SetEnvironmentVariableW), E(SetFilePointer),
    E(SetLastError), E(SetStdHandle), E(SetUnhandledExceptionFilter), E(Sleep), E(SleepEx),
    E(TerminateProcess), E(TlsAlloc), E(TlsFree), E(TlsGetValue), E(TlsSetValue),
    { "TryEnterCriticalSection", (void *)CS_try }, E(UnhandledExceptionFilter),
    E(VirtualAlloc), E(VirtualFree), E(VirtualProtect), E(VirtualQuery),
    E(WideCharToMultiByte), E(WriteConsoleA), E(WriteConsoleW), E(WriteFile),
    { NULL, NULL }
};

const export_t ntdll_exports[] = {
    E(RtlCaptureContext), E(RtlLookupFunctionEntry), E(RtlPcToFileHeader),
    { "RtlGetLastWin32Error", (void *)GetLastError }, { "RtlSetLastWin32Error", (void *)SetLastError },
    { NULL, NULL }
};
