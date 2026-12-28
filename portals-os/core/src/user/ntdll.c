/*
 * ntdll.c - the base of portals.dll, running in user mode in every process:
 *
 *   - the loader: ldr_start() is where a process's first thread begins
 *     (the kernel maps the program and portals.dll and jumps here). It
 *     resolves the program's imports against the built-in DLL tables,
 *     sets up static TLS, runs TLS callbacks and calls the entry point;
 *   - thread_start(): where every other thread begins;
 *   - the process heap (HeapAlloc, malloc) on pages from VirtualAlloc;
 *   - console output (line-buffered per thread) and input;
 *   - structured exception handling for x64: the exception dispatcher the
 *     kernel sends CPU exceptions to, RaiseException, RtlLookupFunctionEntry,
 *     RtlVirtualUnwind (the .pdata/.xdata unwind codes), RtlUnwindEx,
 *     vectored handlers, the unhandled-exception filter, and
 *     __C_specific_handler (MSVC __try/__except/__finally). GCC's C++
 *     exceptions (libgcc's unwind-seh) run on exactly these functions.
 */
#include "user.h"

static process cur_proc;
process *cur = &cur_proc;
u64 g_tsc_hz;

u32 current_tid_u(void) { return (u32)TEB_TID(teb()); }


/* ---- futex mutex (Drepper's "mutex 2") ------------------------------------------ */
void ulock(ulock_t *l)
{
    u32 c = 0;
    if (__atomic_compare_exchange_n(&l->v, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(&l->v, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        sys_futex_wait(&l->v, 2, 4, 0xFFFFFFFF);
        c = __atomic_exchange_n(&l->v, 2, __ATOMIC_ACQUIRE);
    }
}

void uunlock(ulock_t *l)
{
    if (__atomic_exchange_n(&l->v, 0, __ATOMIC_RELEASE) == 2) sys_futex_wake(&l->v, 0);
}

/* ---- console ------------------------------------------------------------------- */
void con_write(const char *s, size_t n) { proc_flush_stdout(); sys_write(2, s, n); }      /* always the console: the loader's messages */
void con_puts(const char *s) { con_write(s, strlen(s)); }
int  con_readline(char *buf, int size) { proc_flush_stdout(); return (int)sys_readline(buf, KA(size)); }
void con_set_attr(u8 a) { sys_console(0, a, NULL); }
u8   con_get_attr(void) { return (u8)sys_console(1, 0, NULL); }
void con_get_size(int *c, int *r, int *x, int *y) { int v[4] = { 80, 25, 0, 0 }; sys_console(2, 0, v); *c = v[0]; *r = v[1]; *x = v[2]; *y = v[3]; }
void con_clear(void) { sys_console(3, 0, NULL); }
u64  tick_ms(void) { return sys_time(0); }
u64  filetime_now(void) { return sys_time(1); }
u64  rdtsc_(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((u64)hi << 32) | lo; }

/* Bytes to a standard handle (fd 1 stdout, 2 stderr): the console, or what the program was started
 * with (a file, a pipe). The C runtime's buffer is crtfile.c's; proc_flush_stdout empties it. */
void crtf_flush_console(void);
void proc_flush_stdout(void) { crtf_flush_console(); }
u32 kio_write_all(u64 h, const void *buf, u32 n);          /* kio.c */
void proc_write(int fd, const char *s, size_t n)
{
    proc_flush_stdout();
    u64 h = std_handle(fd);
    if (h == 0x104 || h == 0x108) sys_write(KA(fd), s, n);
    else if (h) kio_write_all(h, s, (u32)n);
}

typedef struct { char b[256]; int n; } kbuf;
static void kout(void *ctx, char c)
{
    kbuf *k = ctx;
    k->b[k->n++] = c;
    if (k->n == (int)sizeof k->b) { con_write(k->b, (size_t)k->n); k->n = 0; }
}

int kprintf(const char *fmt, ...)
{
    kbuf k; k.n = 0;
    va_list ap; va_start(ap, fmt);
    int r = fmt_vformat(kout, &k, fmt, ap);
    va_end(ap);
    if (k.n) con_write(k.b, (size_t)k.n);
    return r;
}

/* ---- the process heap -----------------------------------------------------------
 * Up to 32 KB: size classes (steps of 16 bytes up to 512, then eight per
 * power of two), each with a free list; blocks are cut from 1 MB arenas.
 * There are eight such sets, chosen by thread, so that threads rarely wait
 * for each other. Up to 1 MB: a list of free blocks that merge with their
 * neighbours. Bigger ones are their own VirtualAlloc regions.
 * Every block has 16 bytes in front of it: a magic number with its class,
 * and the size asked for. */
typedef struct { u32 magic; u16 cls, set; u64 req; } bhead;
typedef struct hblock {
    size_t size;                  /* whole block incl. header; big blocks: bytes mapped */
    struct hblock *next;
#ifdef __i386__
    u32 pad[2];
#endif
    bhead h;
} hblock;                         /* 32 bytes */
_Static_assert(sizeof(hblock) == 32 && sizeof(bhead) == 16, "heap headers");
#define MAGIC_FREE  0x46524545u
#define MAGIC_MID   0x55534544u
#define MAGIC_BIG   0x42494721u
#define MAGIC_SMALL 0x534D4C21u
#define ARENA      (1024 * 1024)
#define BIG_LIMIT  (ARENA - 4096)
#define SMALL_MAX  32768u
#define N_CLASSES  80
#define N_SETS     8

static u32 class_of(size_t n)                     /* n: 1 .. SMALL_MAX */
{
    if (n <= 512) return (u32)(n + 15) / 16 - 1;                    /* 16, 32 .. 512 -> 0 .. 31 */
    u32 b = 31 - (u32)__builtin_clz((u32)n - 1);                    /* 512 < n: b >= 9 */
    return 32 + (b - 9) * 8 + (((u32)n - 1) >> (b - 3)) - 8;
}
static u32 class_size(u32 c)
{
    if (c < 32) return (c + 1) * 16;
    u32 b = 9 + (c - 32) / 8, k = (c - 32) % 8;
    return (9 + k) << (b - 3);
}

static struct { ulock_t lock; u8 *at, *end; void *free[N_CLASSES]; char pad[64]; } sets[N_SETS];
static hblock *free_list;
static ulock_t heap_lock;

static void insert_free(hblock *b)
{
    hblock **pp = &free_list;
    while (*pp && *pp < b) pp = &(*pp)->next;
    b->h.magic = MAGIC_FREE;
    b->next = *pp;
    *pp = b;
    if (b->next && (u8 *)b + b->size == (u8 *)b->next) { b->size += b->next->size; b->next = b->next->next; }
    if (pp != &free_list) {
        hblock *prev = (hblock *)((u8 *)pp - __builtin_offsetof(hblock, next));
        if ((u8 *)prev + prev->size == (u8 *)b) { prev->size += b->size; prev->next = b->next; }
    }
}

static void *small_alloc(size_t size)
{
    u32 c = class_of(size ? size : 1), k = (current_tid_u() >> 2) % N_SETS;
    ulock(&sets[k].lock);
    void *p = sets[k].free[c];
    if (p) sets[k].free[c] = *(void **)p;
    else {
        u32 need = class_size(c) + (u32)sizeof(bhead);
        if ((size_t)(sets[k].end - sets[k].at) < need) {            /* (the rest of the old arena is lost: under 32 KB of 1 MB) */
            u8 *a = (u8 *)sys_vm_alloc(0, ARENA, 0x3000, 0x04);
            if (!a) { uunlock(&sets[k].lock); return NULL; }
            sets[k].at = a; sets[k].end = a + ARENA;
        }
        p = sets[k].at + sizeof(bhead);
        sets[k].at += need;
    }
    uunlock(&sets[k].lock);
    bhead *h = (bhead *)p - 1;
    h->magic = MAGIC_SMALL; h->cls = (u16)c; h->set = (u16)k; h->req = size;
    return p;
}

void *proc_alloc(size_t size)
{
    if (size > ON64(1ull << 46, 0xF0000000u)) return NULL;
    if (size <= SMALL_MAX) return small_alloc(size);
    if (size >= BIG_LIMIT) {
        size_t bytes = (size + sizeof(hblock) + 4095) & ~4095ull;
        hblock *b = (hblock *)sys_vm_alloc(0, bytes, 0x3000, 0x04);
        if (!b) return NULL;
        b->size = bytes; b->h.magic = MAGIC_BIG; b->h.req = size;
        return b + 1;
    }
    ulock(&heap_lock);
    void *r = NULL;
    size_t need = (size + sizeof(hblock) + 15) & ~(size_t)15;
    for (int tries = 0; tries < 2 && !r; tries++) {
        for (hblock **pp = &free_list; *pp; pp = &(*pp)->next) {
            hblock *b = *pp;
            if (b->size < need) continue;
            if (b->size - need >= 4096) {
                hblock *rest = (hblock *)((u8 *)b + need);
                rest->size = b->size - need; rest->h.magic = MAGIC_FREE; rest->next = b->next;
                *pp = rest;
                b->size = need;
            } else *pp = b->next;
            b->h.magic = MAGIC_MID;
            b->h.req = size;
            r = b + 1;
            break;
        }
        if (!r) {
            hblock *a = (hblock *)sys_vm_alloc(0, ARENA, 0x3000, 0x04);
            if (!a) break;
            a->size = ARENA;
            insert_free(a);
        }
    }
    uunlock(&heap_lock);
    return r;
}

void proc_free(void *p)
{
    if (!p) return;
    bhead *h = (bhead *)p - 1;
    if (h->magic == MAGIC_SMALL) {
        u32 k = h->set, c = h->cls;
        ulock(&sets[k].lock);
        if (h->magic == MAGIC_SMALL) {
            h->magic = MAGIC_FREE;
            *(void **)p = sets[k].free[c];
            sets[k].free[c] = p;
        }
        uunlock(&sets[k].lock);
        return;
    }
    hblock *b = (hblock *)p - 1;
    if (h->magic == MAGIC_BIG) { h->magic = 0; sys_vm_free(KA(b), 0, 0x8000); return; }
    if (h->magic != MAGIC_MID) return;                     /* not ours: ignore, like a forgiving heap */
    ulock(&heap_lock);
    insert_free(b);
    uunlock(&heap_lock);
}

size_t proc_size(void *p)
{
    if (!p) return 0;
    bhead *h = (bhead *)p - 1;
    return h->magic == MAGIC_SMALL || h->magic == MAGIC_MID || h->magic == MAGIC_BIG ? h->req : 0;
}
int proc_owns(void *p)
{
    bhead *h = (bhead *)p - 1;
    return p && !((uptr)p & 15) && (h->magic == MAGIC_SMALL || h->magic == MAGIC_MID || h->magic == MAGIC_BIG);
}

/* Change the size without moving the block, if it has the room: 1, else 0. */
int proc_resize(void *p, size_t size)
{
    bhead *h = (bhead *)p - 1;
    size_t room = h->magic == MAGIC_SMALL ? class_size(h->cls) : h->magic == MAGIC_MID || h->magic == MAGIC_BIG ? ((hblock *)p - 1)->size - sizeof(hblock) : 0;
    if (size > room) return 0;
    if (h->magic == MAGIC_BIG && room - size > ARENA) return 0;     /* much smaller: give the memory back */
    h->req = size;
    return 1;
}

void *proc_realloc(void *p, size_t size)
{
    if (!p) return proc_alloc(size);
    if (!size) { proc_free(p); return NULL; }
    if (proc_resize(p, size)) return p;
    size_t old = proc_size(p);
    void *n = proc_alloc(size);
    if (!n) return NULL;
    memcpy(n, p, old < size ? old : size);
    proc_free(p);
    return n;
}

/* ---- leaving -------------------------------------------------------------------- */
void ldr_process_detach(void);
static ulock_t exit_lock;

void proc_exit(int code)
{
    ulock(&exit_lock);
    if (!cur->exiting) {
        cur->exiting = 1;
        while (cur->n_onexit > 0) cur->onexit[--cur->n_onexit]();   /* atexit, newest first */
        ldr_process_detach();                                      /* TLS callbacks, DllMain(DLL_PROCESS_DETACH) */
    }
    proc_flush_stdout();
    sys_exit_process(KA((u32)code));
}

/* ---- PE helpers ------------------------------------------------------------------ */
typedef struct { u32 VirtualAddress, Size; } data_dir;
static u8 *nt_of(u8 *base) { return base + *(u32 *)(base + 0x3C); }
static __attribute__((unused)) data_dir *dir_of(u8 *base, int i)
{
    u8 *nt = nt_of(base);
    int pe32 = *(u16 *)(nt + 24) == 0x10B;                  /* the directories of a 32-bit file begin 16 bytes earlier */
    if (*(u32 *)(nt + (pe32 ? 0x74 : 0x84)) <= (u32)i) return NULL;         /* NumberOfRvaAndSizes */
    data_dir *d = (data_dir *)(nt + (pe32 ? 0x78 : 0x88) + 8 * i);
    return d->Size ? d : NULL;
}
static u32 image_size_of(u8 *base) { return *(u32 *)(nt_of(base) + 0x50); }

/* the loader (ldr.c) */
u32  ldr_process_init(u8 *image, u8 *peb);
void ldr_thread_attach(void);
void ldr_thread_detach(void);
void ldr_process_detach(void);
u64  ldr_image_of(u64 pc);

/* ---- threads -------------------------------------------------------------------------- */
typedef u32 (WINAPI *thread_fn)(void *);

void WINAPI thread_exit_current(u32 code)
{
    proc_flush_stdout();
    ldr_thread_detach();                                   /* DLL_THREAD_DETACH, TLS blocks freed */
    proc_flush_stdout();
    sys_exit_thread(code);
}

/* On Windows a new thread takes some tens of microseconds to reach its function, and CreateThread returns in a few.
 * Programs exist that (wrongly) rely on it: they finish what the thread looks at after CreateThread (Tcl's console
 * channels). So a thread lets the CreateThread that made it return first (5 ms at most), and 20 microseconds pass. */
volatile u32 g_creating_thread;
u64 create_thread(u64 start, u64 param, u64 stack, u64 flags, u32 *tid)
{
    __atomic_add_fetch(&g_creating_thread, 1, __ATOMIC_SEQ_CST);
    u64 h = sys_create_thread(start, param, stack, flags, tid);
    __atomic_sub_fetch(&g_creating_thread, 1, __ATOMIC_SEQ_CST);
    return h;
}

/* Every thread but the first starts here (the kernel jumps to it). */
static void WINAPI thread_start(thread_fn fn, void *param)
{
    ldr_thread_attach();                                   /* TLS blocks, DLL_THREAD_ATTACH */
    for (u64 t0 = rdtsc_(); g_tsc_hz; ) {
        u64 dt = rdtsc_() - t0;
        if (dt > g_tsc_hz / 50000 && (!g_creating_thread || dt > g_tsc_hz / 200)) break;
        if (g_creating_thread) sys_sleep(0); else __asm__ volatile("pause");
    }
    thread_exit_current(fn(param));
}

/* ---- process start-up ----------------------------------------------------------------- */
/* The C runtime's argv (the rules of CommandLineToArgvW and Microsoft's startup code: 2n
 * backslashes before a quote are n of them, 2n+1 make the quote literal, "" inside quotes is a
 * quote; the first argument ends at a quote or space, backslashes mean nothing in it). */
static void split_args(process *p)
{
    size_t len = strlen(p->cmdline), max = len / 2 + 2;
    char *o = p->argbuf = proc_alloc(len + max + 2);
    p->argv = proc_alloc((max + 1) * sizeof *p->argv);
    p->wargv = proc_alloc((max + 1) * sizeof *p->wargv);
    wchar *w = p->wargbuf = proc_alloc((len + max + 2) * 2);
    p->argc = 0;
    if (!o || !p->argv || !p->wargv || !w) sys_exit_process(0xC0000017);
    const char *s = p->cmdline;
    int inq = 0;
    p->argv[p->argc++] = o;                                /* the program */
    for (; *s && (inq || (*s != ' ' && *s != '\t')); s++) if (*s == '"') inq = !inq; else *o++ = *s;
    *o++ = 0;
    for (;;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        p->argv[p->argc++] = o;
        for (inq = 0; *s && (inq || (*s != ' ' && *s != '\t')); ) {
            size_t bs = 0;
            while (*s == '\\') { bs++; s++; }
            if (*s == '"') {
                for (size_t i = 0; i < bs / 2; i++) *o++ = '\\';
                if (bs & 1) *o++ = '"';
                else if (inq && s[1] == '"') { *o++ = '"'; s++; }
                else inq = !inq;
                s++;
            } else {
                while (bs--) *o++ = '\\';
                if (!*s || (!inq && (*s == ' ' || *s == '\t'))) continue;
                *o++ = *s++;
            }
        }
        *o++ = 0;
    }
    p->argv[p->argc] = NULL;
    for (int i = 0; i < p->argc; i++) {
        size_t al = strlen(p->argv[i]), n = utf8_to_utf16(p->argv[i], al, w, al + 1);
        p->wargv[i] = w;
        w[n] = 0;
        w += n + 1;
    }
    p->wargv[p->argc] = NULL;
}

void KiUserExceptionDispatcher(void);                     /* sys.S, sys32.S */
#ifdef __i386__
u32 WINAPI RtlUnwind(void *frame, void *target, EXCEPTION_RECORD_ *rec, void *retval);     /* i386.c */
void WINAPI RtlRaiseException(EXCEPTION_RECORD_ *rec);
#endif
void k32_init(void);
void crt_init(void);
void WINAPI ExitProcess(u32 code);

/* The first code of every process (ring 3). rcx = program image, rdx = PEB. */
void WINAPI ldr_start(u8 *image, u8 *peb)
{
    sys_set_entries(KA(thread_start), KA(KiUserExceptionDispatcher), 0);
    g_tsc_hz = sys_time(2);
    cur->image = image;
    cur->image_size = image_size_of(image);
    cur->peb = peb;
    cur->pid = (u32)TEB_PID(teb());
    u8 *params = PEB_PARAMS(peb);
    /* command line (UTF-16 in the process parameters) and image path */
    u16 cl = PP_LEN(params, PP_CMDLINE);
    wchar *cw = PP_BUF(params, PP_CMDLINE);
    size_t n = cl / 2, k = utf16_to_utf8(cw, n, NULL, 0);
    cur->cmdlineW = proc_alloc((n + 1) * 2);
    cur->cmdline = proc_alloc(k + 1);
    if (!cur->cmdlineW || !cur->cmdline) sys_exit_process(0xC0000017);     /* STATUS_NO_MEMORY */
    memcpy(cur->cmdlineW, cw, n * 2);
    cur->cmdlineW[n] = 0;
    utf16_to_utf8(cur->cmdlineW, n, cur->cmdline, k + 1);
    cur->cmdline[k] = 0;
    u16 il = PP_LEN(params, PP_PATH);
    k = utf16_to_utf8(PP_BUF(params, PP_PATH), il / 2, cur->path, sizeof cur->path - 1);
    cur->path[k] = 0;
    const char *b = cur->path;
    for (const char *s = cur->path; *s; s++) if (*s == '\\') b = s + 1;
    strncpy(cur->name, b, sizeof cur->name - 1);
    split_args(cur);
    PEB_HEAP(peb) = 0x48454150;                     /* ProcessHeap: our handle "HEAP" */
    k32_init();
    crt_init();

    u32 st = ldr_process_init(image, peb);                 /* DLLs, TLS, DllMain, TLS callbacks */
    if (st) {
        kprintf("[portals] %s: the program could not start (status 0x%X)\n", cur->name, st);
        cur->exiting = 1;
        proc_flush_stdout();
        sys_exit_process(st);
    }
    typedef int (WINAPI *entry_fn)(void *);
    u32 ep = *(u32 *)(nt_of(image) + 0x28);
    int r = ((entry_fn)(image + ep))(peb);
    proc_exit(r);                                          /* returning from the entry point = ExitProcess */
}

/* ============================== exceptions ==============================
 * Here: 64-bit programs, whose functions have unwind tables, and what both kinds share (vectored handlers, the
 * filter for unhandled ones). 32-bit programs keep a chain of handlers on the stack: i386.c. */
typedef struct { EXCEPTION_RECORD_ *rec; CONTEXT_ *ctx; } EXCEPTION_POINTERS_;
typedef long (WINAPI *vectored_fn)(EXCEPTION_POINTERS_ *);
int dispatch_frames(EXCEPTION_RECORD_ *rec, CONTEXT_ *orig);
#ifndef __i386__
typedef struct { u32 BeginAddress, EndAddress, UnwindData; } RUNTIME_FUNCTION;
typedef struct DISPATCHER_CONTEXT {
    u64 ControlPc, ImageBase;
    RUNTIME_FUNCTION *FunctionEntry;
    u64 EstablisherFrame, TargetIp;
    CONTEXT_ *ContextRecord;
    void *LanguageHandler;
    void *HandlerData;
    void *HistoryTable;
    u32 ScopeIndex, Fill0;
} DISPATCHER_CONTEXT;
typedef int (WINAPI *exc_handler_fn)(EXCEPTION_RECORD_ *, u64, CONTEXT_ *, DISPATCHER_CONTEXT *);

#define UNW_FLAG_NHANDLER 0
#define UNW_FLAG_EHANDLER 1
#define UNW_FLAG_UHANDLER 2
#define UNW_FLAG_CHAININFO 4
#define ExceptionContinueExecution 0
#define ExceptionContinueSearch    1
#define ExceptionNestedException   2
#define ExceptionCollidedUnwind    3

/* dynamic function tables (RtlAddFunctionTable, RtlInstallFunctionTableCallback, RtlAddGrowableFunctionTable):
 * what just-in-time compilers register */
typedef RUNTIME_FUNCTION *(WINAPI *rf_callback)(u64 pc, void *ctx);
typedef struct { RUNTIME_FUNCTION *table; volatile u32 count; u64 base, end; u64 id; rf_callback cb; void *ctx; } dyn_table;
#define MAX_DYN 256
static dyn_table dyn_tables[MAX_DYN];
static ulock_t dyn_lock;
static int dyn_add(dyn_table d)
{
    int r = 0;
    ulock(&dyn_lock);
    for (int i = 0; i < MAX_DYN && !r; i++) if (!dyn_tables[i].id) { dyn_tables[i] = d; r = i + 1; }
    uunlock(&dyn_lock);
    return r;
}
static RUNTIME_FUNCTION *dyn_lookup(u64 pc, u64 *base)
{
    dyn_table d;
    for (int i = 0; i < MAX_DYN; i++) {
        ulock(&dyn_lock);
        d = dyn_tables[i];
        uunlock(&dyn_lock);
        if (!d.id || pc < d.base || (d.end && pc >= d.end)) continue;
        if (d.cb) { RUNTIME_FUNCTION *f = d.cb(pc, d.ctx); if (f) { *base = d.base; return f; } continue; }
        u32 rva = (u32)(pc - d.base);
        for (u32 k = 0; k < d.count; k++) if (rva >= d.table[k].BeginAddress && rva < d.table[k].EndAddress) { *base = d.base; return &d.table[k]; }
    }
    return NULL;
}

/* Which image contains pc? Returns its base, 0 if none: the program,
 * portals.dll, or any DLL the loader mapped (ldr.c). */
static u64 image_of(u64 pc) { return ldr_image_of(pc); }

RUNTIME_FUNCTION *WINAPI RtlLookupFunctionEntry(u64 pc, u64 *base, void *history)
{
    (void)history;
    u64 b = image_of(pc);
    RUNTIME_FUNCTION *tbl = NULL;
    u32 count = 0;
    if (b) {
        data_dir *d = dir_of((u8 *)b, 3);
        if (d) { tbl = (RUNTIME_FUNCTION *)(b + d->VirtualAddress); count = d->Size / sizeof(RUNTIME_FUNCTION); }
    }
    if (!tbl) {
        RUNTIME_FUNCTION *f = dyn_lookup(pc, base);
        if (f) return f;
        *base = 0;
        return NULL;
    }
    *base = b;
    u32 rva = (u32)(pc - b);
    u32 lo = 0, hi = count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (rva < tbl[mid].BeginAddress) hi = mid;
        else if (rva >= tbl[mid].EndAddress) lo = mid + 1;
        else {
            RUNTIME_FUNCTION *f = &tbl[mid];
            if (f->UnwindData & 1) f = (RUNTIME_FUNCTION *)(b + (f->UnwindData & ~1u));   /* indirect entry */
            return f;
        }
    }
    return NULL;
}

u8 WINAPI RtlAddFunctionTable(RUNTIME_FUNCTION *t, u32 count, uptr base) { return t && dyn_add((dyn_table){ t, count, base, 0, (u64)t, NULL, NULL }) != 0; }
u8 WINAPI RtlDeleteFunctionTable(RUNTIME_FUNCTION *t)
{
    u8 r = 0;
    ulock(&dyn_lock);
    for (int i = 0; i < MAX_DYN && t; i++) if (dyn_tables[i].id == (u64)t) { dyn_tables[i].id = 0; r = 1; break; }
    uunlock(&dyn_lock);
    return r;
}
u8 WINAPI RtlInstallFunctionTableCallback(uptr id, uptr base, u32 len, rf_callback cb, void *ctx, const wchar *dll)
{
    (void)dll;
    if ((id & 3) != 3 || !cb) return 0;
    return dyn_add((dyn_table){ NULL, 0, base, base + len, id, cb, ctx }) != 0;
}
static u32 WINAPI RtlAddGrowableFunctionTable(void **h, RUNTIME_FUNCTION *t, u32 n, u32 max, uptr lo, uptr hi)
{
    (void)max;
    int i = dyn_add((dyn_table){ t, n, lo, hi, (u64)t, NULL, NULL });
    if (!i) return 0xC0000017;
    *h = &dyn_tables[i - 1];
    return 0;
}
static void WINAPI RtlGrowFunctionTable(dyn_table *d, u32 n) { d->count = n; }
static void WINAPI RtlDeleteGrowableFunctionTable(dyn_table *d) { d->id = 0; }

static u64 *reg_ptr(CONTEXT_ *c, int r) { return &c->Rax + r; }      /* unwind register numbers = CONTEXT order */

static int opcode_size(u8 code, u8 info)
{
    switch (code) {
    case 1: return 2 + (info != 0);
    case 4: case 8: case 6: return 2;
    case 5: case 9: return 3;
    default: return 1;
    }
}

/* Is pc inside an epilogue (add/lea rsp, pops, ret)? (the method Wine uses) */
static int in_epilog(const u8 *pc, u64 base, const RUNTIME_FUNCTION *f)
{
    if ((pc[0] & 0xF8) == 0x48) {
        switch (pc[1]) {
        case 0x81: if (pc[0] == 0x48 && pc[2] == 0xC4) { pc += 7; break; } return 0;
        case 0x83: if (pc[0] == 0x48 && pc[2] == 0xC4) { pc += 4; break; } return 0;
        case 0x8D:
            if (pc[0] & 0x06) return 0;
            if (((pc[2] >> 3) & 7) != 4) return 0;
            if ((pc[2] & 7) == 4) return 0;
            if ((pc[2] >> 6) == 1) { pc += 4; break; }
            if ((pc[2] >> 6) == 2) { pc += 7; break; }
            return 0;
        }
    }
    for (int guard = 0; guard < 32; guard++) {
        if ((*pc & 0xF0) == 0x40) pc++;
        switch (*pc) {
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: pc++; continue;
        case 0xC2: case 0xC3: return 1;
        case 0xE9: pc += 5 + *(s32 *)(pc + 1);
            if ((u64)pc - base >= f->BeginAddress && (u64)pc - base < f->EndAddress) continue;
            return 0;
        case 0xEB: pc += 2 + (s8)pc[1];
            if ((u64)pc - base >= f->BeginAddress && (u64)pc - base < f->EndAddress) continue;
            return 0;
        case 0xF3: return pc[1] == 0xC3;
        }
        return 0;
    }
    return 0;
}

static void do_epilog(const u8 *pc, CONTEXT_ *c)
{
    for (int guard = 0; guard < 64; guard++) {
        u8 rex = 0;
        if ((*pc & 0xF0) == 0x40) rex = *pc++ & 0x0F;
        switch (*pc) {
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            *reg_ptr(c, *pc - 0x58 + (rex & 1) * 8) = *(u64 *)c->Rsp;
            c->Rsp += 8; pc++; continue;
        case 0x81: c->Rsp += *(s32 *)(pc + 2); pc += 6; continue;
        case 0x83: c->Rsp += (s8)pc[2]; pc += 3; continue;
        case 0x8D:
            if ((pc[1] >> 6) == 1) { c->Rsp = *reg_ptr(c, (pc[1] & 7) + (rex & 1) * 8) + (s8)pc[2]; pc += 3; }
            else { c->Rsp = *reg_ptr(c, (pc[1] & 7) + (rex & 1) * 8) + *(s32 *)(pc + 2); pc += 6; }
            continue;
        case 0xC2: c->Rip = *(u64 *)c->Rsp; c->Rsp += 8 + *(u16 *)(pc + 1); return;
        case 0xC3: case 0xF3: c->Rip = *(u64 *)c->Rsp; c->Rsp += 8; return;
        case 0xE9: pc += 5 + *(s32 *)(pc + 1); continue;
        case 0xEB: pc += 2 + (s8)pc[1]; continue;
        }
        return;
    }
}

/* Undo the prologue of the function at pc: ctx becomes the caller's state.
 * Returns the language handler of the given type (if any). */
void *WINAPI RtlVirtualUnwind(u32 type, u64 base, u64 pc, RUNTIME_FUNCTION *f, CONTEXT_ *ctx,
                              void **handler_data, u64 *establisher, void *ctx_ptrs)
{
    (void)ctx_ptrs;
    u64 frame = ctx->Rsp;
    *establisher = frame;
    u8 *info = NULL;
    u32 prolog_off = ~0u;
    int mach = 0;
    for (int depth = 0; depth < 32; depth++) {
        info = (u8 *)(base + f->UnwindData);
        u8 count = info[2], freg = info[3] & 15, foff = info[3] >> 4;
        u8 *codes = info + 4;
        if (freg) frame = *reg_ptr(ctx, freg) - foff * 16;
        if (pc >= base + f->BeginAddress && pc < base + f->BeginAddress + info[1])
            prolog_off = (u32)(pc - base - f->BeginAddress);
        else {
            prolog_off = ~0u;
            if (depth == 0 && in_epilog((const u8 *)pc, base, f)) {
                do_epilog((const u8 *)pc, ctx);
                *establisher = frame;
                return NULL;
            }
        }
        for (int i = 0; i < count; i += opcode_size(codes[i * 2 + 1] & 15, codes[i * 2 + 1] >> 4)) {
            u8 off = codes[i * 2], op = codes[i * 2 + 1] & 15, inf = codes[i * 2 + 1] >> 4;
            u16 *slot = (u16 *)(codes + i * 2);
            if (prolog_off < off) continue;
            switch (op) {
            case 0: *reg_ptr(ctx, inf) = *(u64 *)ctx->Rsp; ctx->Rsp += 8; break;                  /* PUSH_NONVOL */
            case 1: ctx->Rsp += inf ? *(u32 *)(slot + 1) : (u64)slot[1] * 8; break;               /* ALLOC_LARGE */
            case 2: ctx->Rsp += (u64)inf * 8 + 8; break;                                          /* ALLOC_SMALL */
            case 3: ctx->Rsp = frame; *establisher = frame; break;                                /* SET_FPREG */
            case 4: *reg_ptr(ctx, inf) = *(u64 *)(frame + (u64)slot[1] * 8); break;               /* SAVE_NONVOL */
            case 5: *reg_ptr(ctx, inf) = *(u64 *)(frame + *(u32 *)(slot + 1)); break;             /* SAVE_NONVOL_FAR */
            case 8: memcpy(ctx->FltSave + 0xA0 + inf * 16, (void *)(frame + (u64)slot[1] * 16), 16); break;   /* SAVE_XMM128 */
            case 9: memcpy(ctx->FltSave + 0xA0 + inf * 16, (void *)(frame + *(u32 *)(slot + 1)), 16); break;
            case 10:                                                                              /* PUSH_MACHFRAME */
                if (inf) ctx->Rsp += 8;
                ctx->Rip = *(u64 *)ctx->Rsp;
                ctx->Rsp = *(u64 *)(ctx->Rsp + 24);
                mach = 1;
                break;
            }
        }
        if (!(info[0] & (UNW_FLAG_CHAININFO << 3))) break;
        f = (RUNTIME_FUNCTION *)(codes + ((count + 1) & ~1) * 2);
    }
    if (!mach) { ctx->Rip = *(u64 *)ctx->Rsp; ctx->Rsp += 8; }
    u8 flags = info[0] >> 3;
    if (!(flags & type) || prolog_off != ~0u) return NULL;
    u32 *h = (u32 *)(info + 4 + ((info[2] + 1) & ~1) * 2);
    if (handler_data) *handler_data = h + 1;
    return (void *)(base + *h);
}

/* One frame up: fills the dispatcher context (Wine's virtual_unwind). */
static void unwind_frame(u32 type, DISPATCHER_CONTEXT *d, CONTEXT_ *c)
{
    /* KiUserExceptionDispatcher (sys.S) needs no special case: its unwind
     * info (UWOP_PUSH_MACHFRAME) leads back to the faulting instruction. */
    d->ImageBase = 0;
    d->ScopeIndex = 0;
    d->ControlPc = c->Rip;
    d->FunctionEntry = RtlLookupFunctionEntry(c->Rip, &d->ImageBase, NULL);
    if (d->FunctionEntry) {
        d->LanguageHandler = RtlVirtualUnwind(type, d->ImageBase, c->Rip, d->FunctionEntry, c,
                                              &d->HandlerData, &d->EstablisherFrame, NULL);
        return;
    }
    d->EstablisherFrame = c->Rsp;                          /* leaf function */
    d->LanguageHandler = NULL;
    c->Rip = *(u64 *)c->Rsp;
    c->Rsp += 8;
}

static int frame_ok(u64 frame)
{
    u8 *t = teb();
    return !(frame & 7) && frame >= TEB_DEALLOC(t) && frame <= TEB_STACK_BASE(t);
}

#endif

/* Vectored exception and continue handlers. The handle is the entry's address. */
struct vh { vectored_fn fn; };
static struct vh vectored[2][32];                          /* 0: exception, 1: continue handlers */
static struct vh *vorder[2][32];
static int vcount[2];
static ulock_t vec_lock;
static void *vec_add(int k, u32 first, vectored_fn fn)
{
    void *r = NULL;
    if (!fn) return NULL;
    ulock(&vec_lock);
    for (int i = 0; i < 32; i++) if (!vectored[k][i].fn) {
        vectored[k][i].fn = fn;
        int at = first ? 0 : vcount[k];
        for (int j = vcount[k]; j > at; j--) vorder[k][j] = vorder[k][j - 1];
        vorder[k][at] = &vectored[k][i];
        vcount[k]++;
        r = &vectored[k][i];
        break;
    }
    uunlock(&vec_lock);
    return r;
}
static u32 vec_remove(int k, void *h)
{
    u32 r = 0;
    ulock(&vec_lock);
    for (int i = 0; i < vcount[k]; i++) if (vorder[k][i] == h) {
        for (int j = i; j + 1 < vcount[k]; j++) vorder[k][j] = vorder[k][j + 1];
        vcount[k]--;
        ((struct vh *)h)->fn = NULL;
        r = 1;
        break;
    }
    uunlock(&vec_lock);
    return r;
}
/* 1: one of them returned EXCEPTION_CONTINUE_EXECUTION */
static int vec_call(int k, EXCEPTION_POINTERS_ *ep)
{
    if (!vcount[k]) return 0;
    vectored_fn fn[32];
    ulock(&vec_lock);                                      /* they may add and remove handlers themselves */
    int n = vcount[k];
    for (int i = 0; i < n; i++) fn[i] = vorder[k][i]->fn;
    uunlock(&vec_lock);
    for (int i = 0; i < n; i++) if (fn[i](ep) == -1) return 1;
    return 0;
}
void *WINAPI AddVectoredExceptionHandler(u32 first, vectored_fn fn) { return vec_add(0, first, fn); }
u32 WINAPI RemoveVectoredExceptionHandler(void *h) { return vec_remove(0, h); }
void *WINAPI AddVectoredContinueHandler(u32 first, vectored_fn fn) { return vec_add(1, first, fn); }
u32 WINAPI RemoveVectoredContinueHandler(void *h) { return vec_remove(1, h); }

#ifndef __i386__
/* Look for a handler: vectored handlers, then each frame's language handler.
 * Returns 1 if the exception was handled and ctx should continue. */
int dispatch_frames(EXCEPTION_RECORD_ *rec, CONTEXT_ *orig)
{
    CONTEXT_ ctx = *orig;
    DISPATCHER_CONTEXT d;
    memset(&d, 0, sizeof d);
    for (int n = 0; n < 4096; n++) {
        unwind_frame(UNW_FLAG_EHANDLER, &d, &ctx);
        d.ContextRecord = &ctx;
        d.TargetIp = 0;
        d.HistoryTable = NULL;
    again:
        if (!d.EstablisherFrame || !frame_ok(d.EstablisherFrame)) { rec->ExceptionFlags |= EXCEPTION_STACK_INVALID; break; }
        if (d.LanguageHandler) {
            int r = ((exc_handler_fn)d.LanguageHandler)(rec, d.EstablisherFrame, orig, &d);
            if (r == ExceptionContinueExecution) {
                if (rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE) {
                    EXCEPTION_RECORD_ nrec;
                    memset(&nrec, 0, sizeof nrec);
                    nrec.ExceptionCode = STATUS_NONCONTINUABLE_EXCEPTION;
                    nrec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
                    nrec.ExceptionRecord = rec;
                    sys_fatal(&nrec, orig);
                }
                return 1;
            }
            if (r == ExceptionNestedException) rec->ExceptionFlags |= EXCEPTION_NESTED_CALL;
            else if (r == ExceptionCollidedUnwind) {
                u64 fr;
                ctx = *d.ContextRecord;
                d.ContextRecord = &ctx;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, d.ImageBase, d.ControlPc, d.FunctionEntry, &ctx, NULL, &fr, NULL);
                goto again;
            } else if (r != ExceptionContinueSearch) break;
        }
        if (!ctx.Rip || ctx.Rsp >= TEB_STACK_BASE(teb())) break;
    }
    return 0;
}

#endif

int dispatch_exception(EXCEPTION_RECORD_ *rec, CONTEXT_ *orig)
{
    EXCEPTION_POINTERS_ ep = { rec, orig };
    int r = vec_call(0, &ep) || dispatch_frames(rec, orig);
    vec_call(1, &ep);                                      /* the continue handlers run in both cases, as on Windows */
    return r;
}

static void *unhandled_filter;
void *WINAPI SetUnhandledExceptionFilter(void *f) { void *o = unhandled_filter; unhandled_filter = f; return o; }
/* What a program's own last __except asks (Microsoft's startup code does): the filter it set, else "end it". */
long WINAPI UnhandledExceptionFilter(EXCEPTION_POINTERS_ *ep)
{
    return unhandled_filter ? ((long (WINAPI *)(EXCEPTION_POINTERS_ *))unhandled_filter)(ep) : 1;      /* EXCEPTION_EXECUTE_HANDLER */
}

/* Nobody handled it: the program's top-level filter, then the end. */
void unhandled(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    proc_flush_stdout();
    if (unhandled_filter) {
        EXCEPTION_POINTERS_ ep = { rec, ctx };
        long r = ((long (WINAPI *)(EXCEPTION_POINTERS_ *))unhandled_filter)(&ep);
        if (r == -1) RtlRestoreContext(ctx, rec);           /* EXCEPTION_CONTINUE_EXECUTION */
    }
    sys_fatal(rec, ctx);                                    /* prints the report, ends the process */
}

/* KiUserExceptionDispatcher (sys.S) calls this after a CPU exception: the
 * kernel left the CONTEXT and EXCEPTION_RECORD on the user stack. */
void ki_dispatch_exception(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    if (dispatch_exception(rec, ctx)) RtlRestoreContext(ctx, rec);   /* NtContinue */
    unhandled(rec, ctx);
}

/* NtRaiseException: dispatch rec from the given context (first chance). */
u32 WINAPI NtRaiseException(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx, u8 first)
{
    if (first && dispatch_exception(rec, ctx)) RtlRestoreContext(ctx, rec);
    unhandled(rec, ctx);
    return 0;
}
u32 WINAPI NtContinue(CONTEXT_ *ctx, u8 alert) { (void)alert; RtlRestoreContext(ctx, NULL); }

#ifndef __i386__
void WINAPI RtlRaiseException(EXCEPTION_RECORD_ *rec)
{
    CONTEXT_ ctx;
    RtlCaptureContext(&ctx);
    u64 base;
    void *hd;
    u64 fr;
    RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);   /* step out of this function */
    if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, f, &ctx, &hd, &fr, NULL);
    else { ctx.Rip = *(u64 *)ctx.Rsp; ctx.Rsp += 8; }
    rec->ExceptionAddress = ctx.Rip;
    if (dispatch_exception(rec, &ctx)) RtlRestoreContext(&ctx, rec);
    unhandled(rec, &ctx);
}

void WINAPI RaiseException(u32 code, u32 flags, u32 n, const uptr *args)
{
    EXCEPTION_RECORD_ rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = code;
    rec.ExceptionFlags = flags & EXCEPTION_NONCONTINUABLE;
    if (n > 15) n = 15;
    rec.NumberParameters = args ? n : 0;
    for (u32 i = 0; args && i < n; i++) rec.ExceptionInformation[i] = args[i];
    CONTEXT_ ctx;
    RtlCaptureContext(&ctx);
    u64 base, fr;
    void *hd;
    RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);  /* ctx = our caller */
    if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, f, &ctx, &hd, &fr, NULL);
    else { ctx.Rip = *(u64 *)ctx.Rsp; ctx.Rsp += 8; }
    rec.ExceptionAddress = ctx.Rip;
    if (dispatch_exception(&rec, &ctx)) RtlRestoreContext(&ctx, &rec);   /* continue after the call */
    unhandled(&rec, &ctx);
}

/* Unwind the stack up to end_frame, calling termination handlers, then
 * continue at target_ip with RAX = retval. */
void WINAPI RtlUnwindEx(uptr end_frame, uptr target_ip, EXCEPTION_RECORD_ *rec, uptr retval, CONTEXT_ *context, void *table)
{
    EXCEPTION_RECORD_ record;
    DISPATCHER_CONTEXT d;
    CONTEXT_ local, new_ctx;
    if (!context) context = &local;
    RtlCaptureContext(context);
    new_ctx = *context;
    if (!rec) {
        memset(&record, 0, sizeof record);
        record.ExceptionCode = STATUS_UNWIND;
        record.ExceptionAddress = context->Rip;
        rec = &record;
    }
    rec->ExceptionFlags |= EXCEPTION_UNWINDING | (end_frame ? 0 : EXCEPTION_EXIT_UNWIND);
    memset(&d, 0, sizeof d);
    d.EstablisherFrame = context->Rsp;
    for (int n = 0; n < 4096; n++) {
        unwind_frame(UNW_FLAG_UHANDLER, &d, &new_ctx);
        d.TargetIp = target_ip;
        d.ContextRecord = context;
        d.HistoryTable = table;
    again:
        if (!d.EstablisherFrame) break;
        if (!frame_ok(d.EstablisherFrame) || (end_frame && d.EstablisherFrame > end_frame)) {
            EXCEPTION_RECORD_ bad;
            memset(&bad, 0, sizeof bad);
            bad.ExceptionCode = STATUS_INVALID_UNWIND_TARGET;
            bad.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
            bad.ExceptionAddress = d.ControlPc;
            sys_fatal(&bad, context);
        }
        if (d.LanguageHandler) {
            if (end_frame && d.EstablisherFrame == end_frame) rec->ExceptionFlags |= EXCEPTION_TARGET_UNWIND;
            int r = ((exc_handler_fn)d.LanguageHandler)(rec, d.EstablisherFrame, d.ContextRecord, &d);
            rec->ExceptionFlags &= ~(EXCEPTION_COLLIDED_UNWIND | EXCEPTION_TARGET_UNWIND);
            if (r == ExceptionCollidedUnwind) {
                u64 fr;
                new_ctx = *d.ContextRecord;
                *context = new_ctx;
                d.ContextRecord = context;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, d.ImageBase, d.ControlPc, d.FunctionEntry, &new_ctx, NULL, &fr, NULL);
                rec->ExceptionFlags |= EXCEPTION_COLLIDED_UNWIND;
                goto again;
            }
            if (r != ExceptionContinueSearch) {
                EXCEPTION_RECORD_ bad;
                memset(&bad, 0, sizeof bad);
                bad.ExceptionCode = STATUS_INVALID_DISPOSITION;
                bad.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
                sys_fatal(&bad, context);
            }
        }
        if (d.EstablisherFrame == end_frame) break;
        *context = new_ctx;
        if (!new_ctx.Rip) break;
    }
    context->Rax = retval;
    context->Rip = target_ip;
    RtlRestoreContext(context, rec);
}

void WINAPI RtlUnwind(uptr frame, uptr target, EXCEPTION_RECORD_ *rec, uptr retval)
{
    CONTEXT_ ctx;
    RtlUnwindEx(frame, target, rec, retval, &ctx, NULL);
}

/* MSVC's language handler for __try/__except/__finally in C. */
typedef struct { u32 Begin, End, Handler, Target; } scope_entry;
typedef long (WINAPI *filter_fn)(EXCEPTION_POINTERS_ *, u64);
typedef void (WINAPI *finally_fn)(u8, u64);

int WINAPI __C_specific_handler(EXCEPTION_RECORD_ *rec, uptr frame, CONTEXT_ *ctx, DISPATCHER_CONTEXT *d)
{
    u32 *table = (u32 *)d->HandlerData;
    u32 count = table[0];
    scope_entry *s = (scope_entry *)(table + 1);
    u64 pc = d->ControlPc - d->ImageBase;
    if (rec->ExceptionFlags & EXCEPTION_UNWIND) {
        u64 target = d->TargetIp - d->ImageBase;
        for (u32 i = d->ScopeIndex; i < count; i++) {
            if (pc < s[i].Begin || pc >= s[i].End) continue;
            if ((rec->ExceptionFlags & EXCEPTION_TARGET_UNWIND) && target >= s[i].Begin && target < s[i].End) break;
            if (s[i].Target) {                             /* __except block: the target of the unwind? */
                if ((rec->ExceptionFlags & EXCEPTION_TARGET_UNWIND) && target == s[i].Target) break;
                continue;
            }
            d->ScopeIndex = i + 1;                         /* __finally */
            ((finally_fn)(d->ImageBase + s[i].Handler))(1, frame);
        }
        return ExceptionContinueSearch;
    }
    for (u32 i = d->ScopeIndex; i < count; i++) {
        if (pc < s[i].Begin || pc >= s[i].End || !s[i].Target) continue;
        long r = 1;                                        /* EXCEPTION_EXECUTE_HANDLER */
        if (s[i].Handler != 1) {
            EXCEPTION_POINTERS_ ep = { rec, ctx };
            r = ((filter_fn)(d->ImageBase + s[i].Handler))(&ep, frame);
        }
        if (r < 0) return ExceptionContinueExecution;
        if (r > 0) RtlUnwindEx(frame, d->ImageBase + s[i].Target, rec, rec->ExceptionCode, d->ContextRecord, d->HistoryTable);
    }
    return ExceptionContinueSearch;
}
#endif

/* ---- ntdll export table ---------------------------------------------------------------- */
#define E(f) { #f, (void *)f }
const export_t ntdll_exports[] = {
#ifndef __i386__
    E(RtlLookupFunctionEntry), E(RtlVirtualUnwind), E(RtlUnwindEx), E(RtlRestoreContext),
    E(RtlAddFunctionTable), E(RtlInstallFunctionTableCallback), E(RtlAddGrowableFunctionTable), E(RtlGrowFunctionTable),
    E(RtlDeleteGrowableFunctionTable), E(RtlDeleteFunctionTable), E(__C_specific_handler),
#endif
    E(RtlCaptureContext), E(RtlUnwind), E(RtlRaiseException), E(NtContinue), E(NtRaiseException),
    E(KiUserExceptionDispatcher), E(AddVectoredExceptionHandler),
    E(RemoveVectoredExceptionHandler), { "RtlAddVectoredExceptionHandler", (void *)AddVectoredExceptionHandler },
    { "RtlRemoveVectoredExceptionHandler", (void *)RemoveVectoredExceptionHandler },
    { "RtlAddVectoredContinueHandler", (void *)AddVectoredContinueHandler }, { "RtlRemoveVectoredContinueHandler", (void *)RemoveVectoredContinueHandler },
    { NULL, NULL }
};
