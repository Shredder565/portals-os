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
#include "files.h"                              /* the file API lives in files.c */
#include "kio.h"                                /* handles, waiting, processes: kio.c, proc.c */

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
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
/* Beep: a tone through the kernel mixer (core/win32/winmm/wave_abi.h, system
 * call 0x1C07); returns when it has been played. Without sound it just waits. */
USER_SYSCALL(NtPortalsBeep, 0x1C07);
static BOOL WINAPI Beep(DWORD freq, DWORD ms)
{
    proc_flush_stdout();
    if (freq < 37 || freq > 32767) { set_err(87); return FALSE; }
    if (KCALL(NtPortalsBeep, KA(freq), KA(ms), 0) != 0) sys_sleep(ms);
    return TRUE;
}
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
/* GetTimeZoneInformation: k32x.c (the time zone from KUSER_SHARED_DATA and the registry) */

/* ==== console and standard handles ====================================== */
static HANDLE WINAPI GetStdHandle(DWORD n)
{
    int i = -10 - (int)n;                      /* STD_INPUT_HANDLE -10, OUTPUT -11, ERROR -12 */
    if (i >= 0 && i < 3) return (HANDLE)std_handle(i);
    set_err(ERROR_INVALID_HANDLE);
    return INVALID_HANDLE;
}
static BOOL WINAPI SetStdHandle(DWORD n, HANDLE h)
{
    int i = -10 - (int)n;
    if (i < 0 || i > 2) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    proc_flush_stdout();
    STD_HANDLE(i) = (uptr)h;
    return TRUE;
}
static BOOL WINAPI SetStdHandleEx(DWORD n, HANDLE h, HANDLE *old) { if (old) *old = GetStdHandle(n); return SetStdHandle(n, h); }

static int out_fd(HANDLE h) { return h == H_STDOUT || h == (HANDLE)0x10C ? 1 : h == H_STDERR ? 2 : 0; }

static BOOL WINAPI WriteConsoleA(HANDLE h, const void *buf, DWORD n, DWORD *written, void *r)
{
    (void)r;
    int fd = out_fd(h);
    if (written) *written = 0;
    if (!fd) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    proc_flush_stdout();
    sys_write(KA(fd), buf, n);
    if (written) *written = n;
    return TRUE;
}

static BOOL WINAPI WriteConsoleW(HANDLE h, const wchar *buf, DWORD n, DWORD *written, void *r)
{
    (void)r;
    static u16 high;                           /* a surrogate pair may come in two calls */
    int fd = out_fd(h);
    if (written) *written = 0;
    if (!fd) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    proc_flush_stdout();
    char tmp[1024];
    wchar w[256];
    for (DWORD i = 0; i < n; ) {
        DWORD k = 0;
        if (high) { w[k++] = high; high = 0; }
        while (i < n && k < 256) w[k++] = buf[i++];
        if (w[k - 1] >= 0xD800 && w[k - 1] < 0xDC00) high = w[--k];
        if (k) sys_write(KA(fd), tmp, utf16_to_utf8(w, k, tmp, sizeof tmp));
    }
    if (written) *written = n;
    return TRUE;
}

/* console input, modes, Ctrl+C handlers: conin.c */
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
int toolhelp_close(void *h) __attribute__((weak));
void ntfile_closed(u64 h);                                 /* ntfile.c */
static BOOL WINAPI CloseHandle(HANDLE h)
{
    if (h == H_STDIN || h == H_STDOUT || h == H_STDERR || h == (HANDLE)0x10C || h == H_HEAP || h == (HANDLE)~0ull || h == (HANDLE)~1ull) return TRUE;
    if ((uptr)h >= 0x100000 && toolhelp_close && toolhelp_close(h)) return TRUE;   /* a toolhelp snapshot (win32/psapi) */
    ntfile_closed((uptr)h);
    if (sys_close(KA(h)) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}



/* ==== process, startup, errors ========================================== */
void WINAPI ExitProcess(u32 code) { proc_exit((int)code); }

static BOOL WINAPI TerminateProcess(HANDLE h, u32 code)
{
    if (h == (HANDLE)~0ull) { cur->exiting = 1; proc_flush_stdout(); sys_exit_process(code); }
    if (sys_terminate(KA(h), code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}

static char  *WINAPI GetCommandLineA(void) { return cur->cmdline; }
static wchar *WINAPI GetCommandLineW(void) { return cur->cmdlineW; }
static DWORD  WINAPI GetLastError(void) { return TEB_LAST_ERROR(teb()); }
static void   WINAPI SetLastError(DWORD e) { set_err(e); }
static HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)~0ull; }
static HANDLE WINAPI GetCurrentThread(void) { return (HANDLE)~1ull; }
static DWORD  WINAPI GetCurrentProcessId(void) { return (DWORD)TEB_PID(teb()); }
static DWORD  WINAPI GetCurrentThreadId(void) { return (DWORD)TEB_TID(teb()); }
static BOOL   WINAPI IsDebuggerPresent(void) { return FALSE; }
static void  *WINAPI EncodePointer(void *p) { return p; }
static void  *WINAPI DecodePointer(void *p) { return p; }

void *WINAPI SetUnhandledExceptionFilter(void *f);
long  WINAPI UnhandledExceptionFilter(void *e);

typedef struct {
    u32 cb; PAD64(pad0) char *lpReserved, *lpDesktop, *lpTitle;
    u32 dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    u16 wShowWindow, cbReserved2; PAD64(pad1) u8 *lpReserved2; HANDLE hStdInput, hStdOutput, hStdError;
} STARTUPINFO;                                   /* same layout for A and W */
static void startup_info(STARTUPINFO *si)
{
    u8 *pp = PEB_PARAMS(cur->peb);        /* what CreateProcess was given */
    memset(si, 0, sizeof *si);
    si->cb = sizeof *si;
    si->dwFlags = PP_FLAGS(pp);
    si->wShowWindow = (u16)PP_SHOW(pp);
    si->cbReserved2 = PP_LEN(pp, PP_RUNTIME);
    si->lpReserved2 = (u8 *)PP_BUF(pp, PP_RUNTIME);
    si->hStdInput = (HANDLE)std_handle(0); si->hStdOutput = (HANDLE)std_handle(1); si->hStdError = (HANDLE)std_handle(2);
}
static void WINAPI GetStartupInfoW(STARTUPINFO *si)
{
    u8 *pp = PEB_PARAMS(cur->peb);
    static const wchar none[1];
    startup_info(si);
    wchar *t = PP_BUF(pp, PP_TITLE);
    si->lpTitle = t ? (char *)t : (char *)cur->cmdlineW;
    si->lpDesktop = (char *)L"WinSta0\\Default";
    si->lpReserved = (char *)none;
}
static void WINAPI GetStartupInfoA(STARTUPINFO *si)
{
    startup_info(si);
    static char *title;                                    /* the same as GetStartupInfoW's, in UTF-8 */
    const wchar *t = PP_BUF(PEB_PARAMS(cur->peb), PP_TITLE);
    if (t && !title) { size_t n = wcslen(t), k = utf16_to_utf8(t, n, NULL, 0); char *c = proc_alloc(k + 1); if (c) { utf16_to_utf8(t, n, c, k); c[k] = 0; title = c; } }
    si->lpTitle = title ? title : cur->path; si->lpDesktop = (char *)"WinSta0\\Default"; si->lpReserved = (char *)"";
}

/* GetSystemInfo, GetVersion(Ex), VerifyVersionInfo: k32x.c (Windows 11, 10.0.22631) */

/* ==== memory ============================================================= */
static HANDLE WINAPI GetProcessHeap(void) { return H_HEAP; }
/* A private heap is a list of blocks of the process heap, so that HeapDestroy can free them all. */
#define PH_MAGIC 0x50414548u
#define PB_MAGIC 0x4B4C4250504F5254ull
typedef struct pblock { struct pblock *next, *prev; struct pheap *heap; u64 magic;
#ifdef __i386__
                        u64 pad;
#endif
                      } pblock;     /* in front of each block: 32 bytes */
_Static_assert(sizeof(pblock) == 32, "heap blocks");
typedef struct pheap { u32 magic, flags; ulock_t lock; pblock *first; size_t used, max; } pheap;
static pheap *private_heap(HANDLE h) { pheap *ph = (pheap *)h; return h && h != H_HEAP && !(KA(h) & 15) && KA(h) > 0x100000 && ph->magic == PH_MAGIC ? ph : NULL; }
static pblock *block_of(pheap *ph, void *p) { pblock *b = (pblock *)p - 1; return p && !((uptr)p & 15) && b->magic == PB_MAGIC && b->heap == ph ? b : NULL; }
static void ph_link(pheap *ph, pblock *b)
{
    b->heap = ph; b->magic = PB_MAGIC; b->prev = NULL;
    ulock(&ph->lock);
    b->next = ph->first;
    if (b->next) b->next->prev = b;
    ph->first = b;
    uunlock(&ph->lock);
}
static void ph_unlink(pheap *ph, pblock *b)
{
    ulock(&ph->lock);
    if (b->prev) b->prev->next = b->next; else ph->first = b->next;
    if (b->next) b->next->prev = b->prev;
    uunlock(&ph->lock);
    b->magic = 0;
}
static HANDLE WINAPI HeapCreate(DWORD o, size_t i, size_t m)
{
    (void)i;
    pheap *ph = proc_alloc(sizeof *ph);
    if (!ph) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    memset(ph, 0, sizeof *ph);
    ph->magic = PH_MAGIC; ph->flags = o; ph->max = m;
    return (HANDLE)ph;
}
static BOOL WINAPI HeapDestroy(HANDLE h)
{
    pheap *ph = private_heap(h);
    if (!ph) { if (h != H_HEAP) set_err(ERROR_INVALID_HANDLE); return FALSE; }
    ph->magic = 0;
    for (pblock *b = ph->first, *n; b; b = n) { n = b->next; b->magic = 0; proc_free(b); }
    proc_free(ph);
    return TRUE;
}

static void *WINAPI HeapAlloc(HANDLE h, DWORD flags, size_t n)
{
    pheap *ph = private_heap(h);
    void *p;
    if (ph) {
        pblock *b = n > ~(size_t)0 - 4096 || (ph->max && n > ph->max) ? NULL : proc_alloc(n + sizeof *b);
        if (b) ph_link(ph, b);
        p = b ? b + 1 : NULL;
        flags |= ph->flags & 4;
    } else p = proc_alloc(n);
    if (!p) { set_err(ERROR_NOT_ENOUGH_MEMORY); if (flags & 4) RaiseException(0xC0000017, 0, 0, NULL); return NULL; }   /* HEAP_GENERATE_EXCEPTIONS */
    if (flags & 0x8) memset(p, 0, n);             /* HEAP_ZERO_MEMORY */
    return p;
}
static BOOL WINAPI HeapFree(HANDLE h, DWORD flags, void *p)
{
    (void)flags;
    pheap *ph = private_heap(h);
    if (!p) return TRUE;
    if (ph) {
        pblock *b = block_of(ph, p);
        if (!b) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
        ph_unlink(ph, b);
        proc_free(b);
    } else proc_free(p);
    return TRUE;
}
static size_t WINAPI HeapSize(HANDLE h, DWORD f, void *p)
{
    (void)f;
    pheap *ph = private_heap(h);
    if (ph) { pblock *b = block_of(ph, p); return b ? proc_size(b) - sizeof *b : ~(size_t)0; }
    return proc_owns(p) ? proc_size(p) : ~(size_t)0;
}
static void *WINAPI HeapReAlloc(HANDLE h, DWORD flags, void *p, size_t n)
{
    pheap *ph = private_heap(h);
    pblock *b = ph ? block_of(ph, p) : NULL;
    if (ph ? !b : !proc_owns(p)) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    size_t old = HeapSize(h, 0, p);
    void *q = p;
    if (ph ? !proc_resize(b, n + sizeof *b) : !proc_resize(p, n)) {
        q = NULL;
        if (!(flags & 0x10) && (q = HeapAlloc(h, 0, n))) { memcpy(q, p, old < n ? old : n); HeapFree(h, 0, p); }   /* REALLOC_IN_PLACE_ONLY */
        if (!q) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    }
    if ((flags & 0x8) && n > old) memset((u8 *)q + old, 0, n - old);
    return q;
}
static BOOL   WINAPI HeapValidate(HANDLE h, DWORD f, void *p) { (void)f; return !p || HeapSize(h, 0, p) != ~(size_t)0; }
static BOOL   WINAPI HeapSetInformation(HANDLE h, int c, void *i, size_t l) { (void)h; (void)c; (void)i; (void)l; return TRUE; }

static void *WINAPI LocalAlloc(u32 flags, size_t n) { return HeapAlloc(H_HEAP, (flags & 0x40) ? 8 : 0, n); }
static void *WINAPI LocalFree(void *p) { proc_free(p); return NULL; }
static void *WINAPI GlobalAlloc(u32 flags, size_t n) { return LocalAlloc(flags, n); }
static void *WINAPI GlobalFree(void *p) { return LocalFree(p); }

static void *WINAPI VirtualAlloc(void *addr, size_t size, DWORD type, DWORD prot)
{
    if (type & 0x01080000) return addr;                                      /* MEM_RESET, MEM_RESET_UNDO: a hint */
    if (type & 0x20000000) { set_err(1314); return NULL; }                   /* MEM_LARGE_PAGES: needs a privilege nobody has here */
    u64 r = sys_vm_alloc(KA(addr), size, type & 0x3000, prot & 0x1FF);
    if (!r && !addr && (type & 0x1000)) { set_err(1455); return NULL; }     /* ERROR_COMMITMENT_LIMIT */
    if (!r) set_err(addr ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
    return (void *)r;
}

static BOOL WINAPI VirtualFree(void *addr, size_t size, DWORD type)
{
    if (sys_vm_free(KA(addr), size, type) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}

/* The mingw-w64 runtime uses this to patch its read-only data at startup. */
static BOOL WINAPI VirtualProtect(void *a, size_t n, DWORD prot, DWORD *old)
{
    u32 o = 0;
    if (sys_vm_protect(KA(a), n, prot, &o) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (old) *old = o;
    return TRUE;
}

typedef struct {
    void *BaseAddress, *AllocationBase; u32 AllocationProtect; PAD64(PartitionId)
    size_t RegionSize; u32 State, Protect, Type; PAD64(pad2)
} MBI;
_Static_assert(sizeof(MBI) == ON64(48, 28), "MEMORY_BASIC_INFORMATION size");
/* MEMORY_BASIC_INFORMATION for the program: 1 = done (also VirtualQueryEx, NtQueryVirtualMemory) */
int mbi_out(const u64 *k, void *out)                                /* k: as the kernel gives it, the 64-bit layout */
{
    MBI *m = out;
#ifdef __i386__
    m->BaseAddress = (void *)k[0]; m->AllocationBase = (void *)k[1]; m->AllocationProtect = (u32)k[2];
    m->RegionSize = (u32)k[3]; m->State = (u32)k[4]; m->Protect = (u32)(k[4] >> 32); m->Type = (u32)k[5];
#else
    memcpy(m, k, sizeof *m);
#endif
    return 1;
}
static size_t WINAPI VirtualQuery(const void *addr, MBI *m, size_t len)
{
    if (len < sizeof(MBI)) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    u64 b[6];
    if (sys_vm_query(KA(addr), b) == ~0ull) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    mbi_out(b, m);
    return sizeof *m;
}

/* ==== modules ============================================================
 * LoadLibrary*, GetProcAddress, FreeLibrary, GetModuleHandle*,
 * GetModuleFileName* ... live in ldr.c (the DLL loader). */

/* ==== thread-local storage =============================================== */
#define TLS_MAX (64 + 1024)
static u64 tls_used[TLS_MAX / 64];        /* 64 slots in the TEB, 1024 more in TlsExpansionSlots */
static ulock_t tls_lock;
static uptr *tls_slot(u8 *t, u32 i, int make)
{
    if (i < 64) return (uptr *)(t + ON64(0x1480, 0xE10)) + i;               /* TEB.TlsSlots */
    uptr **x = (uptr **)(t + ON64(0x1780, 0xF94));                          /* TEB.TlsExpansionSlots */
    if (!*x && make) { uptr *n = proc_alloc(1024 * sizeof *n); if (n) memset(n, 0, 1024 * sizeof *n); *x = n; }
    return *x ? *x + (i - 64) : NULL;
}
void tls_thread_exit(void) { uptr **x = (uptr **)(teb() + ON64(0x1780, 0xF94)), *p = *x; *x = NULL; proc_free(p); }
static void tls_zero(u8 *t, void *i) { uptr *s = tls_slot(t, *(u32 *)i, 0); if (s) *s = 0; }

static DWORD WINAPI TlsAlloc(void)
{
    DWORD r = 0xFFFFFFFF;                  /* TLS_OUT_OF_INDEXES */
    ulock(&tls_lock);
    for (u32 i = 0; i < TLS_MAX; i++)
        if (!(tls_used[i / 64] & (1ull << (i % 64)))) {
            if (!tls_slot(teb(), i, 1)) break;
            tls_used[i / 64] |= 1ull << (i % 64);
            r = i;
            break;
        }
    uunlock(&tls_lock);
    if (r == 0xFFFFFFFF) set_err(259); else ldr_each_thread(tls_zero, &r);     /* it begins as 0 in every thread */
    return r;
}
static void *WINAPI TlsGetValue(DWORD i)
{
    if (i >= TLS_MAX) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    uptr *s = tls_slot(teb(), i, 0);
    set_err(0);
    return s ? (void *)*s : NULL;
}
static void *WINAPI TlsGetValue2(DWORD i) { uptr *s = i < TLS_MAX ? tls_slot(teb(), i, 0) : NULL; return s ? (void *)*s : NULL; }
static BOOL WINAPI TlsSetValue(DWORD i, void *v)
{
    uptr *s = i < TLS_MAX ? tls_slot(teb(), i, 1) : NULL;
    if (!s) { set_err(i < TLS_MAX ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER); return FALSE; }
    *s = (uptr)v;
    return TRUE;
}
static BOOL WINAPI TlsFree(DWORD i)
{
    if (i >= TLS_MAX || !(tls_used[i / 64] & (1ull << (i % 64)))) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    ulock(&tls_lock);
    tls_used[i / 64] &= ~(1ull << (i % 64));
    uunlock(&tls_lock);
    return TRUE;
}

/* ==== critical sections, SRW locks, condition variables, InitOnce ========
 * All in user mode on the kernel's futex (WaitOnAddress); the kernel is only
 * entered when a thread really has to wait. */
typedef struct {
    void *DebugInfo;
    volatile s32 LockCount;               /* our futex word: 0 free, 1 locked, 2 locked + waiters */
    s32 RecursionCount;
    volatile uptr OwningThread;           /* thread id */
    void *LockSemaphore;
    uptr SpinCount;
} CRITICAL_SECTION;
_Static_assert(sizeof(CRITICAL_SECTION) == ON64(40, 24), "CRITICAL_SECTION size");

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

/* SRW lock: one pointer, 0 = free. v: the writer's bit or the number of readers; w: threads
 * that wait (they sleep on v). In 32-bit programs each has 16 bits. */
#ifdef __i386__
typedef u16 srw_t;
#define SRW_WRITER ((srw_t)0x8000u)
#else
typedef u32 srw_t;
#define SRW_WRITER 0x80000000u
#endif
typedef struct { volatile srw_t v, w; } SRWLOCK;
static void WINAPI InitializeSRWLock(SRWLOCK *l) { l->v = 0; l->w = 0; }
static BOOL WINAPI TryAcquireSRWLockExclusive(SRWLOCK *l)
{
    srw_t z = 0;
    return __atomic_compare_exchange_n(&l->v, &z, SRW_WRITER, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static BOOL WINAPI TryAcquireSRWLockShared(SRWLOCK *l)
{
    srw_t v = l->v;
    while (!(v & SRW_WRITER)) if (__atomic_compare_exchange_n(&l->v, &v, (srw_t)(v + 1), 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return TRUE;
    return FALSE;
}
static void srw_wait(SRWLOCK *l, u32 busy)          /* until v changes, if it is still as it was */
{
    __atomic_add_fetch(&l->w, 1, __ATOMIC_SEQ_CST);
    sys_futex_wait(&l->v, busy, sizeof l->v, INFINITE);
    __atomic_sub_fetch(&l->w, 1, __ATOMIC_SEQ_CST);
}
static void WINAPI AcquireSRWLockExclusive(SRWLOCK *l)
{
    for (int spin = 0; !TryAcquireSRWLockExclusive(l); spin++) {
        if (spin < 40) { __asm__ volatile("pause"); continue; }
        u32 v = l->v;
        if (v) srw_wait(l, v);
    }
}
static void WINAPI AcquireSRWLockShared(SRWLOCK *l)
{
    for (int spin = 0; !TryAcquireSRWLockShared(l); spin++) {
        if (spin < 40) { __asm__ volatile("pause"); continue; }
        u32 v = l->v;
        if (v & SRW_WRITER) srw_wait(l, v);
    }
}
static void WINAPI ReleaseSRWLockExclusive(SRWLOCK *l)
{
    __atomic_store_n(&l->v, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&l->w, __ATOMIC_SEQ_CST)) sys_futex_wake(&l->v, 1);
}
static void WINAPI ReleaseSRWLockShared(SRWLOCK *l)
{
    if (!__atomic_sub_fetch(&l->v, 1, __ATOMIC_SEQ_CST) && __atomic_load_n(&l->w, __ATOMIC_SEQ_CST)) sys_futex_wake(&l->v, 1);
}

/* Condition variable: a sequence number to wait on. */
typedef struct { volatile u32 seq; PAD64(pad) } CONDITION_VARIABLE;
static void WINAPI InitializeConditionVariable(CONDITION_VARIABLE *c) { memset(c, 0, sizeof *c); }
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
static void srws_unlock(void *l) { ReleaseSRWLockShared(l); }
static void srws_lock(void *l) { AcquireSRWLockShared(l); }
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
    if (flags & 1) return cv_wait(c, ms, srws_unlock, srws_lock, l);       /* CONDITION_VARIABLE_LOCKMODE_SHARED */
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
typedef struct { volatile uptr v; } INIT_ONCE;
typedef BOOL (WINAPI *init_once_fn)(INIT_ONCE *, void *, void **);
static void WINAPI InitOnceInitialize(INIT_ONCE *o) { o->v = 0; }
static BOOL WINAPI InitOnceExecuteOnce(INIT_ONCE *o, init_once_fn fn, void *param, void **ctx)
{
    for (;;) {
        uptr v = o->v;
        if ((v & 3) == 2) { if (ctx) *ctx = (void *)(v & ~(uptr)3); return TRUE; }
        uptr z = 0;
        if (v == 0 && __atomic_compare_exchange_n(&o->v, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            void *c = NULL;
            BOOL ok = fn(o, param, &c);
            __atomic_store_n(&o->v, ok ? (((uptr)c & ~(uptr)3) | 2) : 0, __ATOMIC_RELEASE);
            sys_futex_wake((void *)&o->v, 1);
            if (ok && ctx) *ctx = c;
            return ok;
        }
        if ((v & 3) == 1) sys_futex_wait(&o->v, v, sizeof o->v, INFINITE);
    }
}


static BOOL WINAPI InitOnceBeginInitialize(INIT_ONCE *o, DWORD flags, BOOL *pending, void **ctx)
{
    for (;;) {
        uptr v = o->v, z = 0;
        if ((v & 3) == 2) { *pending = FALSE; if (ctx) *ctx = (void *)(v & ~(uptr)3); return TRUE; }
        if (flags & 1) { set_err(31); return FALSE; }                    /* INIT_ONCE_CHECK_ONLY: not done */
        if (flags & 2) { *pending = TRUE; return TRUE; }                 /* INIT_ONCE_ASYNC: whoever completes first wins */
        if (v == 0 && __atomic_compare_exchange_n(&o->v, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { *pending = TRUE; return TRUE; }
        if ((v & 3) == 1) sys_futex_wait(&o->v, v, sizeof o->v, INFINITE);
    }
}
static BOOL WINAPI InitOnceComplete(INIT_ONCE *o, DWORD flags, void *ctx)
{
    uptr done = flags & 4 ? 0 : (((uptr)ctx & ~(uptr)3) | 2), was = flags & 2 ? 0 : 1;      /* INIT_ONCE_INIT_FAILED, INIT_ONCE_ASYNC */
    if (!__atomic_compare_exchange_n(&o->v, &was, done, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { set_err(31); return FALSE; }
    sys_futex_wake((void *)&o->v, 1);
    return TRUE;
}

/* ==== threads ============================================================= */
void WINAPI thread_exit_current(u32 code);
typedef u32 (WINAPI *thread_fn)(void *);

static HANDLE WINAPI CreateThread(void *sa, size_t stack, thread_fn fn, void *param, DWORD flags, DWORD *tid)
{
    u32 t = 0;
    u64 dflt = *(uptr *)(cur->image + *(u32 *)(cur->image + 0x3C) + 24 + 72);      /* the program's SizeOfStackReserve */
    if (!(flags & 0x10000) || !stack) stack = stack > dflt ? stack : dflt;          /* STACK_SIZE_PARAM_IS_A_RESERVATION */
    u64 h = create_thread(KA(fn), KA(param), stack, flags, &t);
    if (h && sa_inherits(sa)) kio_inherit(h);
    if (!h) { set_err(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (tid) *tid = t;
    return (HANDLE)h;
}
static void WINAPI ExitThread(DWORD code) { thread_exit_current(code); }
static BOOL WINAPI TerminateThread(HANDLE h, DWORD code)
{
    if (sys_terminate(KA(h), code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
static BOOL WINAPI GetExitCodeThread(HANDLE h, DWORD *code)
{
    if (sys_exit_code(KA(h), code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
static DWORD WINAPI GetThreadId(HANDLE h) { return h == (HANDLE)~1ull ? GetCurrentThreadId() : (DWORD)sys_get_id(KA(h)); }
static DWORD WINAPI GetProcessId(HANDLE h) { return h == (HANDLE)~0ull ? GetCurrentProcessId() : (DWORD)sys_get_id(KA(h)); }
static DWORD WINAPI ResumeThread(HANDLE h) { return (DWORD)sys_suspend(KA(h), 1); }
static DWORD WINAPI SuspendThread(HANDLE h) { return (DWORD)sys_suspend(KA(h), 0); }
static BOOL WINAPI SetThreadPriority(HANDLE h, int prio) { return sys_priority(KA(h), 1, prio) != ~0ull; }
static int WINAPI GetThreadPriority(HANDLE h) { return (int)(s64)sys_priority(KA(h), 0, 0); }
static DWORD WINAPI GetCurrentProcessorNumber(void) { return (DWORD)sys_proc_info(1); }
static BOOL WINAPI SetThreadAffinityMask(HANDLE h, uptr mask) { (void)h; (void)mask; return 1; }

/* ==== waiting and kernel objects ========================================== */
static DWORD wait_objects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, BOOL alertable, HANDLE signal)
{
    proc_flush_stdout();
    if (!n || n > 64) { set_err(ERROR_INVALID_PARAMETER); return WAIT_FAILED_; }
    u64 wide[64];
    for (DWORD i = 0; i < n; i++) wide[i] = KA(hs[i]);
    u64 r = kio_wait(n, wide, all, ms, alertable, KA(signal));
    if (r == WAIT_FAILED_) set_err(ERROR_INVALID_HANDLE);
    return (DWORD)r;
}
static DWORD WINAPI WaitForMultipleObjectsEx(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, BOOL a) { return wait_objects(n, hs, all, ms, a, NULL); }
static DWORD WINAPI WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms) { return wait_objects(n, hs, all, ms, FALSE, NULL); }
static DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) { return wait_objects(1, &h, FALSE, ms, FALSE, NULL); }
static DWORD WINAPI WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL a) { return wait_objects(1, &h, FALSE, ms, a, NULL); }
static DWORD WINAPI SignalObjectAndWait(HANDLE sig, HANDLE h, DWORD ms, BOOL a) { return wait_objects(1, &h, FALSE, ms, a, sig); }
static DWORD WINAPI SleepEx(DWORD ms, BOOL alertable)
{
    proc_flush_stdout();
    if (!alertable) { sys_sleep(ms); return 0; }
    return kio_wait(0, NULL, 0, ms, 1, 0) == 0xC0 ? 0xC0 : 0;                      /* WAIT_IO_COMPLETION */
}

/* Named events, mutexes and semaphores live in the kernel's name table (src/se.c) with a
 * security descriptor (lpSecurityAttributes, or creator + SYSTEM + administrators); opening an
 * existing one is an access check. Global\ and Local\ name the same table. */
#ifdef __i386__
USER_SYSCALL(se_named, 0x1B0B);
USER_SYSCALL(se_open_process, 0x1B0A);
#else
u64 se_named();                                                 /* security.c: SE_SYS_NAMED */
u64 se_open_process();
#endif
void *se_sa_block(const void *sa);
#define SEN_EVENT_ 1
#define SEN_MUTEX_ 2
#define SEN_SEM_ 3
static HANDLE named_create(int type, const wchar *name, u64 a, u64 b, void *sa)
{
    u64 h = 0;
    void *blk = se_sa_block(sa);
    u64 e = KCALL(se_named, KA((0 | type << 8)), KA(name), a, b, KA(blk), KA(&h));
    if (blk) proc_free(blk);
    if ((e == 0 || e == 183) && sa_inherits(sa)) kio_inherit(h);
    set_err((DWORD)e);                                     /* 0, or ERROR_ALREADY_EXISTS with a handle */
    return (e == 0 || e == 183) ? (HANDLE)h : NULL;
}
static HANDLE named_open(int type, DWORD access, const wchar *name)
{
    u64 h = 0;
    if (!name) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    u64 e = KCALL(se_named, KA((1 | type << 8)), KA(name), 0, 0, KA(access), KA(&h));
    if (e) { set_err((DWORD)e); return NULL; }
    return (HANDLE)h;
}
static wchar *name_w(const char *name, wchar *buf, int max)
{
    if (!name) return NULL;
    size_t n = utf8_to_utf16(name, strlen(name), buf, (size_t)max - 1);
    buf[n] = 0;
    return buf;
}
static HANDLE WINAPI CreateEventW(void *sa, BOOL manual, BOOL initial, const wchar *name)
{
    if (name && *name) return named_create(SEN_EVENT_, name, (u64)manual, (u64)initial, sa);
    u64 h = sys_create_event(KA(manual), KA(initial));
    if (h && sa_inherits(sa)) kio_inherit(h);
    set_err(h ? 0 : ERROR_NOT_ENOUGH_MEMORY);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateEventA(void *sa, BOOL manual, BOOL initial, const char *name)
{
    wchar w[128];
    return CreateEventW(sa, manual, initial, name_w(name, w, 128));
}
static HANDLE WINAPI CreateEventExW(void *sa, const wchar *name, DWORD flags, DWORD access)
{
    (void)access;
    return CreateEventW(sa, (flags & 1) != 0, (flags & 2) != 0, name);   /* CREATE_EVENT_MANUAL_RESET, INITIAL_SET */
}
static HANDLE WINAPI OpenEventW(DWORD access, BOOL inherit, const wchar *name) { (void)inherit; return named_open(SEN_EVENT_, access, name); }
static HANDLE WINAPI OpenEventA(DWORD access, BOOL inherit, const char *name) { wchar w[128]; (void)inherit; return named_open(SEN_EVENT_, access, name_w(name, w, 128)); }
static HANDLE WINAPI OpenMutexW(DWORD access, BOOL inherit, const wchar *name) { (void)inherit; return named_open(SEN_MUTEX_, access, name); }
static HANDLE WINAPI OpenMutexA(DWORD access, BOOL inherit, const char *name) { wchar w[128]; (void)inherit; return named_open(SEN_MUTEX_, access, name_w(name, w, 128)); }
static HANDLE WINAPI OpenSemaphoreW(DWORD access, BOOL inherit, const wchar *name) { (void)inherit; return named_open(SEN_SEM_, access, name); }
static HANDLE WINAPI OpenSemaphoreA(DWORD access, BOOL inherit, const char *name) { wchar w[128]; (void)inherit; return named_open(SEN_SEM_, access, name_w(name, w, 128)); }
static HANDLE WINAPI OpenProcess(DWORD access, BOOL inherit, DWORD pid)
{
    u64 h = 0;
    (void)inherit;
    u64 e = KCALL(se_open_process, KA(pid), KA(access), 0, KA(&h));
    if (e) { set_err((DWORD)e); return NULL; }
    return (HANDLE)h;
}
static HANDLE WINAPI OpenThread(DWORD access, BOOL inherit, DWORD tid)
{
    u64 h = 0;
    (void)inherit;
    u64 e = KCALL(se_open_process, KA(tid), KA(access), 1, KA(&h));
    if (e) { set_err((DWORD)e); return NULL; }
    return (HANDLE)h;
}
static BOOL ev_op(HANDLE h, u64 op) { if (sys_event_op(KA(h), op) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; } return TRUE; }
static BOOL WINAPI SetEvent(HANDLE h) { return ev_op(h, 0); }
static BOOL WINAPI ResetEvent(HANDLE h) { return ev_op(h, 1); }
static BOOL WINAPI PulseEvent(HANDLE h) { return ev_op(h, 2); }

static HANDLE WINAPI CreateMutexW(void *sa, BOOL owned, const wchar *name)
{
    if (name && *name) return named_create(SEN_MUTEX_, name, (u64)owned, 0, sa);
    u64 h = sys_create_mutex(KA(owned));
    if (h && sa_inherits(sa)) kio_inherit(h);
    set_err(h ? 0 : ERROR_NOT_ENOUGH_MEMORY);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateMutexA(void *sa, BOOL owned, const char *name) { wchar w[128]; return CreateMutexW(sa, owned, name_w(name, w, 128)); }
static BOOL WINAPI ReleaseMutex(HANDLE h)
{
    if (sys_release_mutex(KA(h)) == ~0ull) { set_err(ERROR_NOT_OWNER); return FALSE; }
    return TRUE;
}
static HANDLE WINAPI CreateSemaphoreW(void *sa, long initial, long max, const wchar *name)
{
    if (name && *name) return named_create(SEN_SEM_, name, (u64)initial, (u64)max, sa);
    u64 h = sys_create_sem(KA(initial), KA(max));
    if (h && sa_inherits(sa)) kio_inherit(h);
    set_err(h ? 0 : ERROR_INVALID_PARAMETER);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateSemaphoreA(void *sa, long initial, long max, const char *name) { wchar w[128]; return CreateSemaphoreW(sa, initial, max, name_w(name, w, 128)); }
static BOOL WINAPI ReleaseSemaphore(HANDLE h, long n, long *prev)
{
    s32 p = 0;
    if (sys_release_sem(KA(h), KA(n), &p) == ~0ull) { set_err(ERROR_TOO_MANY_POSTS); return FALSE; }
    if (prev) *prev = p;
    return TRUE;
}
static HANDLE WINAPI CreateMutexExW(void *sa, const wchar *name, DWORD flags, DWORD access) { (void)access; return CreateMutexW(sa, flags & 1, name); }
static HANDLE WINAPI CreateMutexExA(void *sa, const char *name, DWORD flags, DWORD access) { (void)access; return CreateMutexA(sa, flags & 1, name); }
static HANDLE WINAPI CreateEventExA(void *sa, const char *name, DWORD flags, DWORD access) { (void)access; return CreateEventA(sa, flags & 1, (flags & 2) != 0, name); }
static HANDLE WINAPI CreateSemaphoreExW(void *sa, long i, long m, const wchar *name, DWORD fl, DWORD access) { (void)fl; (void)access; return CreateSemaphoreW(sa, i, m, name); }
static HANDLE WINAPI CreateSemaphoreExA(void *sa, long i, long m, const char *name, DWORD fl, DWORD access) { (void)fl; (void)access; return CreateSemaphoreA(sa, i, m, name); }

/* ==== processes: proc.c =================================================== */
static BOOL WINAPI GetExitCodeProcess(HANDLE h, DWORD *code)
{
    if (h == (HANDLE)~0ull) { *code = 259; return TRUE; }
    if (sys_exit_code(KA(h), code) == ~0ull) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return TRUE;
}
/* ==== text conversion ====================================================
 * MultiByteToWideChar, WideCharToMultiByte, GetACP, GetCPInfo ... are in k32x.c. */
static BOOL WINAPI IsDBCSLeadByte(u8 c) { (void)c; return FALSE; }

/* ==== environment ========================================================
 * The kernel puts the environment (UTF-16) into the process parameters;
 * we keep a UTF-8 copy that SetEnvironmentVariable changes. */
static char *env_block;                    /* "A=1\0B=2\0\0" */
static size_t env_len;                     /* bytes including the final 0 */
static ulock_t env_lock;

static void env_init(void)
{
    u8 *params = PEB_PARAMS(cur->peb);
    wchar *w = PP_ENV(params);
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
    if (!name || !*name || strchr(name + 1, '=')) { set_err(ERROR_INVALID_PARAMETER); return 0; }     /* "=D:" is the current folder of a drive */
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
    static char *old[64];                                  /* getenv() gave out pointers into them: they live a while longer */
    static u32 at;
    proc_free(old[at & 63]);
    old[at++ & 63] = env_block;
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
wchar *env_wide(void)
{
    wchar *w = proc_alloc((env_len + 2) * 2);
    if (!w) return NULL;
    size_t n = utf8_to_utf16(env_strings(), env_len, w, env_len + 1);
    w[n] = 0;
    return w;
}
static wchar *WINAPI GetEnvironmentStringsW(void) { return env_wide(); }
static BOOL WINAPI FreeEnvironmentStrings(void *p) { proc_free(p); return TRUE; }
static BOOL WINAPI SetEnvironmentStringsW(const wchar *b)
{
    size_t n = 0;
    while (b[n] || b[n + 1]) n++;
    char *nb = proc_alloc(n * 3 + 4);
    if (!nb) return FALSE;
    size_t k = utf16_to_utf8(b, n + 1, nb, n * 3 + 2);
    nb[k] = 0;
    ulock(&env_lock);
    char *old = env_block;
    env_block = nb; env_len = k + 1;
    uunlock(&env_lock);
    proc_free(old);
    return TRUE;
}

void *WINAPI RtlPcToFileHeader(void *pc, void **base);

void k32_init(void)
{
    env_init();
}

/* ==== export tables ====================================================== */
#define E(f) { #f, (void *)f }
void *WINAPI RtlLookupFunctionEntry(u64 pc, u64 *base, void *h);
void *WINAPI RtlVirtualUnwind(u32, u64, u64, void *, void *, void **, u64 *, void *);
void  WINAPI RtlUnwindEx(uptr, uptr, void *, uptr, void *, void *);
#ifdef __i386__
u32   WINAPI RtlUnwind(void *, void *, EXCEPTION_RECORD_ *, void *);
#else
void  WINAPI RtlUnwind(uptr, uptr, void *, uptr);
#endif
void *WINAPI AddVectoredExceptionHandler(u32 first, void *fn);
void *WINAPI AddVectoredContinueHandler(u32 first, void *fn);
u32   WINAPI RemoveVectoredContinueHandler(void *h);
u32   WINAPI RemoveVectoredExceptionHandler(void *h);
u8    WINAPI RtlAddFunctionTable(void *t, u32 count, uptr base);
u8    WINAPI RtlInstallFunctionTableCallback(uptr id, uptr base, u32 len, void *cb, void *ctx, const wchar *dll);
u8    WINAPI RtlDeleteFunctionTable(void *t);

const export_t kernel32_exports[] = {
    FILES_EXPORTS                                /* files.c: CreateFileW, ReadFile, FindFirstFileW ... */
    E(AcquireSRWLockExclusive), E(AcquireSRWLockShared), E(AddVectoredExceptionHandler), E(AddVectoredContinueHandler), E(RemoveVectoredContinueHandler),
    E(Beep),
    E(CloseHandle), E(CreateEventA), E(CreateEventExW), E(CreateEventW),
    E(CreateMutexA), E(CreateMutexW), E(OpenEventA), E(OpenEventW), E(OpenMutexA), E(OpenMutexW),
    E(OpenSemaphoreA), E(OpenSemaphoreW), E(OpenProcess), E(OpenThread), E(CreateSemaphoreA), E(CreateSemaphoreW),
    E(CreateThread), E(DecodePointer), E(DeleteCriticalSection), E(EncodePointer),
    E(EnterCriticalSection), E(ExitProcess), E(ExitThread),
    { "FreeEnvironmentStringsA", (void *)FreeEnvironmentStrings }, { "FreeEnvironmentStringsW", (void *)FreeEnvironmentStrings },
    E(GetCommandLineA), E(GetCommandLineW), E(GetConsoleCP),
    E(GetConsoleScreenBufferInfo), { "GetConsoleOutputCP", (void *)GetConsoleCP }, E(GetCurrentProcess),
    E(GetCurrentProcessId), E(GetCurrentProcessorNumber), E(GetCurrentThread), E(GetCurrentThreadId),
    E(GetEnvironmentStringsA), E(GetEnvironmentStringsW), { "GetEnvironmentStrings", (void *)GetEnvironmentStringsA },
    E(GetEnvironmentVariableA), E(GetEnvironmentVariableW), E(GetExitCodeProcess), E(GetExitCodeThread),
    E(GetLastError),
    { "GetLocalTime", (void *)GetSystemTime }, 
    
    E(GetProcessHeap), E(GetProcessId), E(GetStartupInfoA), E(GetStartupInfoW), E(GetStdHandle),
    E(GetSystemTime), E(GetSystemTimeAsFileTime),
    { "GetSystemTimePreciseAsFileTime", (void *)GetSystemTimeAsFileTime }, E(GetThreadId), E(GetThreadPriority),
    E(GetTickCount), E(GetTickCount64),
    
    E(GlobalAlloc), E(GlobalFree), E(HeapAlloc), E(HeapCreate), E(HeapDestroy), E(HeapFree), E(HeapReAlloc),
    E(HeapSetInformation), E(HeapSize), E(HeapValidate),
    E(InitOnceExecuteOnce), E(InitOnceInitialize), E(InitializeConditionVariable),
    E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(InitializeCriticalSectionEx),
    E(InitializeSRWLock), E(IsDBCSLeadByte),
    E(IsDebuggerPresent), E(LeaveCriticalSection),
    E(LocalAlloc), E(LocalFree),
    E(PulseEvent),
    E(QueryPerformanceCounter), E(QueryPerformanceFrequency), E(RaiseException),
    E(ReleaseMutex), E(ReleaseSemaphore), E(ReleaseSRWLockExclusive),
    E(ReleaseSRWLockShared), E(RemoveVectoredExceptionHandler), E(ResetEvent),
    E(ResumeThread), E(RtlCaptureContext), E(RtlPcToFileHeader), E(RtlUnwind),
#ifndef __i386__
    E(RtlAddFunctionTable), E(RtlInstallFunctionTableCallback), E(RtlDeleteFunctionTable), E(RtlLookupFunctionEntry), E(RtlUnwindEx), E(RtlVirtualUnwind),
#endif
   
    E(SetConsoleCP), { "SetConsoleOutputCP", (void *)SetConsoleCP },
    E(SetConsoleTextAttribute), E(SetConsoleTitleA), E(SetEnvironmentVariableA), E(SetEnvironmentVariableW), E(SetEvent),
    E(SetLastError), E(SetStdHandle), E(SetThreadAffinityMask), E(SetThreadPriority),
    E(SetUnhandledExceptionFilter), E(Sleep), E(SleepConditionVariableCS), E(SleepConditionVariableSRW), E(SleepEx),
    E(SuspendThread), E(SwitchToThread), E(TerminateProcess), E(TerminateThread), E(TlsAlloc), E(TlsFree), E(TlsGetValue),
    E(TlsSetValue), E(TryAcquireSRWLockExclusive), E(TryAcquireSRWLockShared),
    E(TryEnterCriticalSection), E(UnhandledExceptionFilter),
    E(VirtualAlloc), E(VirtualFree), E(VirtualProtect), E(VirtualQuery),
    E(WaitForMultipleObjects), E(WaitForMultipleObjectsEx), E(WaitForSingleObject), E(WaitForSingleObjectEx),
    E(WaitOnAddress), E(WakeAllConditionVariable), E(WakeByAddressAll), E(WakeByAddressSingle), E(WakeConditionVariable),
    E(WriteConsoleA), E(WriteConsoleW), E(SetStdHandleEx), E(TlsGetValue2), E(InitOnceBeginInitialize), E(InitOnceComplete), E(SignalObjectAndWait),
    E(CreateMutexExA), E(CreateMutexExW), E(CreateEventExA), E(CreateSemaphoreExA), E(CreateSemaphoreExW), E(SetEnvironmentStringsW),
    { "RtlGetLastWin32Error", (void *)GetLastError }, { "RtlSetLastWin32Error", (void *)SetLastError },
    { NULL, NULL }
};
