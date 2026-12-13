/*
 * kernel32.c - the built-in subset of the Windows kernel32 API, part of
 * portals.dll (user mode). Threads, processes, waits, events, mutexes,
 * semaphores and memory go to the kernel through system calls; critical
 * sections, SRW locks, condition variables, InitOnce and TLS live here in
 * user mode (on the kernel's futex, like Windows' WaitOnAddress).
 *
 * All functions use the Microsoft x64 calling convention (WINAPI). Names and
 * behaviour follow the Windows documentation; where Portals has no real
 * equivalent yet (files) the function fails the way Windows does for a
 * missing resource, rather than crashing.
 */
#include "user.h"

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
#define WAIT_FAILED_ 0xFFFFFFFFu

#define ERROR_FILE_NOT_FOUND      2
#define ERROR_INVALID_HANDLE      6
#define ERROR_NOT_ENOUGH_MEMORY   8
#define ERROR_INVALID_PARAMETER   87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_MOD_NOT_FOUND       126
#define ERROR_PROC_NOT_FOUND      127
#define ERROR_ENVVAR_NOT_FOUND    203
#define ERROR_NOT_SUPPORTED       50

static void set_err(DWORD e) { TEB_LAST_ERROR(teb()) = e; }
#define ERROR_TIMEOUT 1460
#define ERROR_ACCESS_DENIED 5
#define ERROR_NOT_OWNER 288
#define ERROR_TOO_MANY_POSTS 298
#define INFINITE 0xFFFFFFFFu

/* ==== time ===============================================================
 * GetTickCount counts the 1000 Hz timer interrupts; QueryPerformanceCounter
 * reads the CPU time stamp counter, whose speed timer.c measured. */
static BOOL WINAPI QueryPerformanceCounter(long long *c) { *c = (long long)rdtsc_(); return TRUE; }
static BOOL WINAPI QueryPerformanceFrequency(long long *f) { *f = (long long)g_tsc_hz; return TRUE; }
static DWORD WINAPI GetTickCount(void) { return (DWORD)tick_ms(); }
static u64 WINAPI GetTickCount64(void) { return tick_ms(); }
static void WINAPI Sleep(DWORD ms) { proc_flush_stdout(); sys_sleep(ms); }
static BOOL WINAPI SwitchToThread(void) { sys_sleep(0); return TRUE; }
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
static BOOL WINAPI CloseHandle(HANDLE h)
{
    if (h == H_STDIN || h == H_STDOUT || h == H_STDERR || h == H_HEAP || h == (HANDLE)~0ull || h == (HANDLE)~1ull) return TRUE;
    if (sys_close((u64)h) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}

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
void WINAPI ExitProcess(u32 code) { proc_exit((int)code); }

static BOOL WINAPI TerminateProcess(HANDLE h, u32 code)
{
    if (h == (HANDLE)~0ull) { cur->exiting = 1; proc_flush_stdout(); sys_exit_process(code); }
    if (sys_terminate((u64)h, code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}

static char  *WINAPI GetCommandLineA(void) { return cur->cmdline; }
static wchar *WINAPI GetCommandLineW(void) { return cur->cmdlineW; }
static DWORD  WINAPI GetLastError(void) { return TEB_LAST_ERROR(teb()); }
static void   WINAPI SetLastError(DWORD e) { set_err(e); }
static HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)~0ull; }
static HANDLE WINAPI GetCurrentThread(void) { return (HANDLE)~1ull; }
static DWORD  WINAPI GetCurrentProcessId(void) { return (DWORD)*(u64 *)(teb() + 0x40); }
static DWORD  WINAPI GetCurrentThreadId(void) { return (DWORD)*(u64 *)(teb() + 0x48); }
static BOOL   WINAPI IsDebuggerPresent(void) { return FALSE; }
static BOOL   WINAPI IsProcessorFeaturePresent(DWORD f) { return f == 6 || f == 7 || f == 10; } /* SSE, SSE2 */
static void  *WINAPI EncodePointer(void *p) { return p; }
static void  *WINAPI DecodePointer(void *p) { return p; }

void *WINAPI SetUnhandledExceptionFilter(void *f);
long  WINAPI UnhandledExceptionFilter(void *e);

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
    si->n_cpus = (u32)sys_proc_info(0);
    si->cpu_mask = (si->n_cpus >= 64) ? ~0ull : (1ull << si->n_cpus) - 1;
    si->cpu_type = 8664; si->alloc_gran = 65536;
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

static void *WINAPI VirtualAlloc(void *addr, size_t size, DWORD type, DWORD prot)
{
    u64 r = sys_vm_alloc((u64)addr, size, type, prot);
    if (!r) set_err(addr ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
    return (void *)r;
}

static BOOL WINAPI VirtualFree(void *addr, size_t size, DWORD type)
{
    if (sys_vm_free((u64)addr, size, type) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}

/* The mingw-w64 runtime uses this to patch its read-only data at startup. */
static BOOL WINAPI VirtualProtect(void *a, size_t n, DWORD prot, DWORD *old)
{
    u32 o = 0;
    if (sys_vm_protect((u64)a, n, prot, &o) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (old) *old = o;
    return TRUE;
}

typedef struct {
    void *BaseAddress, *AllocationBase; u32 AllocationProtect; u16 PartitionId, pad;
    size_t RegionSize; u32 State, Protect, Type, pad2;
} MBI;
static size_t WINAPI VirtualQuery(const void *addr, MBI *m, size_t len)
{
    if (len < sizeof(MBI)) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (sys_vm_query((u64)addr, m) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return 0; }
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
    else fmt_snprintf(path, sizeof path, "%s", cur->path);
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

/* ==== thread-local storage =============================================== */
static u64 tls_used;                       /* bitmap of the 64 TLS slots (per process) */
static ulock_t tls_lock;
static u64 *tls_slots(void) { return (u64 *)(teb() + 0x1480); }   /* TEB.TlsSlots */

static DWORD WINAPI TlsAlloc(void)
{
    DWORD r = 0xFFFFFFFF;                  /* TLS_OUT_OF_INDEXES */
    ulock(&tls_lock);
    for (int i = 0; i < 64; i++)
        if (!(tls_used & (1ull << i))) { tls_used |= 1ull << i; tls_slots()[i] = 0; r = (DWORD)i; break; }
    uunlock(&tls_lock);
    return r;
}
static void *WINAPI TlsGetValue(DWORD i) { if (i >= 64) { set_err(ERROR_INVALID_PARAMETER); return NULL; } set_err(0); return (void *)tls_slots()[i]; }
static BOOL  WINAPI TlsSetValue(DWORD i, void *v) { if (i >= 64) { set_err(ERROR_INVALID_PARAMETER); return FALSE; } tls_slots()[i] = (u64)v; return TRUE; }
static BOOL  WINAPI TlsFree(DWORD i) { if (i >= 64) return FALSE; ulock(&tls_lock); tls_used &= ~(1ull << i); uunlock(&tls_lock); return TRUE; }
static DWORD WINAPI FlsAlloc(void *cb) { (void)cb; return TlsAlloc(); }

/* ==== critical sections, SRW locks, condition variables, InitOnce ========
 * All in user mode on the kernel's futex (WaitOnAddress); the kernel is only
 * entered when a thread really has to wait. */
typedef struct {
    void *DebugInfo;
    volatile s32 LockCount;               /* our futex word: 0 free, 1 locked, 2 locked + waiters */
    s32 RecursionCount;
    volatile u64 OwningThread;            /* thread id */
    void *LockSemaphore;
    u64 SpinCount;
} CRITICAL_SECTION;

static void WINAPI InitializeCriticalSection(CRITICAL_SECTION *cs) { memset(cs, 0, sizeof *cs); }
static BOOL WINAPI InitializeCriticalSectionAndSpinCount(CRITICAL_SECTION *cs, DWORD spin) { InitializeCriticalSection(cs); cs->SpinCount = spin; return TRUE; }
static BOOL WINAPI InitializeCriticalSectionEx(CRITICAL_SECTION *cs, DWORD spin, DWORD fl) { (void)fl; return InitializeCriticalSectionAndSpinCount(cs, spin); }
static void WINAPI DeleteCriticalSection(CRITICAL_SECTION *cs) { (void)cs; }

static void WINAPI EnterCriticalSection(CRITICAL_SECTION *cs)
{
    u64 me = current_tid_u();
    if (cs->OwningThread == me) { cs->RecursionCount++; return; }
    if (cs->LockCount < 0) cs->LockCount = 0;          /* initialised the Windows way (-1) */
    ulock((ulock_t *)&cs->LockCount);
    cs->OwningThread = me;
    cs->RecursionCount = 1;
}
static void WINAPI LeaveCriticalSection(CRITICAL_SECTION *cs)
{
    if (cs->OwningThread != current_tid_u()) return;
    if (--cs->RecursionCount > 0) return;
    cs->OwningThread = 0;
    uunlock((ulock_t *)&cs->LockCount);
}
static BOOL WINAPI TryEnterCriticalSection(CRITICAL_SECTION *cs)
{
    u64 me = current_tid_u();
    if (cs->OwningThread == me) { cs->RecursionCount++; return TRUE; }
    s32 z = 0;
    if (cs->LockCount < 0) cs->LockCount = 0;
    if (!__atomic_compare_exchange_n(&cs->LockCount, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return FALSE;
    cs->OwningThread = me;
    cs->RecursionCount = 1;
    return TRUE;
}

/* SRW lock: one pointer. Shared acquisitions are taken exclusively here
 * (allowed: SRW locks are not recursive and promise no fairness). */
typedef struct { volatile u32 v; u32 pad; } SRWLOCK;
static void WINAPI InitializeSRWLock(SRWLOCK *l) { l->v = 0; l->pad = 0; }
static void WINAPI AcquireSRWLockExclusive(SRWLOCK *l) { ulock((ulock_t *)&l->v); }
static void WINAPI ReleaseSRWLockExclusive(SRWLOCK *l) { uunlock((ulock_t *)&l->v); }
static BOOL WINAPI TryAcquireSRWLockExclusive(SRWLOCK *l)
{
    u32 z = 0;
    return __atomic_compare_exchange_n(&l->v, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* Condition variable: a sequence number to wait on. */
typedef struct { volatile u32 seq; u32 pad; } CONDITION_VARIABLE;
static void WINAPI InitializeConditionVariable(CONDITION_VARIABLE *c) { c->seq = 0; c->pad = 0; }
static BOOL cv_wait(CONDITION_VARIABLE *c, DWORD ms, void (*unlock)(void *), void (*lock)(void *), void *l)
{
    u32 seq = c->seq;
    unlock(l);
    u64 r = sys_futex_wait(&c->seq, seq, 4, ms);
    lock(l);
    if (!r) { set_err(ERROR_TIMEOUT); return FALSE; }
    return TRUE;
}
static void cs_unlock(void *l) { LeaveCriticalSection(l); }
static void cs_lock(void *l) { EnterCriticalSection(l); }
static void srw_unlock(void *l) { ReleaseSRWLockExclusive(l); }
static void srw_lock(void *l) { AcquireSRWLockExclusive(l); }
static BOOL WINAPI SleepConditionVariableCS(CONDITION_VARIABLE *c, CRITICAL_SECTION *cs, DWORD ms)
{
    /* the critical section may be held recursively: release it fully */
    s32 rec = cs->RecursionCount;
    cs->RecursionCount = 1;
    BOOL r = cv_wait(c, ms, cs_unlock, cs_lock, cs);
    cs->RecursionCount = rec;
    return r;
}
static BOOL WINAPI SleepConditionVariableSRW(CONDITION_VARIABLE *c, SRWLOCK *l, DWORD ms, DWORD flags)
{
    (void)flags;
    return cv_wait(c, ms, srw_unlock, srw_lock, l);
}
static void WINAPI WakeConditionVariable(CONDITION_VARIABLE *c) { __atomic_add_fetch(&c->seq, 1, __ATOMIC_SEQ_CST); sys_futex_wake(&c->seq, 0); }
static void WINAPI WakeAllConditionVariable(CONDITION_VARIABLE *c) { __atomic_add_fetch(&c->seq, 1, __ATOMIC_SEQ_CST); sys_futex_wake(&c->seq, 1); }

/* WaitOnAddress / WakeByAddress (api-ms-win-core-synch-l1-2-0) */
static BOOL WINAPI WaitOnAddress(volatile void *addr, void *cmp, size_t size, DWORD ms)
{
    u64 v = 0;
    memcpy(&v, cmp, size <= 8 ? size : 8);
    if (!sys_futex_wait(addr, v, size, ms)) { set_err(ERROR_TIMEOUT); return FALSE; }
    return TRUE;
}
static void WINAPI WakeByAddressSingle(void *addr) { sys_futex_wake(addr, 0); }
static void WINAPI WakeByAddressAll(void *addr) { sys_futex_wake(addr, 1); }

/* InitOnce: 0 = not done, 1 = running, 2 = done (the context is stored above) */
typedef struct { volatile u64 v; } INIT_ONCE;
typedef BOOL (WINAPI *init_once_fn)(INIT_ONCE *, void *, void **);
static void WINAPI InitOnceInitialize(INIT_ONCE *o) { o->v = 0; }
static BOOL WINAPI InitOnceExecuteOnce(INIT_ONCE *o, init_once_fn fn, void *param, void **ctx)
{
    for (;;) {
        u64 v = o->v;
        if ((v & 3) == 2) { if (ctx) *ctx = (void *)(v & ~3ull); return TRUE; }
        u64 z = 0;
        if (v == 0 && __atomic_compare_exchange_n(&o->v, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            void *c = NULL;
            BOOL ok = fn(o, param, &c);
            __atomic_store_n(&o->v, ok ? (((u64)c & ~3ull) | 2) : 0, __ATOMIC_RELEASE);
            sys_futex_wake((void *)&o->v, 1);
            if (ok && ctx) *ctx = c;
            return ok;
        }
        if ((v & 3) == 1) sys_futex_wait(&o->v, v, 8, INFINITE);
    }
}

static void WINAPI InitializeSListHead(void *h) { memset(h, 0, 16); }
static void *WINAPI InterlockedFlushSList(void *h) { return __atomic_exchange_n((void **)h, NULL, __ATOMIC_SEQ_CST); }

/* ==== threads ============================================================= */
void WINAPI thread_exit_current(u32 code);
typedef u32 (WINAPI *thread_fn)(void *);

static HANDLE WINAPI CreateThread(void *sa, size_t stack, thread_fn fn, void *param, DWORD flags, DWORD *tid)
{
    (void)sa;
    u32 t = 0;
    u64 h = sys_create_thread((u64)fn, (u64)param, stack, flags, &t);
    if (!h) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (tid) *tid = t;
    return (HANDLE)h;
}
static void WINAPI ExitThread(DWORD code) { thread_exit_current(code); }
static BOOL WINAPI TerminateThread(HANDLE h, DWORD code)
{
    if (sys_terminate((u64)h, code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
static BOOL WINAPI GetExitCodeThread(HANDLE h, DWORD *code)
{
    if (sys_exit_code((u64)h, code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
static DWORD WINAPI GetThreadId(HANDLE h) { return h == (HANDLE)~1ull ? GetCurrentThreadId() : (DWORD)sys_get_id((u64)h); }
static DWORD WINAPI GetProcessId(HANDLE h) { return h == (HANDLE)~0ull ? GetCurrentProcessId() : (DWORD)sys_get_id((u64)h); }
static DWORD WINAPI ResumeThread(HANDLE h) { return (DWORD)sys_suspend((u64)h, 1); }
static DWORD WINAPI SuspendThread(HANDLE h) { return (DWORD)sys_suspend((u64)h, 0); }
static BOOL WINAPI SetThreadPriority(HANDLE h, int prio) { return sys_priority((u64)h, 1, prio) != ~0ull; }
static int WINAPI GetThreadPriority(HANDLE h) { return (int)(s64)sys_priority((u64)h, 0, 0); }
static DWORD WINAPI GetCurrentProcessorNumber(void) { return (DWORD)sys_proc_info(1); }
static BOOL WINAPI SetThreadAffinityMask(HANDLE h, u64 mask) { (void)h; (void)mask; return 1; }

/* ==== waiting and kernel objects ========================================== */
static DWORD WINAPI WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms)
{
    proc_flush_stdout();
    if (!n || n > 64) { set_err(ERROR_INVALID_PARAMETER); return WAIT_FAILED_; }
    u64 r = sys_wait(n, (const u64 *)hs, (u64)all, ms);
    if (r == WAIT_FAILED_) set_err(ERROR_INVALID_HANDLE);
    return (DWORD)r;
}
static DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) { return WaitForMultipleObjects(1, &h, FALSE, ms); }
static DWORD WINAPI WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL a) { (void)a; return WaitForSingleObject(h, ms); }
static DWORD WINAPI WaitForMultipleObjectsEx(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, BOOL a) { (void)a; return WaitForMultipleObjects(n, hs, all, ms); }

static HANDLE WINAPI CreateEventA(void *sa, BOOL manual, BOOL initial, const char *name)
{
    (void)sa; (void)name;
    u64 h = sys_create_event((u64)manual, (u64)initial);
    if (!h) set_err(ERROR_NOT_ENOUGH_MEMORY);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateEventW(void *sa, BOOL manual, BOOL initial, const wchar *name) { (void)name; return CreateEventA(sa, manual, initial, NULL); }
static HANDLE WINAPI CreateEventExW(void *sa, const wchar *name, DWORD flags, DWORD access)
{
    (void)name; (void)access;
    return CreateEventA(sa, (flags & 1) != 0, (flags & 2) != 0, NULL);   /* CREATE_EVENT_MANUAL_RESET, INITIAL_SET */
}
static BOOL ev_op(HANDLE h, u64 op) { if (sys_event_op((u64)h, op) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; } return TRUE; }
static BOOL WINAPI SetEvent(HANDLE h) { return ev_op(h, 0); }
static BOOL WINAPI ResetEvent(HANDLE h) { return ev_op(h, 1); }
static BOOL WINAPI PulseEvent(HANDLE h) { return ev_op(h, 2); }

static HANDLE WINAPI CreateMutexA(void *sa, BOOL owned, const char *name)
{
    (void)sa; (void)name;
    u64 h = sys_create_mutex((u64)owned);
    if (!h) set_err(ERROR_NOT_ENOUGH_MEMORY);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateMutexW(void *sa, BOOL owned, const wchar *name) { (void)name; return CreateMutexA(sa, owned, NULL); }
static BOOL WINAPI ReleaseMutex(HANDLE h)
{
    if (sys_release_mutex((u64)h) == ~0ull) { set_err(ERROR_NOT_OWNER); return FALSE; }
    return TRUE;
}
static HANDLE WINAPI CreateSemaphoreA(void *sa, long initial, long max, const char *name)
{
    (void)sa; (void)name;
    u64 h = sys_create_sem((u64)initial, (u64)max);
    if (!h) set_err(ERROR_INVALID_PARAMETER);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateSemaphoreW(void *sa, long initial, long max, const wchar *name) { (void)name; return CreateSemaphoreA(sa, initial, max, NULL); }
static BOOL WINAPI ReleaseSemaphore(HANDLE h, long n, long *prev)
{
    s32 p = 0;
    if (sys_release_sem((u64)h, (u64)n, &p) == ~0ull) { set_err(ERROR_TOO_MANY_POSTS); return FALSE; }
    if (prev) *prev = p;
    return TRUE;
}
static BOOL WINAPI DuplicateHandle(HANDLE sp, HANDLE h, HANDLE dp, HANDLE *out, DWORD access, BOOL inherit, DWORD options)
{
    (void)access; (void)inherit;
    if (h == H_STDIN || h == H_STDOUT || h == H_STDERR) { if (out) *out = h; return TRUE; }
    u64 o = 0;
    if (sys_duplicate((u64)sp, (u64)h, (u64)dp, &o, options) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    if (out) *out = (HANDLE)o;
    return TRUE;
}

/* ==== processes ============================================================ */
typedef struct { HANDLE hProcess, hThread; DWORD dwProcessId, dwThreadId; } PROCESS_INFORMATION;
static wchar *env_wide(void);

static BOOL create_process(const char *app, const char *cmd, DWORD flags, const void *env, PROCESS_INFORMATION *pi)
{
    char line[1024];
    if (app && cmd) fmt_snprintf(line, sizeof line, "%s", cmd);
    else fmt_snprintf(line, sizeof line, "%s", cmd ? cmd : app ? app : "");
    if (app && cmd) {
        /* the program is lpApplicationName; the command line is passed as is */
        const char *b = app;
        for (const char *q = app; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
        char first[128]; int n = 0;
        const char *s = cmd;
        while (*s == ' ') s++;
        if (*s == '"') { s++; while (*s && *s != '"' && n < 127) first[n++] = *s++; }
        else while (*s && *s != ' ' && n < 127) first[n++] = *s++;
        first[n] = 0;
        const char *fb = first;
        for (const char *q = first; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') fb = q + 1;
        if (stricmp_(fb, b)) fmt_snprintf(line, sizeof line, "\"%s\" %s", app, cmd);
    }
    wchar *w = NULL;
    if (env && (flags & 0x400)) w = (wchar *)env;          /* CREATE_UNICODE_ENVIRONMENT */
    else if (env) {
        const char *e = env;
        size_t len = 0;
        while (e[len] || e[len + 1]) len++;
        w = proc_alloc((len + 2) * 2);
        if (w) for (size_t i = 0; i < len + 2; i++) w[i] = (u8)e[i];
    } else w = env_wide();
    u64 out[4];
    u64 r = sys_create_process(line, w, flags, out);
    if (env && !(flags & 0x400)) proc_free(w);
    if (r) { set_err((DWORD)r); return FALSE; }
    if (pi) { pi->hProcess = (HANDLE)out[0]; pi->hThread = (HANDLE)out[1]; pi->dwProcessId = (DWORD)out[2]; pi->dwThreadId = (DWORD)out[3]; }
    else { sys_close(out[0]); sys_close(out[1]); }
    return TRUE;
}

static BOOL WINAPI CreateProcessA(const char *app, char *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags,
                                  void *env, const char *dir, void *si, PROCESS_INFORMATION *pi)
{
    (void)psa; (void)tsa; (void)inherit; (void)dir; (void)si;
    return create_process(app, cmd, flags, env, pi);
}
static BOOL WINAPI CreateProcessW(const wchar *app, wchar *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags,
                                  void *env, const wchar *dir, void *si, PROCESS_INFORMATION *pi)
{
    (void)psa; (void)tsa; (void)inherit; (void)dir; (void)si;
    char a[260], c[1024];
    if (app) { size_t n = utf16_to_utf8(app, wcslen(app), a, sizeof a - 1); a[n] = 0; }
    if (cmd) { size_t n = utf16_to_utf8(cmd, wcslen(cmd), c, sizeof c - 1); c[n] = 0; }
    return create_process(app ? a : NULL, cmd ? c : NULL, flags, env, pi);
}
static BOOL WINAPI GetExitCodeProcess(HANDLE h, DWORD *code)
{
    if (h == (HANDLE)~0ull) { *code = 259; return TRUE; }
    if (sys_exit_code((u64)h, code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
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

/* ==== environment ========================================================
 * The kernel puts the environment (UTF-16) into the process parameters;
 * we keep a UTF-8 copy that SetEnvironmentVariable changes. */
static char *env_block;                    /* "A=1\0B=2\0\0" */
static size_t env_len;                     /* bytes including the final 0 */
static ulock_t env_lock;

static void env_init(void)
{
    u8 *params = *(u8 **)(cur->peb + 0x20);
    wchar *w = *(wchar **)(params + 0x80);
    size_t n = 0;
    if (w) while (w[n] || w[n + 1]) n++;
    env_block = proc_alloc(n * 3 + 4);
    if (!env_block) return;
    size_t k = w ? utf16_to_utf8(w, n + 1, env_block, n * 3 + 2) : 0;
    env_block[k] = 0;
    if (k == 0) { env_block[0] = 0; env_block[1] = 0; k = 1; }
    env_len = k + 1;
}

const char *env_get(const char *name)
{
    if (!env_block) return NULL;
    size_t n = strlen(name);
    for (const char *e = env_block; *e; e += strlen(e) + 1) {
        int match = 1;
        for (size_t i = 0; i < n; i++) if (tolower_((u8)e[i]) != tolower_((u8)name[i])) { match = 0; break; }
        if (match && e[n] == '=') return e + n + 1;
    }
    return NULL;
}
const char *env_strings(void) { return env_block ? env_block : "\0"; }

static int env_set(const char *name, const char *value)
{
    if (!name || !*name || strchr(name, '=')) return 0;
    ulock(&env_lock);
    size_t nl = strlen(name), vl = value ? strlen(value) : 0;
    char *nb = proc_alloc(env_len + nl + vl + 4);
    if (!nb) { uunlock(&env_lock); return 0; }
    char *o = nb;
    for (const char *e = env_block; e && *e; e += strlen(e) + 1) {
        int match = 1;
        for (size_t i = 0; i < nl; i++) if (tolower_((u8)e[i]) != tolower_((u8)name[i])) { match = 0; break; }
        if (match && e[nl] == '=') continue;              /* replaced or removed */
        size_t l = strlen(e) + 1;
        memcpy(o, e, l);
        o += l;
    }
    if (value) { memcpy(o, name, nl); o[nl] = '='; memcpy(o + nl + 1, value, vl + 1); o += nl + vl + 2; }
    *o++ = 0;
    if (o == nb + 1) *o++ = 0;
    proc_free(env_block);
    env_block = nb;
    env_len = (size_t)(o - nb);
    uunlock(&env_lock);
    return 1;
}

static DWORD WINAPI GetEnvironmentVariableA(const char *name, char *buf, DWORD size)
{
    const char *v = env_get(name);
    if (!v) { set_err(ERROR_ENVVAR_NOT_FOUND); return 0; }
    DWORD n = (DWORD)strlen(v);
    if (n + 1 > size) return n + 1;
    memcpy(buf, v, n + 1);
    return n;
}

static DWORD WINAPI GetEnvironmentVariableW(const wchar *name, wchar *buf, DWORD size)
{
    char nm[256];
    size_t k = utf16_to_utf8(name, wcslen(name), nm, sizeof nm - 1); nm[k] = 0;
    const char *v = env_get(nm);
    if (!v) { set_err(ERROR_ENVVAR_NOT_FOUND); return 0; }
    DWORD n = (DWORD)utf8_to_utf16(v, strlen(v), NULL, 0);
    if (n + 1 > size) return n + 1;
    utf8_to_utf16(v, strlen(v), buf, size);
    buf[n] = 0;
    return n;
}

static BOOL WINAPI SetEnvironmentVariableA(const char *n, const char *v) { return env_set(n, v); }
static BOOL WINAPI SetEnvironmentVariableW(const wchar *n, const wchar *v)
{
    char nm[256], *val = NULL;
    size_t k = utf16_to_utf8(n, wcslen(n), nm, sizeof nm - 1); nm[k] = 0;
    if (v) {
        size_t l = wcslen(v);
        val = proc_alloc(l * 3 + 1);
        if (!val) return FALSE;
        k = utf16_to_utf8(v, l, val, l * 3); val[k] = 0;
    }
    BOOL r = env_set(nm, val);
    proc_free(val);
    return r;
}
static char *WINAPI GetEnvironmentStringsA(void)
{
    char *c = proc_alloc(env_len + 1);
    if (c) memcpy(c, env_strings(), env_len);
    return c;
}
static wchar *env_wide(void)
{
    wchar *w = proc_alloc((env_len + 2) * 2);
    if (!w) return NULL;
    size_t n = utf8_to_utf16(env_strings(), env_len, w, env_len + 1);
    w[n] = 0;
    return w;
}
static wchar *WINAPI GetEnvironmentStringsW(void) { return env_wide(); }
static BOOL WINAPI FreeEnvironmentStrings(void *p) { proc_free(p); return TRUE; }

void *WINAPI RtlPcToFileHeader(void *pc, void **base);

void k32_init(void)
{
    env_init();
}

/* ==== export tables ====================================================== */
#define E(f) { #f, (void *)f }
void *WINAPI RtlLookupFunctionEntry(u64 pc, u64 *base, void *h);
void *WINAPI RtlVirtualUnwind(u32, u64, u64, void *, void *, void **, u64 *, void *);
void  WINAPI RtlUnwindEx(u64, u64, void *, u64, void *, void *);
void  WINAPI RtlUnwind(u64, u64, void *, u64);
void *WINAPI AddVectoredExceptionHandler(u32 first, void *fn);
u32   WINAPI RemoveVectoredExceptionHandler(void *h);
int   WINAPI RtlAddFunctionTable(void *t, u32 count, u64 base);
int   WINAPI RtlDeleteFunctionTable(void *t);

const export_t kernel32_exports[] = {
    E(AcquireSRWLockExclusive), { "AcquireSRWLockShared", (void *)AcquireSRWLockExclusive }, E(AddVectoredExceptionHandler),
    E(CloseHandle), E(CreateEventA), E(CreateEventExW), E(CreateEventW), E(CreateFileA), E(CreateFileW),
    E(CreateMutexA), E(CreateMutexW), E(CreateProcessA), E(CreateProcessW), E(CreateSemaphoreA), E(CreateSemaphoreW),
    E(CreateThread), E(DecodePointer), E(DeleteCriticalSection), E(DuplicateHandle), E(EncodePointer),
    E(EnterCriticalSection), E(ExitProcess), E(ExitThread), E(FlushFileBuffers),
    { "FlsAlloc", (void *)FlsAlloc }, { "FlsFree", (void *)TlsFree }, { "FlsGetValue", (void *)TlsGetValue },
    { "FlsSetValue", (void *)TlsSetValue },
    { "FreeEnvironmentStringsA", (void *)FreeEnvironmentStrings }, { "FreeEnvironmentStringsW", (void *)FreeEnvironmentStrings },
    E(FreeLibrary), E(GetACP), E(GetCPInfo), E(GetCommandLineA), E(GetCommandLineW), E(GetConsoleCP),
    E(GetConsoleMode), E(GetConsoleScreenBufferInfo), { "GetConsoleOutputCP", (void *)GetConsoleCP }, E(GetCurrentProcess),
    E(GetCurrentProcessId), E(GetCurrentProcessorNumber), E(GetCurrentThread), E(GetCurrentThreadId),
    E(GetEnvironmentStringsA), E(GetEnvironmentStringsW), { "GetEnvironmentStrings", (void *)GetEnvironmentStringsA },
    E(GetEnvironmentVariableA), E(GetEnvironmentVariableW), E(GetExitCodeProcess), E(GetExitCodeThread),
    E(GetFileType), E(GetLastError),
    { "GetLocalTime", (void *)GetSystemTime }, E(GetModuleFileNameA), E(GetModuleFileNameW),
    E(GetModuleHandleA), E(GetModuleHandleExW), E(GetModuleHandleW), { "GetNativeSystemInfo", (void *)GetSystemInfo },
    E(GetOEMCP), E(GetProcAddress), E(GetProcessHeap), E(GetProcessId), E(GetStartupInfoA), E(GetStartupInfoW), E(GetStdHandle),
    E(GetSystemInfo), E(GetSystemTime), E(GetSystemTimeAsFileTime),
    { "GetSystemTimePreciseAsFileTime", (void *)GetSystemTimeAsFileTime }, E(GetThreadId), E(GetThreadPriority),
    E(GetTickCount), E(GetTickCount64),
    E(GetTimeZoneInformation), E(GetVersion), E(GetVersionExA), { "GetVersionExW", (void *)GetVersionExA },
    E(GlobalAlloc), E(GlobalFree), E(HeapAlloc), E(HeapCreate), E(HeapDestroy), E(HeapFree), E(HeapReAlloc),
    E(HeapSetInformation), E(HeapSize), E(HeapValidate),
    E(InitOnceExecuteOnce), E(InitOnceInitialize), E(InitializeConditionVariable),
    E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(InitializeCriticalSectionEx),
    E(InitializeSRWLock), E(InitializeSListHead), E(InterlockedFlushSList), E(IsDBCSLeadByte), E(IsDBCSLeadByteEx),
    E(IsDebuggerPresent), E(IsProcessorFeaturePresent), E(IsValidCodePage), E(LeaveCriticalSection),
    E(LoadLibraryA), E(LoadLibraryExA), E(LoadLibraryExW), E(LoadLibraryW), E(LocalAlloc), E(LocalFree),
    E(MultiByteToWideChar), E(OutputDebugStringA), E(OutputDebugStringW), E(PulseEvent),
    E(QueryPerformanceCounter), E(QueryPerformanceFrequency), E(RaiseException), E(ReadConsoleA), E(ReadConsoleW),
    E(ReadFile), E(ReleaseMutex), E(ReleaseSemaphore), E(ReleaseSRWLockExclusive),
    { "ReleaseSRWLockShared", (void *)ReleaseSRWLockExclusive }, E(RemoveVectoredExceptionHandler), E(ResetEvent),
    E(ResumeThread), E(RtlAddFunctionTable), E(RtlCaptureContext), E(RtlDeleteFunctionTable), E(RtlLookupFunctionEntry),
    E(RtlPcToFileHeader), E(RtlUnwind), E(RtlUnwindEx), E(RtlVirtualUnwind),
    E(SetConsoleCP), E(SetConsoleCtrlHandler), E(SetConsoleMode), { "SetConsoleOutputCP", (void *)SetConsoleCP },
    E(SetConsoleTextAttribute), E(SetConsoleTitleA), E(SetEnvironmentVariableA), E(SetEnvironmentVariableW), E(SetEvent),
    E(SetFilePointer), E(SetLastError), E(SetStdHandle), E(SetThreadAffinityMask), E(SetThreadPriority),
    E(SetUnhandledExceptionFilter), E(Sleep), E(SleepConditionVariableCS), E(SleepConditionVariableSRW), E(SleepEx),
    E(SuspendThread), E(SwitchToThread), E(TerminateProcess), E(TerminateThread), E(TlsAlloc), E(TlsFree), E(TlsGetValue),
    E(TlsSetValue), E(TryAcquireSRWLockExclusive), { "TryAcquireSRWLockShared", (void *)TryAcquireSRWLockExclusive },
    E(TryEnterCriticalSection), E(UnhandledExceptionFilter),
    E(VirtualAlloc), E(VirtualFree), E(VirtualProtect), E(VirtualQuery),
    E(WaitForMultipleObjects), E(WaitForMultipleObjectsEx), E(WaitForSingleObject), E(WaitForSingleObjectEx),
    E(WaitOnAddress), E(WakeAllConditionVariable), E(WakeByAddressAll), E(WakeByAddressSingle), E(WakeConditionVariable),
    E(WideCharToMultiByte), E(WriteConsoleA), E(WriteConsoleW), E(WriteFile),
    { "RtlGetLastWin32Error", (void *)GetLastError }, { "RtlSetLastWin32Error", (void *)SetLastError },
    { NULL, NULL }
};
