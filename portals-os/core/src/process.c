/*
 * process.c - load and run one Windows program (PE32+, x86-64).
 *
 * What happens when you type "hello":
 *   1. read \PORTALS\APPS\hello.exe (refused if over 2 MB);
 *   2. check the DOS and NT headers (x64 console executable);
 *   3. allocate memory for the image, copy headers and sections;
 *   4. apply base relocations if the image could not sit at its preferred address;
 *   5. fill the import table from our built-in kernel32/msvcrt/ntdll tables
 *      (anything missing gets a stub that reports its name if it is called);
 *   6. set up TLS, a stack, and minimal Windows thread/process blocks
 *      (TEB/PEB, reachable through the GS register like on Windows);
 *   7. call TLS callbacks and the entry point on the program's own stack;
 *   8. come back here through longjmp when the program calls ExitProcess,
 *      exit, returns, or crashes with a CPU exception, and free everything.
 *
 * One program runs at a time, in the same address space and privilege level
 * as the kernel (user mode comes in milestone 3). Its memory does get page
 * rights: code read-only and executable, data and stack no-execute, a guard
 * page under the stack, so many bugs end in a clean CPU exception.
 */
#include "core.h"

process *cur;

/* ---- tracked heap ------------------------------------------------------
 * Every heap block of the program is kept in a list so that everything is
 * freed when the program ends, even if it leaks. Blocks are 16-byte aligned. */

void *proc_alloc(size_t size)
{
    if (!cur || size > (1ull << 32)) return NULL;
    void *raw = kmalloc(size + sizeof(mem_block));
    if (!raw) return NULL;
    mem_block *b = raw;
    b->raw = raw;
    b->size = size;
    b->next = cur->heap.next;
    b->prev = &cur->heap;
    cur->heap.next->prev = b;
    cur->heap.next = b;
    return b + 1;
}

static mem_block *block_of(void *p) { return (mem_block *)p - 1; }

int proc_owns(void *p)
{
    if (!cur || !p) return 0;
    for (mem_block *b = cur->heap.next; b != &cur->heap; b = b->next)
        if (b + 1 == p) return 1;
    return 0;
}

void proc_free(void *p)
{
    if (!p || !cur) return;
    mem_block *b = block_of(p);
    b->prev->next = b->next;
    b->next->prev = b->prev;
    kfree(b->raw);
}

size_t proc_size(void *p) { return p ? block_of(p)->size : 0; }

void *proc_realloc(void *p, size_t size)
{
    if (!p) return proc_alloc(size);
    if (!size) { proc_free(p); return NULL; }
    size_t old = block_of(p)->size;
    void *n = proc_alloc(size);
    if (!n) return NULL;
    memcpy(n, p, old < size ? old : size);
    proc_free(p);
    return n;
}

/* ---- stdout / stderr --------------------------------------------------- */
void proc_flush_stdout(void)
{
    if (cur && cur->outlen) { con_write(cur->outbuf, cur->outlen); cur->outlen = 0; }
}

/* fd 1 = stdout (line buffered), fd 2 = stderr (unbuffered) */
void proc_write(int fd, const char *s, size_t n)
{
    if (!cur || fd != 1) { proc_flush_stdout(); con_write(s, n); return; }
    for (size_t i = 0; i < n; i++) {
        cur->outbuf[cur->outlen++] = s[i];
        if (s[i] == '\n' || cur->outlen == (int)sizeof cur->outbuf) proc_flush_stdout();
    }
}

/* ---- leaving the program ---------------------------------------------- */
void proc_exit(int code)
{
    if (!cur->exiting) {
        cur->exiting = 1;
        while (cur->n_onexit > 0) cur->onexit[--cur->n_onexit]();   /* atexit, newest first */
    }
    proc_flush_stdout();
    cur->exit_code = code;
    core_longjmp(&cur->exit_jmp, 1);
}

/* Called through a stub when the program uses an API we do not have. */
static void WINAPI missing_api_called(const char *dll, const char *name)
{
    proc_flush_stdout();
    if ((uintptr_t)name < 0x10000)
        kprintf("\n[portals] %s called %s ordinal %u, which Portals does not implement yet\n",
                cur->name, dll, (unsigned)(uintptr_t)name);
    else
        kprintf("\n[portals] %s called %s!%s, which Portals does not implement yet\n", cur->name, dll, name);
    cur->exiting = 1;               /* do not run atexit handlers: state is unknown */
    proc_exit((int)0xC0000139);     /* STATUS_ENTRYPOINT_NOT_FOUND */
}

/* ---- CPU exceptions ----------------------------------------------------
 * cpu.c calls exc_program_fault() from the interrupt handler, then makes the
 * CPU continue in exc_recover (arch.S), which calls exc_recover_c() here on a
 * clean stack. */
static u64 exc_vector, exc_rip, exc_cr2;

void exc_program_fault(intr_frame *f)
{
    exc_vector = f->vector;
    exc_rip = f->rip;
    __asm__ volatile("mov %%cr2, %0" : "=r"(exc_cr2));
    cur->running = 0;
}

const char *cpu_exception_name(int v);

void exc_recover_c(void)
{
    proc_flush_stdout();
    kprintf("\n[portals] %s crashed: CPU exception %d (%s) at RIP=0x%llx",
            cur->name, (int)exc_vector, cpu_exception_name((int)exc_vector), exc_rip);
    if (exc_rip >= (u64)cur->image && exc_rip < (u64)cur->image + cur->image_pages * 4096)
        kprintf(" (image+0x%llx)", exc_rip - (u64)cur->image);
    if (exc_vector == 14) kprintf(", address 0x%llx", exc_cr2);
    kprintf("\n");
    cur->exiting = 1;
    cur->exit_code = (exc_vector == 0) ? (int)0xC0000094 :      /* integer divide by zero */
                     (exc_vector == 6) ? (int)0xC000001D :      /* illegal instruction */
                     (exc_vector == 3) ? (int)0x80000003 :      /* breakpoint */
                     (exc_vector == 8 || (exc_vector == 14 && exc_cr2 >= (u64)cur->stack &&
                      exc_cr2 < (u64)cur->stack + 4096)) ? (int)0xC00000FD :   /* stack overflow */
                                           (int)0xC0000005;       /* access violation */
    core_longjmp(&cur->exit_jmp, 2);
}

/* ---- GS base: Windows x64 finds the TEB through GS ---------------------- */
#define MSR_GS_BASE 0xC0000101

/* ---- PE structures (only the fields we read) --------------------------- */
#pragma pack(push, 1)
typedef struct { u16 e_magic; u8 pad[58]; u32 e_lfanew; } dos_header;
typedef struct { u16 Machine, NumberOfSections; u32 TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
                 u16 SizeOfOptionalHeader, Characteristics; } file_header;
typedef struct { u32 VirtualAddress, Size; } data_dir;
typedef struct {
    u16 Magic; u8 MajorLinker, MinorLinker; u32 SizeOfCode, SizeOfInitData, SizeOfUninitData;
    u32 AddressOfEntryPoint, BaseOfCode; u64 ImageBase; u32 SectionAlignment, FileAlignment;
    u16 MajorOS, MinorOS, MajorImage, MinorImage, MajorSubsys, MinorSubsys;
    u32 Win32Version, SizeOfImage, SizeOfHeaders, CheckSum; u16 Subsystem, DllCharacteristics;
    u64 SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    u32 LoaderFlags, NumberOfRvaAndSizes; data_dir dir[16];
} opt_header64;
typedef struct { u32 Signature; file_header fh; opt_header64 oh; } nt_headers;
typedef struct { char Name[8]; u32 VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData;
                 u32 PtrReloc, PtrLines; u16 NReloc, NLines; u32 Characteristics; } section_header;
typedef struct { u32 OriginalFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk; } import_desc;
typedef struct { u64 StartData, EndData, AddressOfIndex, AddressOfCallBacks; u32 SizeOfZeroFill, Characteristics; } tls_dir;
#pragma pack(pop)

#define DIR_IMPORT 1
#define DIR_RELOC  5
#define DIR_TLS    9

/* Free everything the program owned. */
static void release(u64 addr, size_t pages)
{
    if (!addr) return;
    vm_protect(addr, pages * PAGE_SIZE, VM_DEFAULT);       /* back to normal kernel rights */
    page_free(addr, pages);
}

static void proc_cleanup(process *p)
{
    while (p->heap.next != &p->heap) proc_free(p->heap.next + 1);
    for (vregion *v = p->vregions; v; ) { vregion *n = v->next; release(v->base, v->pages); kfree(v); v = n; }
    release((u64)p->image, p->image_pages);
    release((u64)p->stack, p->stack_pages);
    release((u64)p->stubs, p->stub_pages);
    release((u64)p->teb, 3);
}

/* Give each section of the loaded image the rights its flags ask for. */
static void protect_image(process *p)
{
    nt_headers *nt = (nt_headers *)(p->image + ((dos_header *)p->image)->e_lfanew);
    section_header *sec = (section_header *)((u8 *)&nt->oh + nt->fh.SizeOfOptionalHeader);
    vm_protect((u64)p->image, p->image_pages * PAGE_SIZE, VM_PRESENT);        /* headers etc.: read-only */
    for (int i = 0; i < nt->fh.NumberOfSections; i++) {
        u32 ch = sec[i].Characteristics, size = sec[i].VirtualSize ? sec[i].VirtualSize : sec[i].SizeOfRawData;
        int fl = VM_PRESENT | ((ch & 0x80000000) ? VM_WRITE : 0) | ((ch & 0x20000000) ? VM_EXEC : 0);
        vm_protect((u64)p->image + sec[i].VirtualAddress, size, fl);
    }
}

/* Split a command line into argv the way the Microsoft C runtime does
 * (spaces separate, double quotes group, \" is a literal quote). */
static void split_args(process *p)
{
    const char *s = p->cmdline;
    char *o = p->argbuf;
    p->argc = 0;
    while (*s && p->argc < 31) {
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
    /* wide copies for __wgetmainargs / CommandLineToArgvW users */
    wchar *w = p->wargbuf;
    for (int i = 0; i < p->argc; i++) {
        size_t n = utf8_to_utf16(p->argv[i], strlen(p->argv[i]), w, 128);
        p->wargv[i] = w;
        w[n] = 0;
        w += n + 1;
    }
    p->wargv[p->argc] = NULL;
    size_t n = utf8_to_utf16(p->cmdline, strlen(p->cmdline), p->cmdlineW, 511);
    p->cmdlineW[n] = 0;
}

/* Fill an import address table entry that we cannot resolve with a stub:
 *   mov rcx, dll ; mov rdx, name ; mov rax, missing_api_called ; jmp rax */
static void *make_stub(process *p, const char *dll, const char *name)
{
    size_t max = p->stub_pages * 4096 / 32;
    static size_t used;
    if (!p->stubs) {
        p->stub_pages = 4;
        p->stubs = (u8 *)page_alloc(p->stub_pages);
        if (!p->stubs) { p->stub_pages = 0; return NULL; }
        used = 0;
        max = p->stub_pages * 4096 / 32;
    }
    if (used >= max) return NULL;
    u8 *c = p->stubs + used++ * 32;
    c[0] = 0x48; c[1] = 0xB9; *(u64 *)(c + 2) = (u64)dll;
    c[10] = 0x48; c[11] = 0xBA; *(u64 *)(c + 12) = (u64)name;
    c[20] = 0x48; c[21] = 0xB8; *(u64 *)(c + 22) = (u64)missing_api_called;
    c[30] = 0xFF; c[31] = 0xE0;
    return c;
}

/* Load the PE image from file data. Returns 0 on success, prints the reason otherwise. */
static int pe_load(process *p, u8 *file, size_t fsize)
{
    dos_header *dos = (dos_header *)file;
    if (fsize < sizeof(dos_header) || dos->e_magic != 0x5A4D) { kprintf("[portals] %s: not an executable (no MZ header)\n", p->name); return -1; }
    if (dos->e_lfanew > fsize - sizeof(nt_headers)) { kprintf("[portals] %s: bad PE header offset\n", p->name); return -1; }
    nt_headers *nt = (nt_headers *)(file + dos->e_lfanew);
    if (nt->Signature != 0x00004550) { kprintf("[portals] %s: no PE signature\n", p->name); return -1; }
    if (nt->fh.Machine != 0x8664 || nt->oh.Magic != 0x20B) {
        kprintf("[portals] %s: not a 64-bit x86-64 program (machine 0x%x); only PE32+ x64 is supported\n", p->name, nt->fh.Machine);
        return -1;
    }
    if (nt->fh.Characteristics & 0x2000) { kprintf("[portals] %s: is a DLL, not a program\n", p->name); return -1; }
    if (nt->oh.Subsystem != 3) {
        kprintf("[portals] %s: subsystem %u is not a console program (GUI programs come in a later milestone)\n", p->name, nt->oh.Subsystem);
        return -1;
    }
    opt_header64 *oh = &nt->oh;
    size_t img_size = oh->SizeOfImage;
    if (img_size == 0 || img_size > 64u * 1024 * 1024 || oh->SizeOfHeaders > fsize) { kprintf("[portals] %s: bad image size\n", p->name); return -1; }

    /* One address space for now: the image goes wherever there is free
     * memory and is relocated (programs get their own address space, and
     * their preferred address, in milestone 3). */
    p->image_pages = (img_size + 4095) / 4096;
    u64 base = page_alloc(p->image_pages);
    if (!base) { kprintf("[portals] %s: out of memory for the image\n", p->name); return -1; }
    p->image = (u8 *)base;
    memcpy(p->image, file, oh->SizeOfHeaders);

    section_header *sec = (section_header *)((u8 *)&nt->oh + nt->fh.SizeOfOptionalHeader);
    for (int i = 0; i < nt->fh.NumberOfSections; i++) {
        u32 raw = sec[i].SizeOfRawData, vsz = sec[i].VirtualSize;
        if (vsz && raw > vsz) raw = vsz;
        if (sec[i].VirtualAddress + (u64)(vsz > raw ? vsz : raw) > p->image_pages * 4096 ||
            (raw && (u64)sec[i].PointerToRawData + raw > fsize)) {
            kprintf("[portals] %s: section %d is outside the file or image\n", p->name, i);
            return -1;
        }
        if (raw) memcpy(p->image + sec[i].VirtualAddress, file + sec[i].PointerToRawData, raw);
    }

    /* Base relocations (DIR64; HIGHLOW too for completeness). */
    nt = (nt_headers *)(p->image + dos->e_lfanew);
    oh = &nt->oh;
    long long delta = (long long)(base - oh->ImageBase);
    if (delta) {
        data_dir *rd = &oh->dir[DIR_RELOC];
        if (oh->NumberOfRvaAndSizes <= DIR_RELOC || !rd->Size || (nt->fh.Characteristics & 1)) {
            kprintf("[portals] %s: cannot load at its preferred address and has no relocations\n", p->name);
            return -1;
        }
        u8 *r = p->image + rd->VirtualAddress, *end = r + rd->Size;
        while (r + 8 <= end) {
            u32 page = *(u32 *)r, bsize = *(u32 *)(r + 4);
            if (bsize < 8) break;
            u16 *e = (u16 *)(r + 8);
            for (u32 i = 0; i < (bsize - 8) / 2; i++) {
                int type = e[i] >> 12;
                u32 off = page + (e[i] & 0xFFF);
                if (off + 8 > p->image_pages * 4096) continue;
                if (type == 10) *(u64 *)(p->image + off) += delta;          /* IMAGE_REL_BASED_DIR64 */
                else if (type == 3) *(u32 *)(p->image + off) += (u32)delta; /* HIGHLOW */
            }
            r += bsize;
        }
        oh->ImageBase = base;
    }

    /* Imports */
    int missing = 0;
    const char *first_missing_dll = NULL, *first_missing = NULL;
    data_dir *id = &oh->dir[DIR_IMPORT];
    if (oh->NumberOfRvaAndSizes > DIR_IMPORT && id->Size) {
        for (import_desc *d = (import_desc *)(p->image + id->VirtualAddress); d->Name; d++) {
            const char *dllname = (const char *)(p->image + d->Name);
            const dll_t *dll = find_dll(dllname);
            u64 *lookup = (u64 *)(p->image + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
            u64 *iat = (u64 *)(p->image + d->FirstThunk);
            for (; *lookup; lookup++, iat++) {
                const char *fname;
                void *addr = NULL;
                if (*lookup >> 63) fname = (const char *)(uintptr_t)(*lookup & 0xFFFF);   /* by ordinal */
                else {
                    fname = (const char *)(p->image + (u32)*lookup + 2);                 /* skip the hint */
                    if (dll) addr = find_export(dll, fname);
                }
                if (!addr) {
                    if (!missing) { first_missing_dll = dllname; first_missing = fname; }
                    missing++;
                    addr = make_stub(p, dllname, fname);
                    if (!addr) { kprintf("[portals] %s: too many missing imports\n", p->name); return -1; }
                }
                *iat = (u64)addr;
            }
        }
    }
    if (missing) {
        if ((uintptr_t)first_missing < 0x10000)
            kprintf("[portals] note: %d imported function(s) not implemented yet (first: %s ordinal %u); the program stops if it calls one\n",
                    missing, first_missing_dll, (unsigned)(uintptr_t)first_missing);
        else
            kprintf("[portals] note: %d imported function(s) not implemented yet (first: %s!%s); the program stops if it calls one\n",
                    missing, first_missing_dll, first_missing);
    }
    return 0;
}

/* Runs on the program's stack: TLS callbacks, then the entry point. */
static u64 WINAPI program_start(process *p)
{
    nt_headers *nt = (nt_headers *)(p->image + ((dos_header *)p->image)->e_lfanew);
    data_dir *td = &nt->oh.dir[DIR_TLS];
    if (nt->oh.NumberOfRvaAndSizes > DIR_TLS && td->Size) {
        tls_dir *t = (tls_dir *)(p->image + td->VirtualAddress);
        if (t->AddressOfCallBacks) {
            typedef void (WINAPI *tls_cb)(void *, u32, void *);
            for (u64 *cb = (u64 *)t->AddressOfCallBacks; *cb; cb++)
                ((tls_cb)*cb)(p->image, 1 /* DLL_PROCESS_ATTACH */, NULL);
        }
    }
    typedef int (WINAPI *entry_fn)(void *);
    int r = ((entry_fn)(p->image + nt->oh.AddressOfEntryPoint))(p->peb);
    proc_exit(r);       /* returning from the entry point = ExitProcess(r) */
    return 0;
}

/* Set up TEB, PEB and the TLS block. Offsets are the real Windows x64 ones. */
static int setup_thread(process *p)
{
    p->teb = (u8 *)page_alloc(3);
    if (!p->teb) return -1;
    p->peb = p->teb + 0x2000;
    u64 *tls_array = (u64 *)(p->teb + 0x2800);
    u8 *stack_top = p->stack + p->stack_pages * 4096;

    *(u64 *)(p->teb + 0x00) = ~0ull;                     /* NT_TIB.ExceptionList (none) */
    *(u64 *)(p->teb + 0x08) = (u64)stack_top;            /* StackBase  */
    *(u64 *)(p->teb + 0x10) = (u64)p->stack + 4096;      /* StackLimit (above the guard page) */
    *(u64 *)(p->teb + 0x30) = (u64)p->teb;               /* Self       */
    *(u64 *)(p->teb + 0x40) = 4;                         /* ClientId.UniqueProcess */
    *(u64 *)(p->teb + 0x48) = 8;                         /* ClientId.UniqueThread  */
    *(u64 *)(p->teb + 0x58) = (u64)tls_array;            /* ThreadLocalStoragePointer */
    *(u64 *)(p->teb + 0x60) = (u64)p->peb;               /* ProcessEnvironmentBlock */
    *(u64 *)(p->peb + 0x10) = (u64)p->image;             /* ImageBaseAddress */
    *(u64 *)(p->peb + 0x30) = 0x48454150;                /* ProcessHeap (our handle "HEAP") */

    /* Static TLS: copy the template data and register it as slot 0. */
    nt_headers *nt = (nt_headers *)(p->image + ((dos_header *)p->image)->e_lfanew);
    data_dir *td = &nt->oh.dir[DIR_TLS];
    if (nt->oh.NumberOfRvaAndSizes > DIR_TLS && td->Size) {
        tls_dir *t = (tls_dir *)(p->image + td->VirtualAddress);
        size_t dsize = t->EndData - t->StartData;
        if (dsize > 1u << 20) return -1;
        u8 *blk = proc_alloc(dsize + t->SizeOfZeroFill + 16);
        if (!blk) return -1;
        memcpy(blk, (void *)t->StartData, dsize);
        memset(blk + dsize, 0, t->SizeOfZeroFill + 16);
        tls_array[0] = (u64)blk;
        if (t->AddressOfIndex) *(u32 *)t->AddressOfIndex = 0;
    }
    return 0;
}

/* Run "name [args]" from \PORTALS\APPS. Returns the exit code, or -1 if it could not start. */
int run_program(const char *cmdline)
{
    process *p;
    char name[64];
    int n = 0;
    while (*cmdline == ' ') cmdline++;
    while (cmdline[n] && cmdline[n] != ' ' && n < 50) { name[n] = cmdline[n]; n++; }
    name[n] = 0;
    if (n == 0) return -1;
    if (n < 4 || stricmp_(name + n - 4, ".exe") != 0) strcat(name, ".exe");

    p = kmalloc(sizeof(process));
    if (!p) return -1;
    memset(p, 0, sizeof *p);
    strcpy(p->name, name);
    fmt_snprintf(p->path, sizeof p->path, "\\PORTALS\\APPS\\%s", name);
    fmt_snprintf(p->cmdline, sizeof p->cmdline, "%s%s", name, cmdline + n);
    p->heap.next = p->heap.prev = &p->heap;
    split_args(p);

    const rd_file *f = fs_find(p->path);
    if (!f || !f->data) {
        if (f && f->size > MAX_APP_SIZE) kprintf("[portals] %s is larger than 2 MB; Portals only runs programs under 2 MB for now\n", name);
        else kprintf("[portals] %s: not found in \\PORTALS\\APPS\n", name);
        kfree(p);
        return -1;
    }

    cur = p;
    k32_reset();
    crt_reset();
    int ok = pe_load(p, f->data, f->size) == 0;
    if (ok) {
        /* the stack: what the program asks for, between 256 KB and 8 MB */
        nt_headers *nt = (nt_headers *)(p->image + ((dos_header *)p->image)->e_lfanew);
        u64 want = nt->oh.SizeOfStackReserve;
        if (want < 256 * 1024) want = 256 * 1024;
        if (want > 8 * 1024 * 1024) want = 8 * 1024 * 1024;
        p->stack_pages = (want + 4095) / 4096 + 1;       /* + the guard page */
        p->stack = (u8 *)page_alloc(p->stack_pages);
        if (!p->stack) ok = 0;
        if (ok && setup_thread(p) != 0) ok = 0;
        if (ok) {
            protect_image(p);
            vm_protect((u64)p->stack, PAGE_SIZE, 0);                                  /* guard page */
            vm_protect((u64)p->stack + PAGE_SIZE, (p->stack_pages - 1) * PAGE_SIZE, VM_PRESENT | VM_WRITE);
            vm_protect((u64)p->stubs, p->stub_pages * PAGE_SIZE, VM_PRESENT | VM_EXEC);
        }
        if (!ok) kprintf("[portals] %s: out of memory\n", name);
    }

    int code = -1;
    if (ok) {
        u64 old_gs = rdmsr(MSR_GS_BASE);
        wrmsr(MSR_GS_BASE, (u64)p->teb);
        if (core_setjmp(&p->exit_jmp) == 0) {
            p->running = 1;
            call_on_stack((void *)program_start, p, p->stack + p->stack_pages * 4096 - 64);
        }
        /* every way out of the program arrives here */
        p->running = 0;
        wrmsr(MSR_GS_BASE, old_gs);
        proc_flush_stdout();
        code = p->exit_code;
        kprintf("[portals] %s exited with code %d (0x%X)\n", name, code, (unsigned)code);
    }
    proc_cleanup(p);
    cur = NULL;
    kfree(p);
    return code;
}
