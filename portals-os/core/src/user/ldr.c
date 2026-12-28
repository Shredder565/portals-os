/*
 * ldr.c - the user-mode loader for real Windows DLLs (the Portals version of
 * ntdll's Ldr*), part of portals.dll.
 *
 *   - every module of the process - the program, the built-in DLLs
 *     (kernel32, ntdll, msvcrt, ucrtbase, user32... from portals.dll) and DLL
 *     files - has an LDR_DATA_TABLE_ENTRY in the three PEB loader lists
 *     (InLoadOrder / InMemoryOrder / InInitializationOrder), so programs that
 *     walk the PEB find them. A built-in DLL gets a small in-memory PE image
 *     with a real export directory (just below portals.dll, so the export
 *     RVAs reach its functions): GetModuleHandle returns a genuine HMODULE and
 *     code that parses export tables itself works;
 *   - DLL files are mapped by the kernel (SYS_MAP_IMAGE: read through the VFS
 *     or the RAM disk, placed at the preferred base or relocated, page rights
 *     per section); here we resolve their imports (recursively), forwarded
 *     exports (also to built-ins), API-set names, set up their TLS (static
 *     TLS for DLLs loaded at start, per-thread blocks for DLLs loaded later,
 *     TLS callbacks), and call DllMain (process and thread attach/detach)
 *     under the loader lock, with reference counts for FreeLibrary;
 *   - search order for a DLL name: built-ins first (unless a path is given),
 *     the program's folder, the current directory, C:\PORTALS\SYSTEM, PATH;
 *   - RtlLookupFunctionEntry finds the unwind tables of every loaded DLL
 *     (ldr_image_of), so exceptions unwind through DLL code;
 *   - LoadLibrary*, GetProcAddress (name and ordinal), FreeLibrary,
 *     GetModuleHandle*, GetModuleFileName*, DisableThreadLibraryCalls,
 *     Set/AddDllDirectory, __delayLoadHelper2 / ResolveDelayLoadedAPI and
 *     the Ldr* functions of ntdll.
 */
#include "user.h"

#define DLL_PROCESS_DETACH 0
#define DLL_PROCESS_ATTACH 1
#define DLL_THREAD_ATTACH  2
#define DLL_THREAD_DETACH  3

#define ERROR_FILE_NOT_FOUND     2
#define ERROR_INVALID_HANDLE     6
#define ERROR_NOT_ENOUGH_MEMORY  8
#define ERROR_BAD_EXE_FORMAT     193
#define ERROR_MOD_NOT_FOUND      126
#define ERROR_PROC_NOT_FOUND     127
#define ERROR_INVALID_PARAMETER  87
#define ERROR_DLL_INIT_FAILED    1114
#define ERROR_INSUFFICIENT_BUFFER 122

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }

/* ---- PE helpers ------------------------------------------------------------- */
typedef struct { u32 va, size; } ddir;
static u8 *nt_of(u8 *b) { return b + *(u32 *)(b + 0x3C); }
static ddir *dir_of(u8 *b, int i)
{
    u8 *nt = nt_of(b);
    int pe32 = *(u16 *)(nt + 24) == 0x10B;                /* the directories of a 32-bit file begin 16 bytes earlier */
    if (*(u32 *)(nt + (pe32 ? 0x74 : 0x84)) <= (u32)i) return NULL;       /* NumberOfRvaAndSizes */
    ddir *d = (ddir *)(nt + (pe32 ? 0x78 : 0x88) + 8 * i);
    return d->size && d->va ? d : NULL;
}
static uptr base_field(u8 *b) { u8 *nt = nt_of(b); return *(u16 *)(nt + 24) == 0x10B ? *(u32 *)(nt + 24 + 28) : (uptr)*(u64 *)(nt + 24 + 24); }      /* ImageBase */
extern u8 __ImageBase[];                                   /* portals.dll */
#define SYSTEM_DIR ON64("C:\\PORTALS\\SYSTEM", "C:\\PORTALS\\SYSWOW64")
#define ORDINAL_FLAG ((uptr)1 << (8 * sizeof(uptr) - 1))   /* in import tables: by number */

/* ---- the PEB loader data and LDR_DATA_TABLE_ENTRY ---------------------------- */
typedef struct LE { struct LE *Flink, *Blink; } LE;
typedef struct { u16 Length, MaximumLength; PAD64(pad) wchar *Buffer; } USTR;
typedef struct { u16 Length, MaximumLength; PAD64(pad) char *Buffer; } ASTR;

typedef struct {
    u32 Length; u8 Initialized, pad[3]; void *SsHandle;
    LE load, mem, init;                                    /* 0x10, 0x20, 0x30 */
    void *EntryInProgress; u8 ShutdownInProgress, pad2[7]; void *ShutdownThreadId;
} PEB_LDR;                                                 /* 0x58 bytes (0x30) */

enum { ST_MAPPED, ST_SNAPPED, ST_INITIALIZING, ST_READY };

typedef struct ldr_mod {
    /* LDR_DATA_TABLE_ENTRY, Windows 10/11 layouts (offsets: x64) */
    LE   load_links, mem_links, init_links;                /* 0x00 0x10 0x20 */
    u8  *base;                                             /* 0x30 DllBase */
    void *entry;                                           /* 0x38 EntryPoint */
    u32  size_of_image; PAD64(pad0)                        /* 0x40 */
    USTR full_name, base_name;                             /* 0x48 0x58 */
    u32  flags;                                            /* 0x68 */
    u16  load_count, tls_index16;                          /* 0x6C 0x6E */
    LE   hash_links;                                       /* 0x70 */
    u32  timestamp; PAD64(pad1)                            /* 0x80 */
    u8   r0[ON64(0xB8 - 0x88, 0x60 - 0x48)];
    void *parent_base;                                     /* 0xB8 */
    u8   r1[ON64(0xF8 - 0xC0, 0x80 - 0x64)];
    uptr original_base; u64 load_time;                     /* 0xF8 0x100 */
    u32  base_hash, load_reason, implicit_path, ref_count; /* 0x108 .. 0x114 */
    u32  dep_load_flags, signing;                          /* 0x118 */
    /* 0x120: Portals' own */
    int  refs, state, is_exe, is_data, static_load, no_thread_calls;
    int  tls_index;                                        /* -1: none */
    const dll_t *builtin;                                  /* a built-in DLL (fake image) */
    struct ldr_mod **deps;
    int  ndeps, capdeps;
    char name_a[64];                                       /* base name */
    char path_a[264];                                      /* full path */
    wchar full_w[264], base_w[64];
} ldr_mod;
_Static_assert(__builtin_offsetof(ldr_mod, refs) == ON64(0x120, 0xA8) && __builtin_offsetof(ldr_mod, load_time) == ON64(0x100, 0x88), "LDR_DATA_TABLE_ENTRY size");
#define FROM_INIT(e) ((ldr_mod *)((u8 *)(e) - __builtin_offsetof(ldr_mod, init_links)))
#define LDRP_IMAGE_DLL           0x00000004
#define LDRP_ENTRY_PROCESSED     0x00004000
#define LDRP_DONT_CALL_FOR_THREADS 0x00040000
#define LDRP_PROCESS_ATTACH_CALLED 0x00080000

static PEB_LDR *ldr;
static ldr_mod *exe_mod;
int ldr_large_address(void);
int ldr_large_address(void) { const u8 *b = exe_mod ? exe_mod->base : NULL; return b && (*(const u16 *)(b + *(const u32 *)(b + 0x3C) + 22) & 0x20) != 0; }
static int process_ready;                                  /* initial DLLs are initialised */

static void list_init(LE *h) { h->Flink = h->Blink = h; }
static void list_add(LE *h, LE *e) { e->Blink = h->Blink; e->Flink = h; h->Blink->Flink = e; h->Blink = e; }
static void list_del(LE *e) { if (e->Flink) { e->Blink->Flink = e->Flink; e->Flink->Blink = e->Blink; } e->Flink = e->Blink = NULL; }
#define FOR_MODS(m) for (LE *e_ = ldr->load.Flink; e_ != &ldr->load && ((m) = (ldr_mod *)e_, 1); e_ = e_->Flink)

/* ---- the loader lock (recursive: DllMain may call LoadLibrary) ------------- */
static ulock_t ll_lock;
static volatile u32 ll_owner;
static int ll_depth;
void ldr_lock(void)
{
    u32 me = current_tid_u();
    if (ll_owner == me) { ll_depth++; return; }
    ulock(&ll_lock);
    ll_owner = me;
    ll_depth = 1;
}
void ldr_unlock(void)
{
    if (ll_owner != current_tid_u()) return;
    if (--ll_depth == 0) { ll_owner = 0; uunlock(&ll_lock); }
}

/* ---- image ranges for the unwinder (read without the lock) ------------------ */
#define MAX_RANGES 256
static struct { volatile u64 base, end; } ranges[MAX_RANGES];
static volatile int n_ranges;
static void range_add(u64 b, u64 size)
{
    for (int i = 0; i < n_ranges; i++) if (!ranges[i].base) { ranges[i].end = b + size; ranges[i].base = b; return; }
    if (n_ranges < MAX_RANGES) { ranges[n_ranges].base = b; ranges[n_ranges].end = b + size; n_ranges++; }
}
static void range_del(u64 b) { for (int i = 0; i < n_ranges; i++) if (ranges[i].base == b) { ranges[i].base = 0; ranges[i].end = 0; } }

/* Which image holds pc? (RtlLookupFunctionEntry, RtlPcToFileHeader) */
u64 ldr_image_of(u64 pc)
{
    if (cur->image && pc >= (uptr)cur->image && pc < (uptr)cur->image + cur->image_size) return (uptr)cur->image;
    u64 pb = (uptr)__ImageBase;
    if (pc >= pb && pc < pb + *(u32 *)(nt_of(__ImageBase) + 0x50)) return pb;
    for (int i = 0; i < n_ranges; i++) {
        u64 b = ranges[i].base, e = ranges[i].end;
        if (b && pc >= b && pc < e) return b;
    }
    return 0;
}

/* ---- names --------------------------------------------------------------------- */
static void lower(char *s) { for (; *s; s++) *s = (char)tolower_((u8)*s); }
static const char *base_of(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
    return b;
}
static void set_names(ldr_mod *m, const char *full, const char *shown_base)
{
    strncpy(m->path_a, full, sizeof m->path_a - 1);
    strncpy(m->name_a, shown_base ? shown_base : base_of(full), sizeof m->name_a - 1);
    size_t n = utf8_to_utf16(m->path_a, strlen(m->path_a), m->full_w, 263); m->full_w[n] = 0;
    m->full_name.Length = (u16)(n * 2); m->full_name.MaximumLength = (u16)(n * 2 + 2); m->full_name.Buffer = m->full_w;
    n = utf8_to_utf16(m->name_a, strlen(m->name_a), m->base_w, 63); m->base_w[n] = 0;
    m->base_name.Length = (u16)(n * 2); m->base_name.MaximumLength = (u16)(n * 2 + 2); m->base_name.Buffer = m->base_w;
    u32 h = 0;                                             /* BaseNameHashValue (x65599, upper case) */
    for (wchar *w = m->base_w; *w; w++) h = h * 65599 + (u32)(*w >= 'a' && *w <= 'z' ? *w - 32 : *w);
    m->base_hash = h;
}

/* API sets: api-ms-win-crt-* is the C runtime, api-ms-win-core-* kernel32 ... */
static const struct { const char *prefix, *host; } api_sets[] = {
    { "api-ms-win-crt-", "ucrtbase.dll" },
    { "api-ms-win-core-rtlsupport-", "ntdll.dll" },
    { "api-ms-win-core-crt-", "ntdll.dll" },
    { "api-ms-win-core-com-", "combase.dll" },             /* COM (win32/ole32) */
    { "api-ms-win-core-winrt-", "combase.dll" },          /* also -string-, -error-, -registration- */
    { "api-ms-win-core-", "kernel32.dll" },
    { "api-ms-win-eventing-", "kernel32.dll" },
    { "api-ms-win-downlevel-kernel32-", "kernel32.dll" },
    { "api-ms-win-downlevel-normaliz-", "kernel32.dll" },
    { "api-ms-win-security-", "advapi32.dll" },
    { "api-ms-win-downlevel-advapi32-", "advapi32.dll" },
    { "api-ms-win-shcore-", "shcore.dll" },
    { "api-ms-win-downlevel-shlwapi-", "shlwapi.dll" },
    { "api-ms-win-downlevel-user32-", "user32.dll" },
    { "api-ms-win-ntuser-", "user32.dll" },
    { "api-ms-win-rtcore-ntuser-", "user32.dll" },
    { "api-ms-win-gdi-", "gdi32.dll" },
    { "ext-ms-win-ntuser-", "user32.dll" },
    { "ext-ms-win-gdi-", "gdi32.dll" },
};
/* Returns the host DLL of an API-set name, the name itself if it is none, NULL if unknown. */
static const char *apiset_host(const char *lname)
{
    if (strncmp(lname, "api-ms-", 7) && strncmp(lname, "ext-ms-", 7)) return lname;
    for (size_t i = 0; i < sizeof api_sets / sizeof api_sets[0]; i++)
        if (!strncmp(lname, api_sets[i].prefix, strlen(api_sets[i].prefix))) return api_sets[i].host;
    return NULL;
}

/* ---- modules -------------------------------------------------------------------- */
static ldr_mod *mod_new(void)
{
    ldr_mod *m = proc_alloc(sizeof *m);
    if (!m) return NULL;
    memset(m, 0, sizeof *m);
    m->tls_index = -1;
    m->refs = 1;
    list_init(&m->hash_links);
    list_add(&ldr->load, &m->load_links);
    list_add(&ldr->mem, &m->mem_links);
    m->load_time = filetime_now();
    return m;
}

static int add_dep(ldr_mod *m, ldr_mod *d)
{
    if (!m || !d || m == d) return 0;
    if (m->ndeps == m->capdeps) {
        int nc = m->capdeps ? m->capdeps * 2 : 8;
        ldr_mod **n = proc_realloc(m->deps, (size_t)nc * sizeof *n);
        if (!n) return -1;
        m->deps = n; m->capdeps = nc;
    }
    m->deps[m->ndeps++] = d;
    return 0;
}

static ldr_mod *mod_by_base(const void *h)
{
    ldr_mod *m;
    if (!ldr) return NULL;
    u64 b = (uptr)h & ~3ull;                                /* LoadLibraryEx data-file handles have low bits set */
    FOR_MODS(m) if ((uptr)m->base == b) return m;
    return NULL;
}

static ldr_mod *mod_by_addr(u64 a)
{
    ldr_mod *m;
    FOR_MODS(m) if (a >= (uptr)m->base && a < (uptr)m->base + m->size_of_image) return m;
    return NULL;
}
#ifndef _WIN64
/* PORTALS_TRACE: where a 32-bit program faulted, and what on its stack looks like return addresses (i386.c) */
void ldr_trace_fault(EXCEPTION_RECORD_ *r, CONTEXT_ *c)
{
    ldr_mod *m = mod_by_addr(c->Eip);
    kprintf("[trace] exception %x at %s+%x (%x %x): eax %x ebx %x ecx %x edx %x esi %x edi %x\n", (u32)r->ExceptionCode, m ? m->name_a : "?", c->Eip - (m ? (u32)m->base : 0),
        (u32)r->ExceptionInformation[0], (u32)r->ExceptionInformation[1], c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi);
    const u32 top = *(u32 __seg_fs *)4;            /* the TEB: the top of the stack */
    int n = 0;
    for (u32 a = c->Esp & ~3u; a < top && n < 24; a += 4) if ((m = mod_by_addr(*(u32 *)a)) != NULL) { kprintf(" %s+%x", m->name_a, *(u32 *)a - (u32)m->base); n++; }
    kprintf("\n");
}
#endif

/* ---- built-in DLLs: a PE image with an export directory -------------------------- */
const export_t *const *dll_tables(const dll_t *d);         /* msvcrt.c */
typedef struct { const char *name; void *addr; int prio; } xent;
static int xcmp(const xent *a, const xent *b)
{
    int c = strcmp(a->name, b->name);
    return c ? c : a->prio - b->prio;
}
#define FAKE_AREA ON64(0x7FEF80000000ull, 0x70000000u)     /* below portals.dll, and not more than 2 GB */
#define FAKE_SLOT ON64(0x100000ull, 0x40000u)
static int fake_slot;

static const char *shown_name(const char *n)
{
    static const struct { const char *l, *s; } names[] = {
        { "kernel32.dll", "KERNEL32.DLL" }, { "user32.dll", "USER32.dll" }, { "gdi32.dll", "GDI32.dll" },
        { "ws2_32.dll", "WS2_32.dll" }, { "advapi32.dll", "ADVAPI32.dll" }, { "kernelbase.dll", "KERNELBASE.dll" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!stricmp_(n, names[i].l)) return names[i].s;
    return n;
}

static ldr_mod *builtin_module(const dll_t *d)
{
    ldr_mod *m;
    FOR_MODS(m) if (m->builtin == d) return m;
    const export_t *const *tabs = dll_tables(d);
    size_t n = 0, strbytes = 0;
    for (int t = 0; tabs[t]; t++) for (const export_t *e = tabs[t]; e->name; e++) { n++; strbytes += strlen(e->name) + 1; }
    xent *x = proc_alloc((n + 1) * sizeof *x);
    if (!x) return NULL;
    size_t k = 0;
    for (int t = 0; tabs[t]; t++) for (const export_t *e = tabs[t]; e->name; e++) { x[k].name = e->name; x[k].addr = export_addr(e); x[k].prio = (int)k; k++; }
    for (size_t gap = n / 2; gap > 0; gap /= 2)            /* shell sort by name, then table priority */
        for (size_t i = gap; i < n; i++)
            for (size_t j = i; j >= gap && xcmp(&x[j - gap], &x[j]) > 0; j -= gap) { xent t = x[j]; x[j] = x[j - gap]; x[j - gap] = t; }
    size_t u = 0;                                          /* the first of equal names wins */
    for (size_t i = 0; i < n; i++) if (!u || strcmp(x[u - 1].name, x[i].name)) x[u++] = x[i];
    n = u;
    const char *nm = shown_name(d->name);
    size_t edir = 0x200, funcs = edir + 40, names = funcs + 4 * n, ords = names + 4 * n, strs = ords + 2 * n;
    size_t total = (strs + strlen(nm) + 1 + strbytes + 4095) & ~4095ull;
    u8 *img = NULL;
    for (int tries = 0; tries < 64 && !img; tries++, fake_slot++) {
        u64 want = FAKE_AREA + (u64)fake_slot * FAKE_SLOT;
        if (total > FAKE_SLOT) break;
        img = (u8 *)sys_vm_alloc(want, total, 0x3000, 0x04);
    }
    if (!img) { proc_free(x); return NULL; }
    fake_slot++;
    /* headers */
    img[0] = 'M'; img[1] = 'Z'; *(u32 *)(img + 0x3C) = 0x40;
    u8 *nt = img + 0x40;
    *(u32 *)nt = 0x4550;
    *(u16 *)(nt + 4) = 0x8664; *(u16 *)(nt + 6) = 0; *(u32 *)(nt + 8) = 0x65A0B4C0;   /* timestamp */
    *(u16 *)(nt + 20) = 0xF0; *(u16 *)(nt + 22) = 0x2022;  /* DLL | EXECUTABLE | LARGE_ADDRESS_AWARE */
    u8 *oh = nt + 24;
#ifdef __i386__
    *(u16 *)(nt + 4) = 0x14C; *(u16 *)(nt + 20) = 0xE0; *(u16 *)(nt + 22) = 0x2102;
    *(u16 *)oh = 0x10B; oh[2] = 14;
    *(u32 *)(oh + 28) = (u32)img;                          /* ImageBase */
#else
    *(u16 *)oh = 0x20B; oh[2] = 14;
    *(u64 *)(oh + 24) = (u64)img;                          /* ImageBase */
#endif
    *(u32 *)(oh + 32) = 0x1000; *(u32 *)(oh + 36) = 0x200;
    *(u16 *)(oh + 40) = 10; *(u16 *)(oh + 48) = 10;        /* OS / subsystem version 10.0 */
    *(u32 *)(oh + 56) = (u32)total; *(u32 *)(oh + 60) = 0x200;
    *(u16 *)(oh + 68) = 3; *(u16 *)(oh + 70) = 0x160;      /* console; dynamic base, NX, high entropy */
    *(u32 *)(oh + ON64(108, 92)) = 16;
    u32 str_rva = (u32)strs;
    /* export directory */
    u32 *ed = (u32 *)(img + edir);
    ed[1] = 0x65A0B4C0; ed[4] = 1; ed[5] = (u32)n; ed[6] = (u32)n;
    ed[7] = (u32)funcs; ed[8] = (u32)names; ed[9] = (u32)ords;
    ed[3] = str_rva;
    strcpy((char *)img + str_rva, nm);
    str_rva += (u32)strlen(nm) + 1;
    for (size_t i = 0; i < n; i++) {
        u64 a = (uptr)x[i].addr;
        ((u32 *)(img + funcs))[i] = (a > (uptr)img && a - (uptr)img < 0xFFFFFFFFull) ? (u32)(a - (uptr)img) : 0;
        ((u32 *)(img + names))[i] = str_rva;
        ((u16 *)(img + ords))[i] = (u16)i;
        strcpy((char *)img + str_rva, x[i].name);
        str_rva += (u32)strlen(x[i].name) + 1;
    }
    *(u32 *)(oh + ON64(112, 96)) = (u32)edir;              /* DataDirectory[EXPORT] */
    *(u32 *)(oh + ON64(116, 100)) = (u32)(str_rva - edir);
    proc_free(x);
    u32 old;
    sys_vm_protect(KA(img), total, 0x02, &old);
    m = mod_new();
    if (!m) return NULL;
    m->builtin = d;
    m->base = img;
    m->size_of_image = (u32)total;
    m->refs = 1;
    m->state = ST_READY;
    m->static_load = 1;
    m->flags = LDRP_IMAGE_DLL | LDRP_ENTRY_PROCESSED | LDRP_PROCESS_ATTACH_CALLED;
    m->load_count = 0xFFFF;
    m->original_base = (uptr)img;
    char full[160];
    fmt_snprintf(full, sizeof full, "C:\\PORTALS\\SYSTEM\\%s", nm);
    set_names(m, full, nm);
    return m;
}

/* ---- stubs for functions the built-in DLLs do not have (yet) --------------------- */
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
static size_t stub_used;
#define STUB_PAGE_BYTES (4 * 4096)

/* mov rcx, dll ; mov rdx, name ; mov rax, missing_api_called ; jmp rax */
static void *make_stub(const char *dll, const char *name)
{
    u32 o;
    if (!stub_page || stub_used >= STUB_PAGE_BYTES / 32) {
        stub_page = (u8 *)sys_vm_alloc(0, STUB_PAGE_BYTES, 0x3000, 0x04);
        stub_used = 0;
        if (!stub_page) return NULL;
    }
    u8 *c = stub_page + stub_used++ * 32;
    sys_vm_protect(KA(stub_page), STUB_PAGE_BYTES, 0x04, &o);
#ifdef __i386__
    c[0] = 0x68; *(u32 *)(c + 1) = (u32)name;              /* push name; push dll; push 0; mov eax, ...; jmp eax */
    c[5] = 0x68; *(u32 *)(c + 6) = (u32)dll;
    c[10] = 0x6A; c[11] = 0;
    c[12] = 0xB8; *(u32 *)(c + 13) = (u32)missing_api_called;
    c[17] = 0xFF; c[18] = 0xE0;
#else
    c[0] = 0x48; c[1] = 0xB9; *(u64 *)(c + 2) = (u64)dll;
    c[10] = 0x48; c[11] = 0xBA; *(u64 *)(c + 12) = (u64)name;
    c[20] = 0x48; c[21] = 0xB8; *(u64 *)(c + 22) = (u64)missing_api_called;
    c[30] = 0xFF; c[31] = 0xE0;
#endif
    sys_vm_protect(KA(stub_page), STUB_PAGE_BYTES, 0x20, &o);
    return c;
}

/* ---- TLS ------------------------------------------------------------------------------ */
typedef struct { uptr StartData, EndData, AddressOfIndex, AddressOfCallBacks; u32 SizeOfZeroFill, Characteristics; } tls_dir;
#define MAX_TLS_INDEX 64
static u64 tls_index_used;
#define MAX_THREADS 512
static u8 *thread_tebs[MAX_THREADS];                       /* live threads (for TLS of DLLs loaded later) */
static int n_threads;

static int teb_alive(u8 *t);
void ldr_each_thread(void (*fn)(u8 *teb, void *ctx), void *ctx)
{
    ldr_lock();
    for (int i = 0; i < n_threads; i++) if (thread_tebs[i] && teb_alive(thread_tebs[i])) fn(thread_tebs[i], ctx);
    ldr_unlock();
}

static tls_dir *tls_of(ldr_mod *m)
{
    if (m->builtin || m->is_data) return NULL;
    ddir *d = dir_of(m->base, 9);
    return d ? (tls_dir *)(m->base + d->va) : NULL;
}

static void tls_block_alloc(u8 *t, ldr_mod *m)
{
    tls_dir *td = tls_of(m);
    if (!td || m->tls_index < 0) return;
    size_t dsize = td->EndData > td->StartData ? td->EndData - td->StartData : 0;
    u8 *blk = proc_alloc(dsize + td->SizeOfZeroFill + 16);
    if (!blk) return;
    if (dsize) memcpy(blk, (void *)td->StartData, dsize);
    memset(blk + dsize, 0, td->SizeOfZeroFill + 16);
    ((uptr *)(t + TEB_TLS_ARRAY))[m->tls_index] = (uptr)blk;
}

static void tls_block_free(u8 *t, ldr_mod *m)
{
    if (m->tls_index < 0) return;
    uptr *slot = &((uptr *)(t + TEB_TLS_ARRAY))[m->tls_index];
    if (*slot) { proc_free((void *)*slot); *slot = 0; }
}

static int teb_alive(u8 *t)
{
    u8 mbi[48];
    if (sys_vm_query(KA(t), mbi) == ~0ull || *(u32 *)(mbi + 32) != 0x1000) return 0;   /* MEM_COMMIT */
    return TEB_SELF(t) == t;
}

/* Give a module a TLS index; if threads already run, a block for each of them. */
static void tls_setup(ldr_mod *m)
{
    tls_dir *td = tls_of(m);
    if (!td) return;
    int idx = -1;
    for (int i = 0; i < MAX_TLS_INDEX; i++) if (!(tls_index_used & (1ull << i))) { idx = i; break; }
    if (idx < 0) { kprintf("[portals] %s: out of TLS indexes\n", m->name_a); return; }
    tls_index_used |= 1ull << idx;
    m->tls_index = idx;
    m->tls_index16 = (u16)idx;
    if (td->AddressOfIndex) {
        u32 old, o2;
        sys_vm_protect(td->AddressOfIndex, 4, 0x04, &old);
        *(u32 *)td->AddressOfIndex = (u32)idx;
        if (old && old != 0x04) sys_vm_protect(td->AddressOfIndex, 4, old, &o2);
    }
    if (process_ready)
        for (int i = 0; i < n_threads; i++) if (thread_tebs[i] && teb_alive(thread_tebs[i])) tls_block_alloc(thread_tebs[i], m);
}

static void tls_release(ldr_mod *m)
{
    if (m->tls_index < 0) return;
    for (int i = 0; i < n_threads; i++) if (thread_tebs[i] && teb_alive(thread_tebs[i])) tls_block_free(thread_tebs[i], m);
    tls_index_used &= ~(1ull << m->tls_index);
    m->tls_index = -1;
}

typedef void (WINAPI *tls_cb)(void *, u32, void *);
static void call_tls_callbacks(ldr_mod *m, u32 reason, void *reserved)
{
    tls_dir *td = tls_of(m);
    if (!td || !td->AddressOfCallBacks) return;
    for (uptr *cb = (uptr *)td->AddressOfCallBacks; *cb; cb++) ((tls_cb)*cb)(m->base, reason, reserved);
}

typedef int (WINAPI *dllmain_fn)(void *, u32, void *);
static int call_entry(ldr_mod *m, u32 reason, void *reserved)
{
    call_tls_callbacks(m, reason, reserved);
    if (!m->entry || m->is_exe) return 1;
    return ((dllmain_fn)m->entry)(m->base, reason, reserved);
}

/* ---- loading ------------------------------------------------------------------------------ */
#define LF_DONT_RESOLVE     0x00000001
#define LF_AS_DATAFILE      0x00000002
#define LF_ALTERED_SEARCH   0x00000008
#define LF_AS_IMAGE_RES     0x00000020
#define LF_AS_DATAFILE_EXCL 0x00000040
#define LF_SEARCH_DLL_DIR   0x00000100
#define LF_SEARCH_APP_DIR   0x00000200
#define LF_SEARCH_USER_DIRS 0x00000400
#define LF_SEARCH_SYSTEM32  0x00000800
#define LF_SEARCH_DEFAULT   0x00001000
#define LF_SEARCH_MASK      0x00001F00

static char dll_dir[264];                                  /* SetDllDirectory */
static char user_dirs[8][264];                             /* AddDllDirectory */
static u32 default_search;                                 /* SetDefaultDllDirectories */

static int strnicmp_(const char *a, const char *b, size_t n) { for (; n; n--, a++, b++) { const int d = tolower_((u8)*a) - tolower_((u8)*b); if (d || !*a) return d; } return 0; }
static ldr_mod *load_dll(const char *name, int static_load, u32 flags, const char *dll_dir_hint, u32 *err);
/* ---- a trace of the calls to the built-in DLLs, for finding out why a program does not work ------
 * With PORTALS_TRACE=1 in its environment ("set PORTALS_TRACE=1" in the kernel's shell), every
 * call of a program or its DLLs to one of our functions is written to the console: the name, four
 * arguments (text where they point to some) and the last error at that moment. The C runtime
 * is left out unless PORTALS_TRACE=2, locks, heaps and the like unless it is 3. */
int ldr_tracing;                                           /* 0, 1 or 2 */
#define tracing ldr_tracing
typedef struct { void *real; const char *name; } trace_ent;
void trace_common(void);                                   /* (32-bit programs: sys32.S) */
#ifndef __i386__
__asm__(".text\n.globl trace_common\ntrace_common:\n"
        " push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n sub $0x80, %rsp\n"
        " movdqu %xmm0, 0x20(%rsp)\n movdqu %xmm1, 0x30(%rsp)\n movdqu %xmm2, 0x40(%rsp)\n movdqu %xmm3, 0x50(%rsp)\n movq %rax, 0x60(%rsp)\n"
        " mov %r10, %rcx\n lea 0x80(%rsp), %rdx\n call trace_log\n"
        " movdqu 0x20(%rsp), %xmm0\n movdqu 0x30(%rsp), %xmm1\n movdqu 0x40(%rsp), %xmm2\n movdqu 0x50(%rsp), %xmm3\n movq 0x60(%rsp), %rax\n"
        " add $0x80, %rsp\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n jmp *(%r10)\n");
#endif
static int trace_text(u64 a, char *o, size_t n, int wide)
{
    u8 mbi[48];
    o[0] = 0;
    if (a < 0x10000 || a >> 47 || sys_vm_query(a, mbi) == ~0ull || *(u32 *)(mbi + 32) != 0x1000 || (*(u32 *)(mbi + 36) & 0x101)) return 0;
    u64 left = *(u64 *)mbi + *(u64 *)(mbi + 24) - a;
    size_t k = 0;
    for (size_t i = 0; i < n - 1 && (i + 1) * (wide ? 2 : 1) <= left; i++) {
        u32 c = wide ? ((const wchar *)a)[i] : ((const u8 *)a)[i];
        if (!c) break;
        if (c < 32 && c != 10 && c != 13 && c != 9) { k = 0; break; }
        o[k++] = c < 32 || c > 126 ? '.' : (char)c;
    }
    o[k] = 0;
    return k >= 2;
}
__attribute__((used)) void trace_log(const trace_ent *e, const uptr *saved)
{
    u32 err = TEB_LAST_ERROR(teb());
    char t[4][64];
    u64 a[4] = { ON64(saved[4], saved[1]), ON64(saved[3], saved[2]), ON64(saved[2], saved[3]), ON64(saved[1], saved[4]) }, from = ON64(saved[5], saved[0]);
    char line[420];
    size_t o = (size_t)fmt_snprintf(line, sizeof line, "[trace %x] %s(", (u32)TEB_TID(teb()), e->name);
    for (int i = 0; i < 4 && o < 380; i++) {
        const char *q = trace_text(a[i], t[i], sizeof t[i], 0) ? "" : trace_text(a[i], t[i], sizeof t[i], 1) ? "L" : NULL;
        o += (size_t)(q ? fmt_snprintf(line + o, sizeof line - o, "%s%s\"%s\"", i ? ", " : "", q, t[i]) : fmt_snprintf(line + o, sizeof line - o, "%s%llx", i ? ", " : "", a[i]));
    }
    if (o > sizeof line - 40) o = sizeof line - 40;
    o += (size_t)fmt_snprintf(line + o, sizeof line - o, ") from %llx err=%u\n", from, err);
    con_write(line, o < sizeof line ? o : sizeof line - 1);
    TEB_LAST_ERROR(teb()) = err;
}
static void *trace_thunk(ldr_mod *dep, const char *name, void *addr)
{
    static u8 *page;
    static u32 used;
    const char *d = dep->builtin->name;
    if (tracing < 2 && (!strncmp(d, "ucrt", 4) || !strncmp(d, "msvc", 4) || !strncmp(d, "vcrun", 5) || !strncmp(d, "api-ms-win-crt", 14))) return addr;
    if (!strncmp(d, "ucrt", 4) || !strncmp(d, "msvc", 4)) { u8 mbi[48]; sys_vm_query(KA(addr), mbi); if (!(*(u32 *)(mbi + 36) & 0xF0)) return addr; }     /* a variable */
    /* what would drown the rest (all of it with 3) */
    static const char *const noisy[] = { "CriticalSection", "Heap", "Fls", "Tls", "LastError", "SRWLock", "MultiByte", "WideChar", "QueryPerf", "SystemTime", "ConditionVar", "GetTickCount", "SwitchToThread", "GetCurrent", NULL };
    for (int i = 0; tracing < 3 && noisy[i]; i++) if (strstr(name, noisy[i])) return addr;
    trace_ent *e = proc_alloc(sizeof *e);
    char *n = proc_alloc(strlen(name) + 1);
    if (!e || !n) return addr;
    e->real = addr; e->name = strcpy(n, name);
    if (!page || used + 32 > 65536) { page = (u8 *)sys_vm_alloc(0, 65536, 0x3000, 0x40); used = 0; if (!page) return addr; }
    u8 *c = page + used, *r = c;
    used += 32;
#ifdef __i386__
    *c++ = 0xB8; memcpy(c, &e, 4); c += 4;                  /* mov eax, e */
    *c++ = 0xE9; *(u32 *)c = (u32)trace_common - (u32)(c + 4);     /* jmp trace_common */
#else
    *c++ = 0x49; *c++ = 0xBA; memcpy(c, &e, 8); c += 8;     /* mov r10, e */
    void *tc = (void *)trace_common;
    *c++ = 0x49; *c++ = 0xBB; memcpy(c, &tc, 8); c += 8;    /* mov r11, trace_common */
    *c++ = 0x41; *c++ = 0xFF; *c++ = 0xE3;                  /* jmp r11 */
#endif
    return r;
}

static void *get_export(ldr_mod *m, const char *name, u32 ord, int depth, u32 *err);
static void release(ldr_mod *m);
int ldr_init_module(ldr_mod *m);

/* The current directory: kernel32's GetCurrentDirectoryA (files.c keeps it
 * in the kernel), else the one in the process parameters. */
static void current_dir(char *out, size_t n)
{
    typedef u32 (WINAPI *gcd_fn)(u32, char *);
    static gcd_fn gcd;
    if (!gcd) gcd = (gcd_fn)find_export(find_dll("kernel32.dll"), "GetCurrentDirectoryA");
    u32 k = gcd ? gcd((u32)n, out) : 0;
    if (k && k < n) return;
    u8 *pp = PEB_PARAMS(cur->peb);
    USTR *cd = (USTR *)(pp + PP_CWD);
    k = cd->Buffer ? (u32)utf16_to_utf8(cd->Buffer, cd->Length / 2, out, n - 1) : 0;
    out[k] = 0;
    if (!k) strcpy(out, "C:\\PORTALS\\APPS\\");
}

static void join(char *out, size_t n, const char *dir, const char *file)
{
    size_t l = strlen(dir);
    fmt_snprintf(out, n, "%s%s%s", dir, (l && dir[l - 1] != '\\') ? "\\" : "", file);
}

/* "sub\x.dll" -> "C:\cwd\sub\x.dll"; "\x.dll" -> "C:\x.dll"; resolves . and .. */
static void absolute(const char *in, char *out, size_t n)
{
    char tmp[600];
    if (in[0] && in[1] == ':' && (in[2] == '\\')) strncpy(tmp, in, sizeof tmp - 1);
    else if (in[0] == '\\' && in[1] == '\\') strncpy(tmp, in, sizeof tmp - 1);
    else if (in[0] == '\\') { char cd[264]; current_dir(cd, sizeof cd); fmt_snprintf(tmp, sizeof tmp, "%c:%s", cd[0], in); }
    else { char cd[264]; current_dir(cd, sizeof cd); join(tmp, sizeof tmp, cd, in); }
    tmp[sizeof tmp - 1] = 0;
    /* normalise . and .. */
    char *parts[64]; int np = 0;
    char *s = tmp + 2;
    char prefix[3] = { tmp[0], tmp[1], 0 };
    while (*s && np < 64) {
        while (*s == '\\') *s++ = 0;
        if (!*s) break;
        char *p = s;
        while (*s && *s != '\\') s++;
        if (*s) *s++ = 0;
        if (!strcmp(p, ".")) continue;
        if (!strcmp(p, "..")) { if (np) np--; continue; }
        parts[np++] = p;
    }
    size_t k = 0;
    out[0] = 0;
    k = (size_t)fmt_snprintf(out, n, "%s", prefix);
    for (int i = 0; i < np && k < n; i++) k += (size_t)fmt_snprintf(out + k, n - k, "\\%s", parts[i]);
    if (!np && k + 1 < n) { out[k++] = '\\'; out[k] = 0; }
}

/* Map a DLL file and build its module (imports not resolved yet). */
static ldr_mod *map_file(const char *path, int static_load, u32 flags, u32 *err)
{
    u64 out[2] = { 0, 0 };
    u64 r = sys_map_image(path, out, (flags & (LF_AS_DATAFILE | LF_AS_DATAFILE_EXCL | LF_AS_IMAGE_RES)) != 0);      /* resources: from files of the other kind too */
    if (r) { *err = (u32)r; return NULL; }
    ldr_mod *m = mod_new();
    if (!m) { sys_vm_free(out[0], 0, 0x8000); *err = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    m->base = (u8 *)out[0];
    m->size_of_image = (u32)out[1];
    u8 *nt = nt_of(m->base);
    u32 ep = *(u32 *)(nt + 0x28);
    int is_dll = (*(u16 *)(nt + 22) & 0x2000) != 0;
    m->entry = (ep && is_dll) ? m->base + ep : NULL;
    m->timestamp = *(u32 *)(nt + 8);
    m->original_base = base_field(m->base);
    m->static_load = static_load;
    m->flags = is_dll ? LDRP_IMAGE_DLL : 0;
    m->load_count = 1;
    m->ref_count = 1;
    m->load_reason = static_load ? 0 : 4;                  /* LoadReasonStaticDependency / DynamicLoad */
    set_names(m, path, NULL);
    range_add((uptr)m->base, m->size_of_image);
    return m;
}

/* Resolve the import table of m (loads its dependencies). lenient: a missing
 * DLL or function becomes a stub that stops the program if called. */
/* flags, hint: how m itself was looked for (LOAD_LIBRARY_SEARCH_*, LOAD_WITH_ALTERED_SEARCH_PATH) and the folder of the DLL that
 * was asked for: both hold for everything it brings along, as on Windows. */
static int snap_imports(ldr_mod *m, int lenient, u32 flags, const char *hint)
{
    ddir *id = dir_of(m->base, 1);
    if (!id) return 0;
    int missing = 0;
    const char *first_dll = NULL, *first = NULL;
    char dirhint[264];
    strncpy(dirhint, m->path_a, sizeof dirhint - 1); dirhint[sizeof dirhint - 1] = 0;
    char *bs = strrchr(dirhint, '\\'); if (bs) bs[1] = 0; else dirhint[0] = 0;
    for (u32 *d = (u32 *)(m->base + id->va); d[3] || d[4]; d += 5) {   /* OriginalFirstThunk, TimeDate, Fwd, Name, FirstThunk */
        if (!d[3]) continue;
        const char *dllname = (const char *)(m->base + d[3]);
        u32 err = 0;
        ldr_mod *dep = load_dll(dllname, m->static_load, flags & (LF_SEARCH_MASK | LF_ALTERED_SEARCH), hint && *hint ? hint : dirhint, &err);
        if (dep && dep->state == ST_MAPPED) {               /* its own imports failed */
            release(dep);
            dep = NULL;
            if (!err) err = ERROR_PROC_NOT_FOUND;
        }
        if (!dep && !lenient) {
            kprintf("[portals] %s needs %s, which was not found\n", m->name_a, dllname);
            set_err(err ? err : ERROR_MOD_NOT_FOUND);
            return -1;
        }
        if (dep) add_dep(m, dep);
        uptr *lookup = (uptr *)(m->base + (d[0] ? d[0] : d[4]));
        uptr *iat = (uptr *)(m->base + d[4]);
        size_t n = 0;
        while (lookup[n]) n++;
        u32 old, o2;
        sys_vm_protect(KA(iat), (n + 1) * sizeof *iat, 0x04, &old);
        for (size_t i = 0; i < n; i++) {
            const char *fname;
            void *addr = NULL;
            u32 e2 = 0;
            if (lookup[i] & ORDINAL_FLAG) {
                fname = (const char *)(uintptr_t)(lookup[i] & 0xFFFF);
                if (dep) addr = get_export(dep, NULL, (u32)(lookup[i] & 0xFFFF), 0, &e2);
            } else {
                fname = (const char *)(m->base + (u32)lookup[i] + 2);
                if (dep) addr = get_export(dep, fname, *(u16 *)(m->base + (u32)lookup[i]) | 0x80000000u, 0, &e2);
            }
            if (addr && tracing && dep->builtin && !(lookup[i] & ORDINAL_FLAG)) addr = trace_thunk(dep, fname, addr);
            if (!addr) {
                if (dep && !dep->builtin && !lenient) {
                    if ((uintptr_t)fname < 0x10000) kprintf("[portals] %s: %s has no ordinal %u\n", m->name_a, dllname, (unsigned)(uintptr_t)fname);
                    else kprintf("[portals] %s: %s has no function %s\n", m->name_a, dllname, fname);
                    if (old && old != 0x04) sys_vm_protect(KA(iat), (n + 1) * sizeof *iat, old, &o2);
                    set_err(ERROR_PROC_NOT_FOUND);
                    return -1;
                }
                if (!missing) { first_dll = dllname; first = fname; }
                missing++;
                if (ldr_tracing) { if ((uptr)fname < 0x10000) kprintf("[trace] missing: %s ordinal %u\n", dllname, (unsigned)(uptr)fname); else kprintf("[trace] missing: %s!%s\n", dllname, fname); }
                addr = make_stub(dllname, fname);
                if (!addr) { kprintf("[portals] %s: too many missing imports\n", m->name_a); return -1; }
            }
            iat[i] = (uptr)addr;
        }
        if (old && old != 0x04) sys_vm_protect(KA(iat), (n + 1) * sizeof *iat, old, &o2);
    }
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

static ldr_mod *find_loaded_name(const char *lname)
{
    ldr_mod *m;
    FOR_MODS(m) if (!m->is_data && !stricmp_(m->name_a, lname)) return m;
    return NULL;
}
static ldr_mod *find_loaded_path(const char *path)
{
    ldr_mod *m;
    FOR_MODS(m) if (!m->builtin && !stricmp_(m->path_a, path)) return m;
    return NULL;
}

#define MAX_DIRS 160                             /* (a PATH of 32767 characters is allowed, and developers' ones are long) */
/* Try each folder of the search order; returns the module or NULL (err set). */
static ldr_mod *search_dirs(const char *file, int static_load, u32 flags, const char *hint, u32 *err, char *path_env)      /* path_env: a copy of PATH, or NULL */
{
    const char *dirs[MAX_DIRS];
    int nd = 0;
    char appdir[264], cwd[264];
    strncpy(appdir, cur->path, sizeof appdir - 1); appdir[sizeof appdir - 1] = 0;
    char *bs = strrchr(appdir, '\\'); if (bs) *bs = 0;
    current_dir(cwd, sizeof cwd);
    u32 sf = flags & LF_SEARCH_MASK;
    if (!sf && default_search) sf = default_search;
    if (sf) {
        if (sf & LF_SEARCH_DEFAULT) sf |= LF_SEARCH_APP_DIR | LF_SEARCH_USER_DIRS | LF_SEARCH_SYSTEM32;
        if ((sf & LF_SEARCH_DLL_DIR) && hint && *hint) dirs[nd++] = hint;
        if (sf & LF_SEARCH_APP_DIR) dirs[nd++] = appdir;
        if (sf & LF_SEARCH_USER_DIRS) { for (int i = 0; i < 8; i++) if (user_dirs[i][0]) dirs[nd++] = user_dirs[i]; if (dll_dir[0]) dirs[nd++] = dll_dir; }
        if (sf & LF_SEARCH_SYSTEM32) dirs[nd++] = SYSTEM_DIR;
    } else {
        if ((flags & LF_ALTERED_SEARCH) && hint && *hint) dirs[nd++] = hint;
        dirs[nd++] = appdir;
        if (dll_dir[0]) dirs[nd++] = dll_dir;
        dirs[nd++] = cwd;
        dirs[nd++] = SYSTEM_DIR;
        if (path_env) {
            char *s = path_env;
            while (*s && nd < MAX_DIRS) {
                char *p = s;
                while (*s && *s != ';') s++;
                if (*s) *s++ = 0;
                if (*p) dirs[nd++] = p;
            }
        }
    }
    *err = ERROR_MOD_NOT_FOUND;
    for (int i = 0; i < nd; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            size_t a = strlen(dirs[i]), b = strlen(dirs[j]);
            if (a && dirs[i][a - 1] == '\\') a--;
            if (b && dirs[j][b - 1] == '\\') b--;
            if (a == b && !strncmp(dirs[i], dirs[j], a)) { dup = 1; break; }   /* (case: good enough) */
        }
        if (dup) continue;
        char cand[600], full[264];
        join(cand, sizeof cand, dirs[i], file);
        absolute(cand, full, sizeof full);
        ldr_mod *m = find_loaded_path(full);
        if (m) { m->refs++; return m; }
        u32 e = 0;
        m = map_file(full, static_load, flags, &e);
        if (m) return m;
        if (e != ERROR_FILE_NOT_FOUND && e != 3) { *err = e == 193 ? ERROR_BAD_EXE_FORMAT : e; return NULL; }
    }
    return NULL;
}
static ldr_mod *search_and_map(const char *file, int static_load, u32 flags, const char *hint, u32 *err)
{
    extern const char *env_get(const char *name);
    const char *pe = env_get("PATH");
    char *copy = pe ? proc_alloc(strlen(pe) + 1) : NULL;
    if (copy) memcpy(copy, pe, strlen(pe) + 1);
    ldr_mod *m = search_dirs(file, static_load, flags, hint, err, copy);
    proc_free(copy);
    return m;
}

/* Find or load a DLL (no initialisation). Adds a reference. */
static ldr_mod *load_dll(const char *name, int static_load, u32 flags, const char *hint, u32 *err)
{
    char nm[600];
    size_t i = 0;
    for (; name[i] && i < sizeof nm - 6; i++) nm[i] = name[i] == '/' ? '\\' : name[i];
    nm[i] = 0;
    char *b = (char *)base_of(nm);
    if (!*b) { *err = ERROR_MOD_NOT_FOUND; return NULL; }
    size_t bl = strlen(b);
    if (b[bl - 1] == '.') b[bl - 1] = 0;                   /* "name." = no extension */
    else if (!strchr(b, '.')) strcat(b, ".dll");
    int has_path = b != nm;
    ldr_mod *m;
    if (!has_path) {
        char l[600];
        strcpy(l, nm); lower(l);
        const char *host = apiset_host(l);
        if (!host) { *err = ERROR_MOD_NOT_FOUND; return NULL; }
        int mapped = host != l;
        if (mapped) strcpy(l, host);
        m = find_loaded_name(l);
        if (m) { if (!m->builtin && !m->is_exe) m->refs++; return m; }
        const dll_t *d = find_dll(l);
        if (d && !strncmp(l, "vcruntime", 9) && (m = search_and_map(b, static_load, flags, hint, err))) d = NULL;     /* the program's own copy goes first */
        if (d) {
            m = builtin_module(d);
            if (!m) *err = ERROR_NOT_ENOUGH_MEMORY;
            return m;
        }
        if (mapped) strcpy(b, l);                          /* an API set resolved to a DLL file */
        if (!m) m = search_and_map(b, static_load, flags, hint, err);
    } else {
        char full[264];
        absolute(nm, full, sizeof full);
        m = find_loaded_path(full);
        if (m) { m->refs++; return m; }
        u32 e = 0;
        m = map_file(full, static_load, flags, &e);
        if (!m && (e == ERROR_FILE_NOT_FOUND || e == 3)) {
            /* a DLL of ours by its place in the system folder: there is no file, but it is there (setup programs do that) */
            char *fb = (char *)base_of(full);
            const size_t dl = (size_t)(fb - full);
            const dll_t *d = NULL;
            if ((dl == 18 && !strnicmp_(full, "C:\\PORTALS\\SYSTEM\\", 18)) || (dl == 20 && !strnicmp_(full, "C:\\PORTALS\\SYSWOW64\\", 20))) d = find_dll(fb);
            if (d) m = builtin_module(d);
            e = ERROR_MOD_NOT_FOUND;
        }
        if (!m) *err = e;
    }
    if (!m) return NULL;
    if (m->state != ST_MAPPED || m->is_data) return m;     /* already loaded (as a module of its own) */
    if (flags & (LF_AS_DATAFILE | LF_AS_DATAFILE_EXCL | LF_AS_IMAGE_RES)) {   /* resources only */
        m->is_data = 1; m->state = ST_READY;
        range_del((uptr)m->base);
        return m;
    }
    if (flags & LF_DONT_RESOLVE) { m->state = ST_READY; return m; }
    m->state = ST_SNAPPED;
    if (snap_imports(m, static_load, flags, has_path ? NULL : hint) < 0) { m->state = ST_MAPPED; *err = TEB_LAST_ERROR(teb()); return m; }
    tls_setup(m);
    return m;
}

/* ---- exports ---------------------------------------------------------------------------- */
static void *builtin_export(ldr_mod *m, const char *name, u32 ord)
{
    const dll_t *d = m->builtin;
    if (name) return find_export(d, name);
    if (ws2_32_ordinal_name && (!strcmp(d->name, "ws2_32.dll") || !strcmp(d->name, "wsock32.dll"))) {
        const char *byname = ws2_32_ordinal_name((u16)ord);
        if (byname) return find_export(d, byname);
    }
    if (builtin_ordinal_name) {                            /* other built-in DLLs imported by ordinal (oleaut32) */
        const char *byname = builtin_ordinal_name(d->name, (u16)ord);
        if (byname) return find_export(d, byname);
    }
    ddir *ed = dir_of(m->base, 0);
    if (!ed) return NULL;
    u32 *ex = (u32 *)(m->base + ed->va);
    u32 idx = ord - ex[4];
    if (idx >= ex[6]) return NULL;
    return find_export(d, (const char *)(m->base + ((u32 *)(m->base + ex[8]))[idx]));
}

/* name, or ordinal (name NULL). For names, ord may carry the import hint | 0x80000000. */
static void *get_export(ldr_mod *m, const char *name, u32 ord, int depth, u32 *err)
{
    *err = ERROR_PROC_NOT_FOUND;
    if (!m || depth > 16) return NULL;
    if (m->builtin) return builtin_export(m, name, ord);
    ddir *ed = dir_of(m->base, 0);
    if (!ed) return NULL;
    u8 *b = m->base;
    u32 *ex = (u32 *)(b + ed->va);
    u32 nfun = ex[5], nnames = ex[6];
    u32 *funcs = (u32 *)(b + ex[7]), *names = (u32 *)(b + ex[8]);
    u16 *ords = (u16 *)(b + ex[9]);
    u32 idx = ~0u;
    if (name) {
        u32 hint = (ord & 0x80000000u) ? (ord & 0xFFFF) : ~0u;
        if (hint < nnames && !strcmp((const char *)(b + names[hint]), name)) idx = ords[hint];
        else {
            u32 lo = 0, hi = nnames;
            while (lo < hi) {
                u32 mid = (lo + hi) / 2;
                int c = strcmp(name, (const char *)(b + names[mid]));
                if (!c) { idx = ords[mid]; break; }
                if (c < 0) hi = mid; else lo = mid + 1;
            }
            if (idx == ~0u) for (u32 i = 0; i < nnames; i++)    /* not sorted? */
                if (!strcmp(name, (const char *)(b + names[i]))) { idx = ords[i]; break; }
        }
    } else idx = ord - ex[4];
    if (idx >= nfun || !funcs[idx]) return NULL;
    u32 rva = funcs[idx];
    if (rva >= ed->va && rva < ed->va + ed->size) {        /* forwarder: "DLL.Function" or "DLL.#ordinal" */
        const char *f = (const char *)(b + rva);
        const char *dot = strrchr(f, '.');
        if (!dot || dot - f > 250) return NULL;
        char dll[260];
        memcpy(dll, f, (size_t)(dot - f)); dll[dot - f] = 0;
        u32 e = 0;
        ldr_mod *t = load_dll(dll, m->static_load, 0, NULL, &e);
        if (!t) { *err = e; return NULL; }
        if (t != m) {
            int known = 0;
            for (int i = 0; i < m->ndeps; i++) if (m->deps[i] == t) known = 1;
            if (known) { if (!t->builtin && !t->is_exe) t->refs--; }
            else add_dep(m, t);
            if (process_ready && t->state == ST_SNAPPED) ldr_init_module(t);
        }
        if (dot[1] == '#') return get_export(t, NULL, (u32)strtol(dot + 2, NULL, 10), depth + 1, err);
        return get_export(t, dot + 1, 0, depth + 1, err);
    }
    return b + rva;
}

/* ---- initialisation and unloading ------------------------------------------------------- */
int ldr_init_module(ldr_mod *m)
{
    if (m->builtin || m->is_exe || m->is_data || m->state != ST_SNAPPED) return 0;
    m->state = ST_INITIALIZING;
    for (int i = 0; i < m->ndeps; i++) if (ldr_init_module(m->deps[i]) < 0) return -1;
    list_add(&ldr->init, &m->init_links);
    ldr->EntryInProgress = m->base;
    int ok = call_entry(m, DLL_PROCESS_ATTACH, m->static_load ? (void *)1 : NULL);
    ldr->EntryInProgress = NULL;
    if (!ok) {
        kprintf("[portals] %s: DllMain failed (returned FALSE)\n", m->name_a);
        if (!m->static_load) call_entry(m, DLL_PROCESS_DETACH, NULL);
        list_del(&m->init_links);
        m->state = ST_MAPPED;
        return -1;
    }
    m->flags |= LDRP_ENTRY_PROCESSED | LDRP_PROCESS_ATTACH_CALLED;
    m->state = ST_READY;
    return 0;
}

static void release(ldr_mod *m);
static void unload(ldr_mod *m)
{
    if (m->state == ST_READY && (m->flags & LDRP_PROCESS_ATTACH_CALLED)) {
        call_entry(m, DLL_PROCESS_DETACH, NULL);
        list_del(&m->init_links);
    }
    list_del(&m->load_links);
    list_del(&m->mem_links);
    range_del((uptr)m->base);
    tls_release(m);
    for (int i = m->ndeps - 1; i >= 0; i--) release(m->deps[i]);
    sys_vm_free(KA(m->base), 0, 0x8000);
    proc_free(m->deps);
    proc_free(m);
}

static void release(ldr_mod *m)
{
    if (!m || m->builtin || m->is_exe) return;
    if (m->load_count == 0xFFFF) return;                   /* pinned */
    if (m->refs <= 0) return;                              /* it is being unloaded: its DllMain lets go of a DLL that uses it in turn */
    if (--m->refs > 0) { m->load_count = (u16)m->refs; m->ref_count = (u32)m->refs; return; }
    unload(m);
}

/* ---- process and thread start / end ----------------------------------------------------- */
static void register_thread(u8 *t)
{
    for (int i = 0; i < n_threads; i++) if (!thread_tebs[i] || !teb_alive(thread_tebs[i])) { thread_tebs[i] = t; return; }
    if (n_threads < MAX_THREADS) thread_tebs[n_threads++] = t;
}

/* Called by ldr_start: build the module lists, load the program's DLLs,
 * initialise them. Returns 0, or an NTSTATUS to end the process with. */
u32 ldr_process_init(u8 *image, u8 *peb)
{
    extern const char *env_get(const char *name);
    const char *tr = env_get("PORTALS_TRACE");
    tracing = tr && *tr >= '1' ? *tr - '0' : 0;
    ldr = proc_alloc(sizeof *ldr);
    if (!ldr) return 0xC0000017;
    memset(ldr, 0, sizeof *ldr);
    ldr->Length = sizeof *ldr;
    ldr->Initialized = 1;
    list_init(&ldr->load); list_init(&ldr->mem); list_init(&ldr->init);
    *(PEB_LDR **)(peb + PEB_LDR_AT) = ldr;
    ldr_lock();
    exe_mod = mod_new();
    exe_mod->base = image;
    exe_mod->is_exe = 1;
    exe_mod->size_of_image = *(u32 *)(nt_of(image) + 0x50);
    exe_mod->entry = image + *(u32 *)(nt_of(image) + 0x28);
    exe_mod->timestamp = *(u32 *)(nt_of(image) + 8);
    exe_mod->static_load = 1;
    exe_mod->state = ST_SNAPPED;
    exe_mod->flags = LDRP_ENTRY_PROCESSED;
    exe_mod->load_count = 0xFFFF;
    exe_mod->original_base = base_field(image);
    set_names(exe_mod, cur->path, cur->name);
    /* like Windows: ntdll and kernel32 come right after the program */
    builtin_module(find_dll("ntdll.dll"));
    builtin_module(find_dll("kernel32.dll"));
    register_thread(teb());
    tls_setup(exe_mod);                                    /* the program's TLS gets index 0 */
    if (snap_imports(exe_mod, 1, 0, NULL) < 0) { ldr_unlock(); return 0xC0000135; }   /* STATUS_DLL_NOT_FOUND */
    ldr_mod *m;
    FOR_MODS(m) tls_block_alloc(teb(), m);
    for (int i = 0; i < exe_mod->ndeps; i++)
        if (ldr_init_module(exe_mod->deps[i]) < 0) { ldr_unlock(); return 0xC0000142; }   /* STATUS_DLL_INIT_FAILED */
    exe_mod->state = ST_READY;
    process_ready = 1;
    call_tls_callbacks(exe_mod, DLL_PROCESS_ATTACH, (void *)1);
    ldr_unlock();
    return 0;
}

void ldr_thread_attach(void)
{
    ldr_lock();
    u8 *t = teb();
    register_thread(t);
    ldr_mod *m;
    FOR_MODS(m) tls_block_alloc(t, m);
    for (LE *e = ldr->init.Flink; e != &ldr->init; e = e->Flink) {
        ldr_mod *d = FROM_INIT(e);
        if (!d->no_thread_calls && d->state == ST_READY) call_entry(d, DLL_THREAD_ATTACH, NULL);
    }
    call_tls_callbacks(exe_mod, DLL_THREAD_ATTACH, NULL);
    ldr_unlock();
}

void fls_thread_exit(void);                                /* k32x.c */
void tls_thread_exit(void);                                /* kernel32.c */
void ldr_thread_detach(void)
{
    if (!ldr) return;
    fls_thread_exit();                                     /* FlsAlloc callbacks */
    ldr_lock();
    call_tls_callbacks(exe_mod, DLL_THREAD_DETACH, NULL);
    for (LE *e = ldr->init.Blink; e != &ldr->init; e = e->Blink) {
        ldr_mod *d = FROM_INIT(e);
        if (!d->no_thread_calls && d->state == ST_READY) call_entry(d, DLL_THREAD_DETACH, NULL);
    }
    u8 *t = teb();
    ldr_mod *m;
    FOR_MODS(m) tls_block_free(t, m);
    for (int i = 0; i < n_threads; i++) if (thread_tebs[i] == t) thread_tebs[i] = NULL;
    ldr_unlock();
    tls_thread_exit();
}

/* ExitProcess: TLS callbacks and DllMain(DLL_PROCESS_DETACH), newest first. */
void ldr_process_detach(void)
{
    if (!ldr || !exe_mod) return;
    ldr_lock();
    ldr->ShutdownInProgress = 1;
    ldr->ShutdownThreadId = (void *)(u64)current_tid_u();
    call_tls_callbacks(exe_mod, DLL_PROCESS_DETACH, (void *)1);
    for (LE *e = ldr->init.Blink; e != &ldr->init; e = e->Blink) {
        ldr_mod *d = FROM_INIT(e);
        if (d->state == ST_READY && (d->flags & LDRP_PROCESS_ATTACH_CALLED)) {
            d->flags &= ~LDRP_PROCESS_ATTACH_CALLED;
            call_entry(d, DLL_PROCESS_DETACH, (void *)1);
        }
    }
    ldr_unlock();
}

/* ---- the Win32 functions ------------------------------------------------------------------ */
typedef int BOOL;
static void w2u(const wchar *w, char *out, size_t n)
{
    size_t k = w ? utf16_to_utf8(w, wcslen(w), out, n - 1) : 0;
    out[k] = 0;
}

static void *load_library(const char *name, u32 flags)
{
    if (!name || !*name) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    ldr_lock();
    u32 err = 0;
    ldr_mod *m = load_dll(name, 0, flags, NULL, &err);
    void *r = NULL;
    if (m && m->state == ST_MAPPED) {                      /* imports failed */
        release(m);
        set_err(err ? err : ERROR_PROC_NOT_FOUND);
    } else if (m) {
        if (m->is_data) r = m->base + ((flags & LF_AS_IMAGE_RES) ? 2 : 1);
        else if (ldr_init_module(m) < 0) { release(m); set_err(ERROR_DLL_INIT_FAILED); }
        else r = m->base;
    } else set_err(err ? err : ERROR_MOD_NOT_FOUND);
    ldr_unlock();
    return r;
}

void *WINAPI LoadLibraryExA(const char *name, void *file, u32 flags) { (void)file; return load_library(name, flags); }
void *WINAPI LoadLibraryA(const char *name) { return load_library(name, 0); }
void *WINAPI LoadLibraryExW(const wchar *name, void *file, u32 flags)
{
    (void)file;
    if (!name) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    char n[600]; w2u(name, n, sizeof n);
    return load_library(n, flags);
}
void *WINAPI LoadLibraryW(const wchar *name) { return LoadLibraryExW(name, NULL, 0); }
static void *WINAPI LoadPackagedLibrary(const wchar *n, u32 r) { (void)n; (void)r; set_err(15700); return NULL; }  /* APPMODEL_ERROR_NO_PACKAGE */

BOOL WINAPI FreeLibrary(void *h)
{
    ldr_lock();
    ldr_mod *m = mod_by_base(h);
    BOOL r = m != NULL;
    if (m && ldr->ShutdownInProgress) { }                  /* the process ends: nothing is unmapped any more, as in Windows (DllMain may still be about to use it) */
    else if (m) release(m);
    else set_err(ERROR_INVALID_HANDLE);
    ldr_unlock();
    return r;
}
void WINAPI thread_exit_current(u32 code);
static void WINAPI FreeLibraryAndExitThread(void *h, u32 code) { FreeLibrary(h); thread_exit_current(code); }

BOOL WINAPI DisableThreadLibraryCalls(void *h)
{
    ldr_lock();
    ldr_mod *m = mod_by_base(h);
    if (m) { m->no_thread_calls = 1; m->flags |= LDRP_DONT_CALL_FOR_THREADS; }
    ldr_unlock();
    if (!m) set_err(ERROR_INVALID_HANDLE);
    return m != NULL;
}

void *WINAPI GetProcAddress(void *h, const char *name)
{
    ldr_lock();
    ldr_mod *m = h ? mod_by_base(h) : exe_mod;
    void *r = NULL;
    u32 err = ERROR_PROC_NOT_FOUND;
    if (!m || m->is_data) err = ERROR_MOD_NOT_FOUND;
    else if ((uintptr_t)name < 0x10000) r = get_export(m, NULL, (u32)(uintptr_t)name, 0, &err);
    else {
        r = get_export(m, name, 0, 0, &err);
        if (r && tracing && m && m->builtin) r = trace_thunk(m, name, r);
        else if (tracing && !r) kprintf("[trace] GetProcAddress %s: not found\n", name);
    }
    ldr_unlock();
    if (!r) set_err(err);
    return r;
}

/* the module of an address: real images first, then the built-in DLL that exports it */
static ldr_mod *module_of_address(u64 a)
{
    ldr_mod *m = mod_by_addr(a);
    if (m) return m;
    u64 pb = (uptr)__ImageBase;
    if (a >= pb && a < pb + *(u32 *)(nt_of(__ImageBase) + 0x50)) {
        FOR_MODS(m) if (m->builtin) {
            for (const export_t *const *t = dll_tables(m->builtin); *t; t++)
                for (const export_t *e = *t; e->name; e++) if ((uptr)e->addr == a || (uptr)export_addr(e) == a) return m;
        }
        return builtin_module(find_dll("kernel32.dll"));
    }
    return NULL;
}

static ldr_mod *module_by_name(const char *name)
{
    char nm[600];
    size_t i = 0;
    for (; name[i] && i < sizeof nm - 6; i++) nm[i] = name[i] == '/' ? '\\' : name[i];
    nm[i] = 0;
    char *b = (char *)base_of(nm);
    size_t bl = strlen(b);
    if (bl && b[bl - 1] == '.') b[bl - 1] = 0;
    else if (!strchr(b, '.')) strcat(b, ".dll");
    if (b != nm) {
        char full[264];
        absolute(nm, full, sizeof full);
        ldr_mod *m = find_loaded_path(full);
        if (m) return m;
    }
    char l[300];
    strncpy(l, b, sizeof l - 1); l[sizeof l - 1] = 0; lower(l);
    const char *host = apiset_host(l);
    if (!host) return NULL;
    ldr_mod *m = find_loaded_name(host);
    if (m) return m;
    if (!stricmp_(host, cur->name)) return exe_mod;
    const dll_t *d = find_dll(host);                       /* built-ins are always "loaded" */
    return d ? builtin_module(d) : NULL;
}

void *WINAPI GetModuleHandleA(const char *name)
{
    if (!name) return cur->image;
    ldr_lock();
    ldr_mod *m = module_by_name(name);
    ldr_unlock();
    if (!m) set_err(ERROR_MOD_NOT_FOUND);
    return m ? m->base : NULL;
}
void *WINAPI GetModuleHandleW(const wchar *name)
{
    if (!name) return cur->image;
    char n[600]; w2u(name, n, sizeof n);
    return GetModuleHandleA(n);
}

#define GMH_PIN 1
#define GMH_UNCHANGED 2
#define GMH_FROM_ADDRESS 4
static BOOL gmh_ex(u32 flags, const char *name, const void *addr, void **out)
{
    if (!out) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    *out = NULL;
    ldr_lock();
    ldr_mod *m = (flags & GMH_FROM_ADDRESS) ? module_of_address((uptr)addr) : name ? module_by_name(name) : exe_mod;
    if (m && !m->builtin && !m->is_exe) {
        if (flags & GMH_PIN) m->load_count = 0xFFFF;
        else if (!(flags & GMH_UNCHANGED)) { m->refs++; m->load_count = (u16)m->refs; }
    }
    ldr_unlock();
    if (!m) { set_err(ERROR_MOD_NOT_FOUND); return 0; }
    *out = m->base;
    return 1;
}
BOOL WINAPI GetModuleHandleExA(u32 flags, const char *name, void **out)
{
    return gmh_ex(flags, (flags & GMH_FROM_ADDRESS) ? NULL : name, name, out);
}
BOOL WINAPI GetModuleHandleExW(u32 flags, const wchar *name, void **out)
{
    char n[600];
    if (!(flags & GMH_FROM_ADDRESS) && name) w2u(name, n, sizeof n);
    return gmh_ex(flags, (flags & GMH_FROM_ADDRESS) || !name ? NULL : n, name, out);
}

u32 WINAPI GetModuleFileNameW(void *h, wchar *buf, u32 size)
{
    ldr_lock();
    ldr_mod *m = h ? mod_by_base(h) : exe_mod;
    ldr_unlock();
    if (!m) { set_err(ERROR_MOD_NOT_FOUND); return 0; }
    const wchar *s = m->full_w;
    u32 n = (u32)wcslen(s);
    if (!size) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (n >= size) { memcpy(buf, s, (size - 1) * 2); buf[size - 1] = 0; set_err(ERROR_INSUFFICIENT_BUFFER); return size; }
    memcpy(buf, s, (n + 1) * 2);
    set_err(0);
    return n;
}
u32 WINAPI GetModuleFileNameA(void *h, char *buf, u32 size)
{
    ldr_lock();
    ldr_mod *m = h ? mod_by_base(h) : exe_mod;
    ldr_unlock();
    if (!m) { set_err(ERROR_MOD_NOT_FOUND); return 0; }
    const char *s = m->path_a;
    u32 n = (u32)strlen(s);
    if (!size) { set_err(ERROR_INSUFFICIENT_BUFFER); return 0; }
    if (n >= size) { memcpy(buf, s, size - 1); buf[size - 1] = 0; set_err(ERROR_INSUFFICIENT_BUFFER); return size; }
    memcpy(buf, s, n + 1);
    set_err(0);
    return n;
}

static BOOL WINAPI SetDllDirectoryA(const char *d)
{
    if (!d) dll_dir[0] = 0;
    else { char full[264]; absolute(d, full, sizeof full); if (*d) strcpy(dll_dir, full); else dll_dir[0] = 0; }
    return 1;
}
static BOOL WINAPI SetDllDirectoryW(const wchar *d)
{
    if (!d) return SetDllDirectoryA(NULL);
    char n[264]; w2u(d, n, sizeof n);
    return SetDllDirectoryA(n);
}
static u32 WINAPI GetDllDirectoryA(u32 n, char *buf)
{
    u32 l = (u32)strlen(dll_dir);
    if (n <= l) return l + 1;
    memcpy(buf, dll_dir, l + 1);
    return l;
}
static u32 WINAPI GetDllDirectoryW(u32 n, wchar *buf)
{
    u32 l = (u32)utf8_to_utf16(dll_dir, strlen(dll_dir), NULL, 0);
    if (n <= l) return l + 1;
    utf8_to_utf16(dll_dir, strlen(dll_dir), buf, n);
    buf[l] = 0;
    return l;
}
static void *WINAPI AddDllDirectory(const wchar *d)
{
    char n[264], full[264];
    w2u(d, n, sizeof n);
    if (!n[0] || !(n[1] == ':' || n[0] == '\\')) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    absolute(n, full, sizeof full);
    for (int i = 0; i < 8; i++) if (!user_dirs[i][0]) { strcpy(user_dirs[i], full); return (void *)(u64)(i + 1); }
    set_err(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
}
static BOOL WINAPI RemoveDllDirectory(void *cookie)
{
    u64 i = (uptr)cookie;
    if (i < 1 || i > 8 || !user_dirs[i - 1][0]) { set_err(ERROR_INVALID_PARAMETER); return 0; }
    user_dirs[i - 1][0] = 0;
    return 1;
}
static BOOL WINAPI SetDefaultDllDirectories(u32 flags) { default_search = flags & LF_SEARCH_MASK; return 1; }

/* ---- delay-load imports ------------------------------------------------------------------------ */
typedef struct { u32 Attributes, DllNameRVA, ModuleHandleRVA, ImportAddressTableRVA, ImportNameTableRVA,
                 BoundImportAddressTableRVA, UnloadInformationTableRVA, TimeDateStamp; } DELAY_DESC;

static void *delay_resolve(u8 *base, const DELAY_DESC *d, void **slot)
{
    u8 *at = d->Attributes & 1 ? base : NULL;             /* (the descriptors of old 32-bit compilers have addresses, not RVAs) */
    const char *dll = (const char *)(at + d->DllNameRVA);
    void **hmod = (void **)(at + d->ModuleHandleRVA);
    if (!*hmod) {
        void *h = LoadLibraryA(dll);
        if (!h) {
            uptr args[1] = { (uptr)dll };
            RaiseException(0xC06D007E, 0, 1, args);      /* VcppException(ERROR_SEVERITY_ERROR, ERROR_MOD_NOT_FOUND) */
            return NULL;
        }
        if (__atomic_exchange_n(hmod, h, __ATOMIC_SEQ_CST)) FreeLibrary(h);
    }
    size_t idx = (size_t)((uptr *)slot - (uptr *)(at + d->ImportAddressTableRVA));
    uptr e = ((uptr *)(at + d->ImportNameTableRVA))[idx];
    const char *name = (e & ORDINAL_FLAG) ? (const char *)(uintptr_t)(e & 0xFFFF) : (const char *)(at + (u32)e + 2);
    void *p = GetProcAddress(*hmod, name);
    if (!p) {
        uptr args[1] = { (uptr)name };
        RaiseException(0xC06D007F, 0, 1, args);          /* ERROR_PROC_NOT_FOUND */
        return NULL;
    }
    u32 old, o2;
    sys_vm_protect(KA((void *)slot), sizeof *slot, 0x04, &old);
    *slot = p;
    if (old && old != 0x04) sys_vm_protect(KA((void *)slot), sizeof *slot, old, &o2);
    return p;
}

void *WINAPI __delayLoadHelper2(const DELAY_DESC *d, void **slot)
{
    u64 b = ldr_image_of((uptr)d);
    if (!b) return NULL;
    return delay_resolve((u8 *)b, d, slot);
}
static void *WINAPI ResolveDelayLoadedAPI(void *parent, const DELAY_DESC *d, void *fdll, void *fsys, void **slot, u32 flags)
{
    (void)fdll; (void)fsys; (void)flags;
    return delay_resolve((u8 *)parent, d, slot);
}
static BOOL WINAPI QueryOptionalDelayLoadedAPI(void *caller, const char *dll, const char *proc, u32 r)
{
    (void)caller; (void)r;
    void *h = GetModuleHandleA(dll);
    return h && GetProcAddress(h, proc);
}

/* ---- ntdll: Ldr* -------------------------------------------------------------------------------- */
#define STATUS_SUCCESS 0
#define STATUS_DLL_NOT_FOUND 0xC0000135u
#define STATUS_PROCEDURE_NOT_FOUND 0xC000007Au
#define STATUS_ORDINAL_NOT_FOUND 0xC0000138u
#define STATUS_INVALID_HANDLE 0xC0000008u
static void ustr_to_utf8(const USTR *u, char *out, size_t n)
{
    size_t k = (u && u->Buffer) ? utf16_to_utf8(u->Buffer, u->Length / 2, out, n - 1) : 0;
    out[k] = 0;
}
static u32 WINAPI LdrLoadDll(const wchar *search, u32 *flags, const USTR *name, void **out)
{
    (void)search;
    char n[600];
    ustr_to_utf8(name, n, sizeof n);
    void *h = load_library(n, flags ? (*flags & 2 ? LF_DONT_RESOLVE : 0) : 0);
    if (out) *out = h;
    return h ? STATUS_SUCCESS : STATUS_DLL_NOT_FOUND;
}
static u32 WINAPI LdrUnloadDll(void *h) { return FreeLibrary(h) ? 0 : STATUS_DLL_NOT_FOUND; }
static u32 WINAPI LdrGetDllHandle(const wchar *path, void *unused, const USTR *name, void **out)
{
    (void)path; (void)unused;
    char n[600];
    ustr_to_utf8(name, n, sizeof n);
    void *h = GetModuleHandleA(n);
    if (out) *out = h;
    return h ? 0 : STATUS_DLL_NOT_FOUND;
}
static u32 WINAPI LdrGetDllHandleEx(u32 flags, const wchar *path, void *unused, const USTR *name, void **out)
{
    (void)flags;
    return LdrGetDllHandle(path, unused, name, out);
}
static u32 WINAPI LdrGetProcedureAddress(void *h, const ASTR *name, u32 ord, void **out)
{
    char n[300];
    if (name) { size_t l = name->Length < 299 ? name->Length : 299; memcpy(n, name->Buffer, l); n[l] = 0; }
    void *p = GetProcAddress(h, name ? n : (const char *)(uintptr_t)ord);
    if (out) *out = p;
    return p ? 0 : name ? STATUS_PROCEDURE_NOT_FOUND : STATUS_ORDINAL_NOT_FOUND;
}
static u32 WINAPI LdrAddRefDll(u32 flags, void *h)
{
    ldr_lock();
    ldr_mod *m = mod_by_base(h);
    if (m && !m->builtin && !m->is_exe) { if (flags & 1) m->load_count = 0xFFFF; else m->refs++; }
    ldr_unlock();
    return m ? 0 : STATUS_DLL_NOT_FOUND;
}
static u32 WINAPI LdrFindEntryForAddress(void *a, void **entry)
{
    ldr_lock();
    ldr_mod *m = module_of_address((uptr)a);
    ldr_unlock();
    if (entry) *entry = m;
    return m ? 0 : 0xC0000135u;
}
static u32 WINAPI LdrDisableThreadCalloutsForDll(void *h) { return DisableThreadLibraryCalls(h) ? 0 : STATUS_DLL_NOT_FOUND; }
static u32 WINAPI LdrLockLoaderLock(u32 flags, u32 *state, uptr *cookie)
{
    (void)flags;
    ldr_lock();
    if (state) *state = 1;
    if (cookie) *cookie = 1;
    return 0;
}
static u32 WINAPI LdrUnlockLoaderLock(u32 flags, uptr cookie) { (void)flags; (void)cookie; ldr_unlock(); return 0; }

void *WINAPI RtlImageNtHeader(void *base)
{
    u8 *b = base;
    if (!b || *(u16 *)b != 0x5A4D) return NULL;
    u8 *nt = nt_of(b);
    return *(u32 *)nt == 0x4550 ? nt : NULL;
}
void *WINAPI RtlImageDirectoryEntryToData(void *base, u8 mapped, u16 dir, u32 *size)
{
    (void)mapped;
    u8 *b = (u8 *)((uptr)base & ~3ull);
    if (!RtlImageNtHeader(b)) return NULL;
    ddir *d = dir_of(b, dir);
    if (!d) return NULL;
    if (size) *size = d->size;
    return b + d->va;
}
void *WINAPI RtlPcToFileHeader(void *pc, void **base)
{
    u64 b = ldr_image_of((uptr)pc);
    if (!b && ldr) { ldr_mod *m = mod_by_addr((uptr)pc); if (m) b = (uptr)m->base; }
    *base = (void *)b;
    return *base;
}

/* ---- export tables (searched before kernel32.c's / ntdll.c's own) ----------------------------- */
#define E(f) { #f, (void *)f }
const export_t ldr_kernel32_exports[] = {
    E(AddDllDirectory), E(DisableThreadLibraryCalls), E(FreeLibrary), E(FreeLibraryAndExitThread),
    E(GetDllDirectoryA), E(GetDllDirectoryW), E(GetModuleFileNameA), E(GetModuleFileNameW),
    E(GetModuleHandleA), E(GetModuleHandleExA), E(GetModuleHandleExW), E(GetModuleHandleW), E(GetProcAddress),
    E(LoadLibraryA), E(LoadLibraryExA), E(LoadLibraryExW), E(LoadLibraryW), E(LoadPackagedLibrary),
    E(QueryOptionalDelayLoadedAPI), E(RemoveDllDirectory), E(ResolveDelayLoadedAPI), E(SetDefaultDllDirectories),
    E(SetDllDirectoryA), E(SetDllDirectoryW), E(__delayLoadHelper2), E(RtlPcToFileHeader),
    { NULL, NULL }
};
const export_t ldr_ntdll_exports[] = {
    E(LdrAddRefDll), E(LdrDisableThreadCalloutsForDll), E(LdrFindEntryForAddress), E(LdrGetDllHandle),
    E(LdrGetDllHandleEx), E(LdrGetProcedureAddress), E(LdrLoadDll), E(LdrLockLoaderLock), E(LdrUnloadDll),
    E(LdrUnlockLoaderLock), E(RtlImageDirectoryEntryToData), E(RtlImageNtHeader), E(RtlPcToFileHeader),
    E(ResolveDelayLoadedAPI),
    { NULL, NULL }
};
