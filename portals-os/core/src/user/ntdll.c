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

extern u8 ki_exception_return[];                    /* sys.S */
static process cur_proc;
process *cur = &cur_proc;
u64 g_tsc_hz;

u32 current_tid_u(void) { return (u32)*(u64 *)(teb() + 0x48); }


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
void con_write(const char *s, size_t n) { proc_flush_stdout(); sys_write(2, s, n); }
void con_puts(const char *s) { con_write(s, strlen(s)); }
int  con_readline(char *buf, int size) { proc_flush_stdout(); return (int)sys_readline(buf, (u64)size); }
void con_set_attr(u8 a) { sys_console(0, a, NULL); }
u8   con_get_attr(void) { return (u8)sys_console(1, 0, NULL); }
void con_get_size(int *c, int *r, int *x, int *y) { int v[4] = { 80, 25, 0, 0 }; sys_console(2, 0, v); *c = v[0]; *r = v[1]; *x = v[2]; *y = v[3]; }
void con_clear(void) { sys_console(3, 0, NULL); }
u64  tick_ms(void) { return sys_time(0); }
u64  filetime_now(void) { return sys_time(1); }
u64  rdtsc_(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((u64)hi << 32) | lo; }

/* stdout is line-buffered per thread (in the TEB), stderr unbuffered */
void proc_flush_stdout(void)
{
    u8 *t = teb();
    if (TEB_OUTLEN(t)) { sys_write(1, TEB_OUTBUF(t), (u64)TEB_OUTLEN(t)); TEB_OUTLEN(t) = 0; }
}

void proc_write(int fd, const char *s, size_t n)
{
    if (fd != 1) { proc_flush_stdout(); sys_write((u64)fd, s, n); return; }
    u8 *t = teb();
    char *b = TEB_OUTBUF(t);
    for (size_t i = 0; i < n; i++) {
        b[TEB_OUTLEN(t)++] = s[i];
        if (s[i] == '\n' || TEB_OUTLEN(t) == TEB_OUTBUF_SIZE) proc_flush_stdout();
    }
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

/* ---- the process heap ----------------------------------------------------------- */
typedef struct hblock {
    size_t size;                  /* whole block incl. header; big blocks: bytes mapped */
    struct hblock *next;
    u32 magic, pad;
    u64 req;                      /* bytes asked for */
} hblock;                         /* 32 bytes */
#define MAGIC_FREE 0x46524545u
#define MAGIC_USED 0x55534544u
#define MAGIC_BIG  0x42494721u
#define ARENA      (1024 * 1024)
#define BIG_LIMIT  (256 * 1024)
static hblock *free_list;
static ulock_t heap_lock;

static void insert_free(hblock *b)
{
    hblock **pp = &free_list;
    while (*pp && *pp < b) pp = &(*pp)->next;
    b->magic = MAGIC_FREE;
    b->next = *pp;
    *pp = b;
    if (b->next && (u8 *)b + b->size == (u8 *)b->next) { b->size += b->next->size; b->next = b->next->next; }
    if (pp != &free_list) {
        hblock *prev = (hblock *)((u8 *)pp - __builtin_offsetof(hblock, next));
        if ((u8 *)prev + prev->size == (u8 *)b) { prev->size += b->size; prev->next = b->next; }
    }
}

void *proc_alloc(size_t size)
{
    if (size > (1ull << 36)) return NULL;
    if (size >= BIG_LIMIT) {
        size_t bytes = (size + sizeof(hblock) + 4095) & ~4095ull;
        hblock *b = (hblock *)sys_vm_alloc(0, bytes, 0x3000, 0x04);
        if (!b) return NULL;
        b->size = bytes; b->magic = MAGIC_BIG; b->req = size;
        return b + 1;
    }
    ulock(&heap_lock);
    void *r = NULL;
    size_t need = (size + sizeof(hblock) + 15) & ~(size_t)15;
    for (int tries = 0; tries < 2 && !r; tries++) {
        for (hblock **pp = &free_list; *pp; pp = &(*pp)->next) {
            hblock *b = *pp;
            if (b->size < need) continue;
            if (b->size - need >= 64) {
                hblock *rest = (hblock *)((u8 *)b + need);
                rest->size = b->size - need; rest->magic = MAGIC_FREE; rest->next = b->next;
                *pp = rest;
                b->size = need;
            } else *pp = b->next;
            b->magic = MAGIC_USED;
            b->req = size;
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
    hblock *b = (hblock *)p - 1;
    if (b->magic == MAGIC_BIG) { b->magic = 0; sys_vm_free((u64)b, 0, 0x8000); return; }
    if (b->magic != MAGIC_USED) return;                    /* not ours: ignore, like a forgiving heap */
    ulock(&heap_lock);
    insert_free(b);
    uunlock(&heap_lock);
}

size_t proc_size(void *p)
{
    if (!p) return 0;
    hblock *b = (hblock *)p - 1;
    return (b->magic == MAGIC_USED || b->magic == MAGIC_BIG) ? b->req : 0;
}

void *proc_realloc(void *p, size_t size)
{
    if (!p) return proc_alloc(size);
    if (!size) { proc_free(p); return NULL; }
    size_t old = proc_size(p);
    hblock *b = (hblock *)p - 1;
    if (b->magic == MAGIC_USED && size + sizeof(hblock) <= b->size) { b->req = size; return p; }
    void *n = proc_alloc(size);
    if (!n) return NULL;
    memcpy(n, p, old < size ? old : size);
    proc_free(p);
    return n;
}

/* ---- leaving -------------------------------------------------------------------- */
static void call_tls_callbacks(u32 reason);
static ulock_t exit_lock;

void proc_exit(int code)
{
    ulock(&exit_lock);
    if (!cur->exiting) {
        cur->exiting = 1;
        while (cur->n_onexit > 0) cur->onexit[--cur->n_onexit]();   /* atexit, newest first */
        call_tls_callbacks(0);                                     /* DLL_PROCESS_DETACH */
    }
    proc_flush_stdout();
    sys_exit_process((u64)(u32)code);
}

/* ---- PE helpers ------------------------------------------------------------------ */
typedef struct { u32 VirtualAddress, Size; } data_dir;
static u8 *nt_of(u8 *base) { return base + *(u32 *)(base + 0x3C); }
static data_dir *dir_of(u8 *base, int i)
{
    u8 *nt = nt_of(base);
    if (*(u32 *)(nt + 0x84) <= (u32)i) return NULL;         /* NumberOfRvaAndSizes */
    data_dir *d = (data_dir *)(nt + 0x88 + 8 * i);
    return d->Size ? d : NULL;
}
static u32 image_size_of(u8 *base) { return *(u32 *)(nt_of(base) + 0x50); }

extern u8 __ImageBase[];                                   /* portals.dll itself (linker symbol) */

/* ---- missing imports -------------------------------------------------------------- */
static void WINAPI missing_api_called(const char *dll, const char *name)
{
    proc_flush_stdout();
    if ((uintptr_t)name < 0x10000)
        kprintf("\n[portals] %s called %s ordinal %u, which Portals does not implement yet\n",
                cur->name, dll, (unsigned)(uintptr_t)name);
    else
        kprintf("\n[portals] %s called %s!%s, which Portals does not implement yet\n", cur->name, dll, name);
    cur->exiting = 1;                                      /* no atexit handlers: state is unknown */
    sys_exit_process(0xC0000139);                          /* STATUS_ENTRYPOINT_NOT_FOUND */
}

static u8 *stub_page;
static size_t stub_used, stub_max;

/* mov rcx, dll ; mov rdx, name ; mov rax, missing_api_called ; jmp rax */
static void *make_stub(const char *dll, const char *name)
{
    if (!stub_page) {
        stub_max = 4 * 4096 / 32;
        stub_page = (u8 *)sys_vm_alloc(0, 4 * 4096, 0x3000, 0x04);
        if (!stub_page) return NULL;
    }
    if (stub_used >= stub_max) return NULL;
    u8 *c = stub_page + stub_used++ * 32;
    c[0] = 0x48; c[1] = 0xB9; *(u64 *)(c + 2) = (u64)dll;
    c[10] = 0x48; c[11] = 0xBA; *(u64 *)(c + 12) = (u64)name;
    c[20] = 0x48; c[21] = 0xB8; *(u64 *)(c + 22) = (u64)missing_api_called;
    c[30] = 0xFF; c[31] = 0xE0;
    return c;
}

/* Fill the import address tables of an image from the built-in DLLs. */
static int resolve_imports(u8 *base)
{
    data_dir *id = dir_of(base, 1);
    if (!id) return 0;
    int missing = 0;
    const char *first_dll = NULL, *first = NULL;
    for (u32 *d = (u32 *)(base + id->VirtualAddress); d[3]; d += 5) {   /* OriginalFirstThunk, TimeDate, Fwd, Name, FirstThunk */
        const char *dllname = (const char *)(base + d[3]);
        const dll_t *dll = find_dll(dllname);
        u64 *lookup = (u64 *)(base + (d[0] ? d[0] : d[4]));
        u64 *iat = (u64 *)(base + d[4]);
        u32 old;
        size_t n = 0;
        while (lookup[n]) n++;
        sys_vm_protect((u64)iat, (n + 1) * 8, 0x04, &old);
        for (size_t i = 0; i < n; i++) {
            const char *fname;
            void *addr = NULL;
            if (lookup[i] >> 63) {
                fname = (const char *)(uintptr_t)(lookup[i] & 0xFFFF);
                const char *byname = dll && ws2_32_ordinal_name && (!strcmp(dll->name, "ws2_32.dll") ||
                                     !strcmp(dll->name, "wsock32.dll")) ? ws2_32_ordinal_name((u16)lookup[i]) : NULL;
                if (byname) addr = find_export(dll, byname);
            }
            else {
                fname = (const char *)(base + (u32)lookup[i] + 2);
                if (dll) addr = find_export(dll, fname);
            }
            if (!addr) {
                if (!missing) { first_dll = dllname; first = fname; }
                missing++;
                addr = make_stub(dllname, fname);
                if (!addr) { kprintf("[portals] %s: too many missing imports\n", cur->name); return -1; }
            }
            iat[i] = (u64)addr;
        }
        if (old != 0x04 && old) sys_vm_protect((u64)iat, (n + 1) * 8, old, &old);
    }
    if (stub_page) { u32 o; sys_vm_protect((u64)stub_page, 4 * 4096, 0x20, &o); }
    if (missing) {
        if ((uintptr_t)first < 0x10000)
            kprintf("[portals] note: %d imported function(s) not implemented yet (first: %s ordinal %u); the program stops if it calls one\n",
                    missing, first_dll, (unsigned)(uintptr_t)first);
        else
            kprintf("[portals] note: %d imported function(s) not implemented yet (first: %s!%s); the program stops if it calls one\n",
                    missing, first_dll, first);
    }
    return 0;
}

/* ---- TLS ---------------------------------------------------------------------------- */
typedef struct { u64 StartData, EndData, AddressOfIndex, AddressOfCallBacks; u32 SizeOfZeroFill, Characteristics; } tls_dir;

/* Give the current thread its copy of the program's static TLS data. */
static void tls_thread_init(void)
{
    data_dir *td = dir_of(cur->image, 9);
    if (!td) return;
    tls_dir *t = (tls_dir *)(cur->image + td->VirtualAddress);
    size_t dsize = t->EndData - t->StartData;
    u8 *blk = proc_alloc(dsize + t->SizeOfZeroFill + 16);
    if (!blk) return;
    memcpy(blk, (void *)t->StartData, dsize);
    memset(blk + dsize, 0, t->SizeOfZeroFill + 16);
    u64 *arr = (u64 *)(teb() + TEB_TLS_ARRAY);
    u32 idx = t->AddressOfIndex ? *(u32 *)t->AddressOfIndex : 0;
    if (idx < 16) arr[idx] = (u64)blk;
}

static void tls_thread_free(void)
{
    data_dir *td = dir_of(cur->image, 9);
    if (!td) return;
    tls_dir *t = (tls_dir *)(cur->image + td->VirtualAddress);
    u64 *arr = (u64 *)(teb() + TEB_TLS_ARRAY);
    u32 idx = t->AddressOfIndex ? *(u32 *)t->AddressOfIndex : 0;
    if (idx < 16 && arr[idx]) { proc_free((void *)arr[idx]); arr[idx] = 0; }
}

static void call_tls_callbacks(u32 reason)
{
    data_dir *td = dir_of(cur->image, 9);
    if (!td) return;
    tls_dir *t = (tls_dir *)(cur->image + td->VirtualAddress);
    if (!t->AddressOfCallBacks) return;
    typedef void (WINAPI *tls_cb)(void *, u32, void *);
    for (u64 *cb = (u64 *)t->AddressOfCallBacks; *cb; cb++) ((tls_cb)*cb)(cur->image, reason, NULL);
}

/* ---- threads -------------------------------------------------------------------------- */
typedef u32 (WINAPI *thread_fn)(void *);

void WINAPI thread_exit_current(u32 code)
{
    call_tls_callbacks(3);                                 /* DLL_THREAD_DETACH */
    proc_flush_stdout();
    tls_thread_free();
    sys_exit_thread(code);
}

/* Every thread but the first starts here (the kernel jumps to it). */
static void WINAPI thread_start(thread_fn fn, void *param)
{
    tls_thread_init();
    call_tls_callbacks(2);                                 /* DLL_THREAD_ATTACH */
    thread_exit_current(fn(param));
}

/* ---- process start-up ----------------------------------------------------------------- */
static void split_args(process *p)
{
    const char *s = p->cmdline;
    char *o = p->argbuf;
    p->argc = 0;
    while (*s && p->argc < 63) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        p->argv[p->argc++] = o;
        int inq = 0;
        while (*s && (inq || (*s != ' ' && *s != '\t'))) {
            if (*s == '\\' && s[1] == '"') { *o++ = '"'; s += 2; }
            else if (*s == '"') { inq = !inq; s++; }
            else *o++ = *s++;
        }
        *o++ = 0;
    }
    p->argv[p->argc] = NULL;
    wchar *w = p->wargbuf;
    for (int i = 0; i < p->argc; i++) {
        size_t n = utf8_to_utf16(p->argv[i], strlen(p->argv[i]), w, 256);
        p->wargv[i] = w;
        w[n] = 0;
        w += n + 1;
    }
    p->wargv[p->argc] = NULL;
}

static void exc_dispatcher(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx);
void k32_init(void);
void crt_init(void);
void WINAPI ExitProcess(u32 code);

/* The first code of every process (ring 3). rcx = program image, rdx = PEB. */
void WINAPI ldr_start(u8 *image, u8 *peb)
{
    sys_set_entries((u64)thread_start, (u64)exc_dispatcher, (u64)ki_exception_return);
    g_tsc_hz = sys_time(2);
    cur->image = image;
    cur->image_size = image_size_of(image);
    cur->peb = peb;
    cur->pid = (u32)*(u64 *)(teb() + 0x40);
    u8 *params = *(u8 **)(peb + 0x20);
    /* command line (UTF-16 in the process parameters) and image path */
    u16 cl = *(u16 *)(params + 0x70);
    wchar *cw = *(wchar **)(params + 0x78);
    size_t n = cl / 2 < 1023 ? cl / 2 : 1023;
    memcpy(cur->cmdlineW, cw, n * 2);
    cur->cmdlineW[n] = 0;
    size_t k = utf16_to_utf8(cur->cmdlineW, n, cur->cmdline, sizeof cur->cmdline - 1);
    cur->cmdline[k] = 0;
    u16 il = *(u16 *)(params + 0x60);
    k = utf16_to_utf8(*(wchar **)(params + 0x68), il / 2, cur->path, sizeof cur->path - 1);
    cur->path[k] = 0;
    const char *b = cur->path;
    for (const char *s = cur->path; *s; s++) if (*s == '\\') b = s + 1;
    strncpy(cur->name, b, sizeof cur->name - 1);
    split_args(cur);
    *(u64 *)(peb + 0x30) = 0x48454150;                     /* ProcessHeap: our handle "HEAP" */
    k32_init();
    crt_init();

    if (resolve_imports(image) < 0) ExitProcess(0xC0000139);
    tls_thread_init();
    call_tls_callbacks(1);                                 /* DLL_PROCESS_ATTACH */
    typedef int (WINAPI *entry_fn)(void *);
    u32 ep = *(u32 *)(nt_of(image) + 0x28);
    int r = ((entry_fn)(image + ep))(peb);
    proc_exit(r);                                          /* returning from the entry point = ExitProcess */
}

/* ============================== exceptions ============================== */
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
typedef struct { EXCEPTION_RECORD_ *rec; CONTEXT_ *ctx; } EXCEPTION_POINTERS_;
typedef long (WINAPI *vectored_fn)(EXCEPTION_POINTERS_ *);

#define UNW_FLAG_NHANDLER 0
#define UNW_FLAG_EHANDLER 1
#define UNW_FLAG_UHANDLER 2
#define UNW_FLAG_CHAININFO 4
#define ExceptionContinueExecution 0
#define ExceptionContinueSearch    1
#define ExceptionNestedException   2
#define ExceptionCollidedUnwind    3

/* dynamic function tables (RtlAddFunctionTable) */
static struct { RUNTIME_FUNCTION *table; u32 count; u64 base; } dyn_tables[16];

/* Which image contains pc? Returns its base, 0 if none. */
static u64 image_of(u64 pc)
{
    if (pc >= (u64)cur->image && pc < (u64)cur->image + cur->image_size) return (u64)cur->image;
    if (pc >= (u64)__ImageBase && pc < (u64)__ImageBase + image_size_of(__ImageBase)) return (u64)__ImageBase;
    return 0;
}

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
        for (int i = 0; i < 16; i++)
            if (dyn_tables[i].table && pc >= dyn_tables[i].base) {
                RUNTIME_FUNCTION *t = dyn_tables[i].table;
                u32 rva = (u32)(pc - dyn_tables[i].base);
                for (u32 k = 0; k < dyn_tables[i].count; k++)
                    if (rva >= t[k].BeginAddress && rva < t[k].EndAddress) { *base = dyn_tables[i].base; return &t[k]; }
            }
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

int WINAPI RtlAddFunctionTable(RUNTIME_FUNCTION *t, u32 count, u64 base)
{
    for (int i = 0; i < 16; i++) if (!dyn_tables[i].table) { dyn_tables[i].table = t; dyn_tables[i].count = count; dyn_tables[i].base = base; return 1; }
    return 0;
}
int WINAPI RtlDeleteFunctionTable(RUNTIME_FUNCTION *t)
{
    for (int i = 0; i < 16; i++) if (dyn_tables[i].table == t) { dyn_tables[i].table = NULL; return 1; }
    return 0;
}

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
    if (c->Rip == (u64)ki_exception_return) {
        /* out of the exception dispatcher: back to the faulting instruction
         * (the kernel left its CONTEXT above the return address) */
        d->ImageBase = 0; d->ScopeIndex = 0; d->FunctionEntry = NULL; d->LanguageHandler = NULL;
        d->ControlPc = c->Rip;
        d->EstablisherFrame = c->Rsp;
        *c = *(CONTEXT_ *)(c->Rsp + 0xC0);
        return;
    }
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
    return !(frame & 7) && frame >= *(u64 *)(t + 0x1478) && frame <= *(u64 *)(t + 0x08);
}

/* Vectored handlers */
static struct vh { vectored_fn fn; int used; } vectored[16];
static ulock_t vec_lock;
void *WINAPI AddVectoredExceptionHandler(u32 first, vectored_fn fn)
{
    ulock(&vec_lock);
    void *r = NULL;
    if (first) {
        if (!vectored[15].used) {
            for (int i = 15; i > 0; i--) vectored[i] = vectored[i - 1];
            vectored[0].fn = fn; vectored[0].used = 1; r = &vectored[0];
        }
    } else for (int i = 0; i < 16; i++) if (!vectored[i].used) { vectored[i].fn = fn; vectored[i].used = 1; r = &vectored[i]; break; }
    uunlock(&vec_lock);
    return r ? (void *)fn : NULL;
}
u32 WINAPI RemoveVectoredExceptionHandler(void *h)
{
    ulock(&vec_lock);
    u32 r = 0;
    for (int i = 0; i < 16; i++) if (vectored[i].used && (void *)vectored[i].fn == h) { vectored[i].used = 0; r = 1; break; }
    uunlock(&vec_lock);
    return r;
}

/* Look for a handler: vectored handlers, then each frame's language handler.
 * Returns 1 if the exception was handled and ctx should continue. */
static int dispatch_exception(EXCEPTION_RECORD_ *rec, CONTEXT_ *orig)
{
    EXCEPTION_POINTERS_ ep = { rec, orig };
    for (int i = 0; i < 16; i++)
        if (vectored[i].used && vectored[i].fn(&ep) == -1) return 1;   /* EXCEPTION_CONTINUE_EXECUTION */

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
        if (!ctx.Rip || ctx.Rsp >= *(u64 *)(teb() + 0x08)) break;
    }
    return 0;
}

static void *unhandled_filter;
void *WINAPI SetUnhandledExceptionFilter(void *f) { void *o = unhandled_filter; unhandled_filter = f; return o; }
long WINAPI UnhandledExceptionFilter(EXCEPTION_POINTERS_ *ep) { (void)ep; return 1; }   /* EXCEPTION_EXECUTE_HANDLER */

/* Nobody handled it: the program's top-level filter, then the end. */
static void unhandled(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    proc_flush_stdout();
    if (unhandled_filter) {
        EXCEPTION_POINTERS_ ep = { rec, ctx };
        long r = ((long (WINAPI *)(EXCEPTION_POINTERS_ *))unhandled_filter)(&ep);
        if (r == -1) RtlRestoreContext(ctx, rec);           /* EXCEPTION_CONTINUE_EXECUTION */
    }
    sys_fatal(rec, ctx);                                    /* prints the report, ends the process */
}

/* The kernel continues a thread here after a CPU exception (rcx, rdx). */
static void exc_dispatcher(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    if (dispatch_exception(rec, ctx)) RtlRestoreContext(ctx, rec);
    unhandled(rec, ctx);
}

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

void WINAPI RaiseException(u32 code, u32 flags, u32 n, const u64 *args)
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
void WINAPI RtlUnwindEx(u64 end_frame, u64 target_ip, EXCEPTION_RECORD_ *rec, u64 retval, CONTEXT_ *context, void *table)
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

void WINAPI RtlUnwind(u64 frame, u64 target, EXCEPTION_RECORD_ *rec, u64 retval)
{
    CONTEXT_ ctx;
    RtlUnwindEx(frame, target, rec, retval, &ctx, NULL);
}

/* MSVC's language handler for __try/__except/__finally in C. */
typedef struct { u32 Begin, End, Handler, Target; } scope_entry;
typedef long (WINAPI *filter_fn)(EXCEPTION_POINTERS_ *, u64);
typedef void (WINAPI *finally_fn)(u8, u64);

int WINAPI __C_specific_handler(EXCEPTION_RECORD_ *rec, u64 frame, CONTEXT_ *ctx, DISPATCHER_CONTEXT *d)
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

void *WINAPI RtlPcToFileHeader(void *pc, void **base)
{
    *base = (void *)image_of((u64)pc);
    return *base;
}

/* ---- ntdll export table ---------------------------------------------------------------- */
#define E(f) { #f, (void *)f }
const export_t ntdll_exports[] = {
    E(RtlCaptureContext), E(RtlLookupFunctionEntry), E(RtlVirtualUnwind), E(RtlUnwindEx), E(RtlUnwind),
    E(RtlRestoreContext), E(RtlRaiseException), E(RtlPcToFileHeader), E(RtlAddFunctionTable),
    E(RtlDeleteFunctionTable), E(__C_specific_handler), E(AddVectoredExceptionHandler),
    E(RemoveVectoredExceptionHandler), { "RtlAddVectoredExceptionHandler", (void *)AddVectoredExceptionHandler },
    { "RtlRemoveVectoredExceptionHandler", (void *)RemoveVectoredExceptionHandler },
    { NULL, NULL }
};
