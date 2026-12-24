/*
 * process.c - processes: creating them from an .exe, their handle tables,
 * and ending them.
 *
 * What happens when you type "hello":
 *   1. read \PORTALS\APPS\hello.exe from the RAM disk (refused if over 2 MB);
 *   2. make a new address space (its own page tables; the kernel half shared);
 *   3. map the program at its preferred ImageBase (relocate it if that is
 *      taken or below user space), and map portals.dll - the user-mode half
 *      of kernel32/msvcrt/ntdll, embedded in the kernel - at 0x7FF000000000;
 *   4. write the PEB with the process parameters (command line, image path,
 *      environment) and, for the first thread, a TEB and a stack (with guard
 *      pages) - real Windows x64 layouts, found through GS like on Windows;
 *   5. start the thread in ring 3 at portals.dll's loader (ldr_start), which
 *      resolves the program's imports, sets up TLS, runs TLS callbacks and
 *      calls the entry point.
 * A process ends when its last thread ends (ExitProcess ends all of them).
 */
#include "core.h"

process_t *all_procs;
static spinlock_t proc_lock = SPINLOCK_INIT;
static u32 next_pid = 100;
void mutexes_abandon(thread_t *t);
void thread_discard(thread_t *t);
int uvm_write(process_t *p, u64 va, const void *src, u64 n);

#define ULIB_BASE 0x7FF000000000ull

/* ---- handles ------------------------------------------------------------------ */
#define HANDLE_BASE 0x400
u64 handle_add_access(process_t *p, kobj *o, u32 access)
{
    u64 f = spin_lock_irqsave(&p->lock);
    u64 h = 0;
    for (int i = 0; i < MAX_HANDLES; i++)
        if (!p->handles[i]) { p->handles[i] = o; p->hacc[i] = access; kobj_ref(o); h = HANDLE_BASE + 4 * (u64)i; break; }
    spin_unlock_irqrestore(&p->lock, f);
    return h;
}
u64 handle_add(process_t *p, kobj *o) { return handle_add_access(p, o, 0x1FFFFFFF); }
u32 handle_access(process_t *p, u64 h)
{
    if (h >= HANDLE_BASE && h < HANDLE_BASE + 4 * MAX_HANDLES && !(h & 3)) return p->hacc[(h - HANDLE_BASE) / 4];
    return 0x1FFFFFFF;
}

/* Returns the object with a reference added (kobj_unref when done), or NULL. */
kobj *handle_get(process_t *p, u64 h, int type)
{
    kobj *o = NULL;
    if (h == ~0ull) o = &p->h;                                   /* GetCurrentProcess() */
    else if (h == ~1ull) o = &current_thread()->h;               /* GetCurrentThread() */
    else if (h >= HANDLE_BASE && h < HANDLE_BASE + 4 * MAX_HANDLES && !(h & 3)) {
        u64 f = spin_lock_irqsave(&p->lock);
        o = p->handles[(h - HANDLE_BASE) / 4];
        if (o) kobj_ref(o);
        spin_unlock_irqrestore(&p->lock, f);
        if (o && type && o->type != type) { kobj_unref(o); o = NULL; }
        return o;
    }
    if (o && type && o->type != type) return NULL;
    if (o) kobj_ref(o);
    return o;
}

int handle_close(process_t *p, u64 h)
{
    if (h < HANDLE_BASE || h >= HANDLE_BASE + 4 * MAX_HANDLES || (h & 3)) return -1;
    u64 f = spin_lock_irqsave(&p->lock);
    kobj *o = p->handles[(h - HANDLE_BASE) / 4];
    p->handles[(h - HANDLE_BASE) / 4] = NULL;
    spin_unlock_irqrestore(&p->lock, f);
    if (!o) return -1;
    kobj_unref(o);
    return 0;
}

void handles_close_all(process_t *p)
{
    for (int i = 0; i < MAX_HANDLES; i++) {
        u64 f = spin_lock_irqsave(&p->lock);
        kobj *o = p->handles[i];
        p->handles[i] = NULL;
        spin_unlock_irqrestore(&p->lock, f);
        if (o) kobj_unref(o);
    }
}

void se_process_free(process_t *p) __attribute__((weak));
void process_free(process_t *p) { if (se_process_free) se_process_free(p); kfree(p); }

/* The ids of the running processes (se.c: ending a session). */
u32 process_pids(u32 *out, u32 max)
{
    u32 n = 0;
    u64 f = spin_lock_irqsave(&proc_lock);
    for (process_t *p = all_procs; p && n < max; p = p->next) out[n++] = p->pid;
    spin_unlock_irqrestore(&proc_lock, f);
    return n;
}

process_t *process_by_pid(u32 pid)
{
    u64 f = spin_lock_irqsave(&proc_lock);
    process_t *r = NULL;
    for (process_t *p = all_procs; p; p = p->next) if (p->pid == pid) { r = p; kobj_ref(&p->h); break; }
    spin_unlock_irqrestore(&proc_lock, f);
    return r;
}

/* ---- PE images ----------------------------------------------------------------- */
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
#pragma pack(pop)
#define DIR_RELOC 5

typedef struct { u64 base, size, entry, stack_reserve; } image_info;

/* Map a PE32+ image into p. Messages name the program; returns 0 or -1. */
static int load_image(process_t *p, const u8 *file, size_t fsize, const char *name, int is_exe, image_info *ii)
{
    const dos_header *dos = (const dos_header *)file;
    if (fsize < sizeof(dos_header) || dos->e_magic != 0x5A4D) { kprintf("[portals] %s: not an executable (no MZ header)\n", name); return -1; }
    if (dos->e_lfanew > fsize - sizeof(nt_headers)) { kprintf("[portals] %s: bad PE header offset\n", name); return -1; }
    const nt_headers *nt = (const nt_headers *)(file + dos->e_lfanew);
    if (nt->Signature != 0x00004550) { kprintf("[portals] %s: no PE signature\n", name); return -1; }
    if (nt->fh.Machine != 0x8664 || nt->oh.Magic != 0x20B) {
        kprintf("[portals] %s: not a 64-bit x86-64 program (machine 0x%x); only PE32+ x64 is supported\n", name, nt->fh.Machine);
        return -1;
    }
    if (is_exe && (nt->fh.Characteristics & 0x2000)) { kprintf("[portals] %s: is a DLL, not a program\n", name); return -1; }
    if (is_exe && nt->oh.Subsystem != 3 && nt->oh.Subsystem != 2) {     /* console or GUI (win32/gui) */
        kprintf("[portals] %s: subsystem %u is not a console program (GUI programs come in a later milestone)\n", name, nt->oh.Subsystem);
        return -1;
    }
    const opt_header64 *oh0 = &nt->oh;
    size_t img_size = oh0->SizeOfImage;
    if (img_size == 0 || img_size > 64u * 1024 * 1024 || oh0->SizeOfHeaders > fsize || oh0->SizeOfHeaders > img_size) {
        kprintf("[portals] %s: bad image size\n", name);
        return -1;
    }
    u8 *img = kmalloc(img_size);
    if (!img) { kprintf("[portals] %s: out of memory for the image\n", name); return -1; }
    memset(img, 0, img_size);
    memcpy(img, file, oh0->SizeOfHeaders);
    const section_header *sec = (const section_header *)((const u8 *)&nt->oh + nt->fh.SizeOfOptionalHeader);
    for (int i = 0; i < nt->fh.NumberOfSections; i++) {
        u32 raw = sec[i].SizeOfRawData, vsz = sec[i].VirtualSize;
        if (vsz && raw > vsz) raw = vsz;
        if (sec[i].VirtualAddress + (u64)(vsz > raw ? vsz : raw) > img_size ||
            (raw && (u64)sec[i].PointerToRawData + raw > fsize)) {
            kprintf("[portals] %s: section %d is outside the file or image\n", name, i);
            kfree(img);
            return -1;
        }
        if (raw) memcpy(img + sec[i].VirtualAddress, file + sec[i].PointerToRawData, raw);
    }
    nt_headers *nti = (nt_headers *)(img + dos->e_lfanew);
    opt_header64 *oh = &nti->oh;

    /* at the preferred address if possible, else anywhere (needs relocations) */
    u64 pref = oh->ImageBase, base = 0;
    if (pref >= user_min && pref + img_size <= USER_TOP && !(pref & 0xFFFF))
        base = uvm_alloc(p, pref, img_size, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_IMAGE);
    if (!base) {
        data_dir *rd = &oh->dir[DIR_RELOC];
        if (oh->NumberOfRvaAndSizes <= DIR_RELOC || !rd->Size || (nti->fh.Characteristics & 1)) {
            kprintf("[portals] %s: cannot load at its preferred address 0x%llx and has no relocations\n", name, pref);
            kfree(img);
            return -1;
        }
        base = uvm_alloc(p, 0, img_size, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_IMAGE);
        if (!base) { kprintf("[portals] %s: out of memory\n", name); kfree(img); return -1; }
        long long delta = (long long)(base - pref);
        u8 *r = img + rd->VirtualAddress, *end = r + rd->Size;
        if (rd->VirtualAddress + (u64)rd->Size > img_size) end = r;
        while (r + 8 <= end) {
            u32 page = *(u32 *)r, bsize = *(u32 *)(r + 4);
            if (bsize < 8) break;
            u16 *e = (u16 *)(r + 8);
            for (u32 i = 0; i < (bsize - 8) / 2; i++) {
                int type = e[i] >> 12;
                u32 off = page + (e[i] & 0xFFF);
                if (off + 8 > img_size) continue;
                if (type == 10) *(u64 *)(img + off) += delta;          /* IMAGE_REL_BASED_DIR64 */
                else if (type == 3) *(u32 *)(img + off) += (u32)delta; /* HIGHLOW */
            }
            r += bsize;
        }
        oh->ImageBase = base;
    }
    if (uvm_write(p, base, img, img_size) < 0) { kprintf("[portals] %s: out of memory\n", name); kfree(img); return -1; }
    /* page rights per section: code read-only + executable, data no-execute */
    uvm_protect(p, base, oh->SizeOfHeaders ? oh->SizeOfHeaders : 1, 0x02, NULL);
    for (int i = 0; i < nt->fh.NumberOfSections; i++) {
        u32 ch = sec[i].Characteristics, size = sec[i].VirtualSize ? sec[i].VirtualSize : sec[i].SizeOfRawData;
        if (!size) continue;
        int w = (ch & 0x80000000) != 0, x = (ch & 0x20000000) != 0;
        uvm_protect(p, base + sec[i].VirtualAddress, size, x ? (w ? 0x40 : 0x20) : (w ? 0x04 : 0x02), NULL);
    }
    ii->base = base;
    ii->size = img_size;
    ii->entry = oh->AddressOfEntryPoint ? base + oh->AddressOfEntryPoint : 0;
    ii->stack_reserve = oh->SizeOfStackReserve;
    kfree(img);
    return 0;
}

/* ---- mapping DLL files (SYS_MAP_IMAGE, used by portals.dll's loader) --------------
 * The file is read through the VFS (core/fs) when it is linked in and has a
 * C: drive, else from the RAM disk (\PORTALS\APPS...). The image is mapped
 * like a program: preferred base or relocated, page rights per section. */
typedef struct vfs_file vfs_file;
int vfs_open(const char *path, int access, int disposition, u32 attr, vfs_file **out) __attribute__((weak));
int vfs_read(vfs_file *f, void *buf, u32 len, u32 *done) __attribute__((weak));
int vfs_seek(vfs_file *f, long long off, int whence, u64 *newpos) __attribute__((weak));
int vfs_close(vfs_file *f) __attribute__((weak));
/* The file system side may offer one call that does all of this under its own lock. */
int kfile_read_all(const char *path, u8 **buf, u64 *size, u64 max) __attribute__((weak));
#define MAX_DLL_FILE (64u * 1024 * 1024)

static int read_whole_file(const char *path, u8 **out, u64 *osize)
{
    *out = NULL;
    if (kfile_read_all) {
        int r = kfile_read_all(path, out, osize, MAX_DLL_FILE);
        if (r == 0 && *out) return 0;
        if (r != 2 && r != 3) return r;
    } else if (vfs_open && vfs_read && vfs_seek && vfs_close) {
        vfs_file *f = NULL;                                    /* (each vfs_* call takes the VFS lock) */
        int r = vfs_open(path, 1, 3, 0, &f);                  /* VFS_READ, VFS_OPEN_EXISTING */
        u64 size = 0;
        if (r == 0 && vfs_seek(f, 0, 2, &size) == 0 && vfs_seek(f, 0, 0, NULL) == 0) {
            if (size > MAX_DLL_FILE) r = 8;
            else {
                u8 *buf = kmalloc(size + 1);
                u64 got = 0;
                while (buf && got < size) {
                    u32 n = 0, want = size - got > 0x100000 ? 0x100000 : (u32)(size - got);
                    if (vfs_read(f, buf + got, want, &n) || !n) break;
                    got += n;
                }
                if (buf && got == size) { *out = buf; *osize = size; }
                else { kfree(buf); r = buf ? 30 : 8; }        /* ERROR_READ_FAULT */
            }
        }
        if (f) vfs_close(f);
        if (*out) return 0;
        if (r != 2 && r != 3 && r != 15 && r != 0) return r;
    }
    /* the RAM disk: "C:\PORTALS\APPS\x.dll" -> "\PORTALS\APPS\x.dll" */
    const char *rp = path;
    if (((rp[0] | 0x20) == 'c') && rp[1] == ':') rp += 2;
    const rd_file *rf = fs_find(rp);
    if (!rf) return 2;                                         /* ERROR_FILE_NOT_FOUND */
    if (!rf->data) return 8;                                   /* listed but over the size limit */
    *out = (u8 *)rf->data;
    *osize = rf->size;
    return -1;                                                 /* found, but not ours to free */
}

int process_map_image(process_t *p, const char *path, u64 *base, u64 *size)
{
    u8 *buf;
    u64 fsize;
    int r = read_whole_file(path, &buf, &fsize);
    if (r > 0) return r;
    const char *name = path;
    for (const char *q = path; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') name = q + 1;
    image_info ii;
    int lr = load_image(p, buf, fsize, name, 0, &ii);
    if (r == 0) kfree(buf);
    if (lr < 0) return 193;                                    /* ERROR_BAD_EXE_FORMAT */
    *base = ii.base;
    *size = ii.size;
    return 0;
}

/* ---- threads of a process ------------------------------------------------------ */
#define TEB_SIZE 0x2000
#define TEB_TLS_ARRAY 0x1A00          /* our ThreadLocalStoragePointer array (in the TEB) */

thread_t *thread_create_user(process_t *p, u64 rip, u64 rcx, u64 rdx, u64 stack_reserve, int suspended)
{
    if (stack_reserve < 256 * 1024) stack_reserve = 256 * 1024;
    if (stack_reserve > 16 * 1024 * 1024) stack_reserve = 16 * 1024 * 1024;
    stack_reserve = (stack_reserve + 0xFFFF) & ~0xFFFFull;
    char nm[24];
    fmt_snprintf(nm, sizeof nm, "%s", p->name);
    thread_t *t = thread_alloc(nm, p);
    if (!t) return NULL;
    kobj_ref(&p->h);                                   /* the thread keeps its process alive */
    /* stack: [hard guard (reserved)][3 guard pages][stack ... top] */
    u64 sb = uvm_alloc(p, 0, stack_reserve, MEM_RESERVE, 0x04, MEM_PRIVATE);
    u64 teb = uvm_alloc(p, 0, TEB_SIZE, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_PRIVATE);
    if (!sb || !teb || !uvm_alloc(p, sb + 0x4000, stack_reserve - 0x4000, MEM_COMMIT, 0x04, MEM_PRIVATE) ||
        !uvm_alloc(p, sb + 0x1000, 0x3000, MEM_COMMIT, 0x104, MEM_PRIVATE)) {
        if (sb) uvm_free(p, sb, 0, MEM_RELEASE);
        if (teb) uvm_free(p, teb, 0, MEM_RELEASE);
        kobj_unref(&p->h);
        thread_discard(t);
        return NULL;
    }
    u64 top = sb + stack_reserve;
    u8 *tb = kzalloc(TEB_SIZE);
    if (tb) {
        *(u64 *)(tb + 0x08) = top;                     /* StackBase */
        *(u64 *)(tb + 0x10) = sb + 0x4000;             /* StackLimit */
        *(u64 *)(tb + 0x30) = teb;                     /* Self */
        *(u64 *)(tb + 0x40) = p->pid;                  /* ClientId.UniqueProcess */
        *(u64 *)(tb + 0x48) = t->tid;                  /* ClientId.UniqueThread */
        *(u64 *)(tb + 0x58) = teb + TEB_TLS_ARRAY;     /* ThreadLocalStoragePointer */
        *(u64 *)(tb + 0x60) = p->peb;                  /* ProcessEnvironmentBlock */
        *(u64 *)(tb + 0x1478) = sb;                    /* DeallocationStack */
        uvm_write(p, teb, tb, TEB_SIZE);
        kfree(tb);
    }
    t->teb = teb;
    t->stack_base = sb;
    t->stack_size = stack_reserve;
    t->user_start = rip;
    t->user_arg = rcx;
    t->user_rdx = rdx;
    t->user_rsp = top - 0x38;                          /* as after a call: [rsp] = return address 0 */
    t->suspend = suspended ? 1 : 0;
    u64 f = spin_lock_irqsave(&proc_lock);
    t->next_in_proc = p->threads;
    p->threads = t;
    p->n_threads++;
    spin_unlock_irqrestore(&proc_lock, f);
    u64 fl = spin_lock_irqsave(&sched_lock);
    sched_ready(t);
    spin_unlock_irqrestore(&sched_lock, fl);
    return t;
}

/* ---- creating a process ----------------------------------------------------------- */
static const char default_env[] =
    "OS=Portals\0PATH=C:\\PORTALS\\APPS\0PORTALS_VERSION=" PORTALS_VERSION "\0"
    "PROCESSOR_ARCHITECTURE=AMD64\0COMSPEC=C:\\PORTALS\\SHELL\0"
    /* the user's folders and the system root (the registry, src/cm.c, has the same) */
    "SystemRoot=C:\\PORTALS\0windir=C:\\PORTALS\0SystemDrive=C:\0USERNAME=User\0USERDOMAIN=PORTALS\0"
    "COMPUTERNAME=PORTALS\0USERPROFILE=C:\\Users\\User\0HOMEDRIVE=C:\0HOMEPATH=\\Users\\User\0"
    "APPDATA=C:\\Users\\User\\AppData\\Roaming\0LOCALAPPDATA=C:\\Users\\User\\AppData\\Local\0"
    "ProgramFiles=C:\\Program Files\0CommonProgramFiles=C:\\Program Files\\Common Files\0"
    "ProgramData=C:\\ProgramData\0ALLUSERSPROFILE=C:\\ProgramData\0PUBLIC=C:\\Users\\Public\0";

static size_t wput(wchar *dst, const char *s)
{
    size_t n = utf8_to_utf16(s, strlen(s), dst, 4096);
    dst[n] = 0;
    return n;
}

/* fs/win32 (if linked in): programs from the disks, and current directories. */
int winfile_find_program(const char *cwd, const char *prog, char *full, u32 fullsize, u8 **data, u64 *size) __attribute__((weak));
const char *winfile_shell_cwd(void) __attribute__((weak));

/* se.c: the token of a new process (tok or a copy of the creator's), its security descriptor,
 * and the manifest check; 0 or a Windows error. */
u32 se_process_setup(process_t *p, struct token *tok, const u8 *exe, u64 size) __attribute__((weak));
void se_token_drop(struct token *t) __attribute__((weak));
u32 se_user_env(struct token *tok, char *out, u32 max) __attribute__((weak));   /* "USERNAME=x\0USERPROFILE=...\0": bytes written */
process_t *process_create(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err)
{
    return process_create_ex(cmdline, env, suspended, main_thread, err, NULL);
}
process_t *process_create_ex(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err, struct token *tok)
{
    char name[64];
    int n = 0;
    const char *s = cmdline;
    *err = 2;                                          /* ERROR_FILE_NOT_FOUND */
    if (main_thread) *main_thread = NULL;
    while (*s == ' ') s++;
    /* the program name: first word (or quoted), without any folder */
    const char *ns = s, *ne;
    if (*s == '"') { ns = ++s; while (*s && *s != '"') s++; ne = s; if (*s) s++; }
    else { while (*s && *s != ' ') s++; ne = s; }
    char prog[260];                                    /* as typed, maybe with a folder: "D:\TOOLS\X.EXE" */
    int pl = 0, has_dir = 0;
    for (const char *q = ns; q < ne && pl < 255; q++) prog[pl++] = *q;
    prog[pl] = 0;
    for (const char *q = ns; q < ne; q++) if (*q == '\\' || *q == '/' || *q == ':') { ns = q + 1; has_dir = 1; }
    for (const char *q = ns; q < ne && n < 50; q++) name[n++] = *q;
    name[n] = 0;
    if (n == 0) { if (tok && se_token_drop) se_token_drop(tok); return NULL; }
    if (n < 4 || stricmp_(name + n - 4, ".exe") != 0) strcat(name, ".exe");

    /* The current directory: the parent's (a process, or the shell's). */
    process_t *parent = current_process();
    const char *cwd = parent && parent->cwd[0] ? parent->cwd : winfile_shell_cwd ? winfile_shell_cwd() : "C:\\";
    /* The program: through the file systems (current directory, then
     * C:\PORTALS\APPS, or the path given), else from the RAM disk boot.c filled. */
    char path[260];
    const u8 *data = NULL;
    u8 *vdata = NULL;
    u64 dsize = 0;
    int found = winfile_find_program ? winfile_find_program(cwd, prog, path, sizeof path, &vdata, &dsize) : 2;
    if (found == 8) { kprintf("[portals] %s is larger than 2 MB; Portals only runs programs under 2 MB for now\n", name); *err = 8; if (tok && se_token_drop) se_token_drop(tok); return NULL; }
    if (found == 5) { *err = 5; if (tok && se_token_drop) se_token_drop(tok); return NULL; }   /* no execute access to the file */
    if (found == 0) {                                  /* the process is named like the file on the disk */
        data = vdata;
        const char *b = path;
        for (const char *q = path; *q; q++) if (*q == '\\') b = q + 1;
        if (strlen(b) < sizeof name) strcpy(name, b);
    } else {
        fmt_snprintf(path, sizeof path, "C:\\PORTALS\\APPS\\%s", name);
        const rd_file *f = has_dir ? NULL : fs_find(path + 2);
        if (!f || !f->data) {
            if (f && f->size > MAX_APP_SIZE) { kprintf("[portals] %s is larger than 2 MB; Portals only runs programs under 2 MB for now\n", name); *err = 8; }
            else kprintf("[portals] %s: not found in \\PORTALS\\APPS\n", has_dir ? prog : name);
            if (tok && se_token_drop) se_token_drop(tok);
            return NULL;
        }
        data = f->data;
        dsize = f->size;
    }

    process_t *p = kzalloc(sizeof *p);
    if (!p) { kfree(vdata); *err = 8; if (tok && se_token_drop) se_token_drop(tok); return NULL; }
    if (se_process_setup) {                            /* takes tok over */
        u32 se = se_process_setup(p, tok, data, dsize);
        if (se) { kfree(vdata); kfree(p); *err = se; return NULL; }
    }
    obj_init(&p->h, OBJ_PROCESS);                      /* refs = 1: "alive" */
    kobj_ref(&p->h);                                   /* the caller's reference */
    strcpy(p->name, name);
    strcpy(p->path, path);
    strncpy(p->cwd, cwd, sizeof p->cwd - 1);
    p->pml4 = as_create();
    *err = 193;                                        /* ERROR_BAD_EXE_FORMAT */
    image_info exe, ulib;
    int bad = !p->pml4 || load_image(p, data, dsize, name, 1, &exe) < 0 ||
              load_image(p, ulib_image, (size_t)(ulib_image_end - ulib_image), "portals.dll", 0, &ulib) < 0;
    kfree(vdata);
    if (bad) goto fail;
    p->image_base = exe.base;
    p->image_size = exe.size;
    p->entry = exe.entry;
    p->ulib_base = ulib.base;

    /* PEB, process parameters, command line, image path, environment */
    size_t envlen = 0;
    char *kenv = NULL;                                 /* no block from the creator: the defaults, with the user's own folders (se.c) */
    if (env) { while (envlen < 16384 && (env[envlen] || env[envlen + 1])) envlen++; envlen += 2; }
    else {
        envlen = sizeof default_env;
        char *uenv = se_user_env ? kmalloc(2048) : NULL;
        u32 ul = uenv ? se_user_env(p->token, uenv, 2048) : 0;
        if (ul && (kenv = kmalloc(sizeof default_env + ul + 2))) {
            size_t o = 0;
            for (const char *v = default_env; *v; v += strlen(v) + 1) {       /* the defaults the user part does not replace */
                const char *eq = strchr(v, '=');
                size_t nl = eq ? (size_t)(eq - v) + 1 : strlen(v);
                int replaced = 0;
                for (const char *u = uenv; *u; u += strlen(u) + 1) if (strlen(u) >= nl && !memcmp(u, v, nl)) { replaced = 1; break; }
                if (!replaced) { memcpy(kenv + o, v, strlen(v) + 1); o += strlen(v) + 1; }
            }
            memcpy(kenv + o, uenv, ul); o += ul;
            kenv[o++] = 0;
            envlen = o;
        }
        kfree(uenv);
    }
    size_t clen = strlen(cmdline);
    u64 psize = 0x1000 + 0x400 + (clen + 1) * 2 + 1100 + envlen * 2 + 64;   /* + current directory and image path */
    psize = (psize + 4095) & ~4095ull;
    u64 peb = uvm_alloc(p, 0, psize, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_PRIVATE);
    u8 *pb = peb ? kzalloc(psize) : NULL;
    if (!pb) { kfree(kenv); *err = 8; goto fail; }
    p->peb = peb;
    *(u64 *)(pb + 0x10) = exe.base;                    /* ImageBaseAddress */
    *(u64 *)(pb + 0x20) = peb + 0x1000;                /* ProcessParameters */
    *(u32 *)(pb + 0xB8) = (u32)n_cpus;                 /* NumberOfProcessors */
    *(u32 *)(pb + 0x118) = 10;                         /* OSMajorVersion */
    *(u32 *)(pb + 0x11C) = 0;
    *(u16 *)(pb + 0x120) = 22631;                      /* OSBuildNumber: Windows 11 23H2 */
    *(u32 *)(pb + 0x124) = 2;                          /* OSPlatformId: VER_PLATFORM_WIN32_NT */
    u8 *pp = pb + 0x1000;
    *(u32 *)(pp + 0x00) = 0x400;
    *(u32 *)(pp + 0x04) = 0x400;
    *(u32 *)(pp + 0x08) = 1;                           /* normalized */
    *(u64 *)(pp + 0x20) = 0x100; *(u64 *)(pp + 0x28) = 0x104; *(u64 *)(pp + 0x30) = 0x108;   /* std handles */
    wchar *w = (wchar *)(pp + 0x400);
    u64 wva = peb + 0x1400;
#define USTR(off, str) do { size_t l_ = wput(w, str); *(u16 *)(pp + off) = (u16)(l_ * 2); \
        *(u16 *)(pp + off + 2) = (u16)(l_ * 2 + 2); *(u64 *)(pp + off + 8) = wva; w += l_ + 1; wva += (l_ + 1) * 2; } while (0)
    char cdir[264];
    size_t cl = strlen(p->cwd);
    fmt_snprintf(cdir, sizeof cdir, "%s%s", p->cwd, cl && p->cwd[cl - 1] == '\\' ? "" : "\\");
    USTR(0x38, cdir);                                  /* CurrentDirectory (with the final \) */
    USTR(0x60, p->path);                               /* ImagePathName */
    USTR(0x70, cmdline);                               /* CommandLine */
    wva = (wva + 15) & ~15ull;
    w = (wchar *)(pb + (wva - peb));
    *(u64 *)(pp + 0x80) = wva;                         /* Environment */
    *(u64 *)(pp + 0x3F0) = envlen * 2;                 /* EnvironmentSize */
    if (env) memcpy(w, env, envlen * 2);
    else if (kenv) { for (size_t i = 0; i < envlen; i++) w[i] = (u8)kenv[i]; }
    else for (size_t i = 0; i < envlen; i++) w[i] = (u8)default_env[i];
    kfree(kenv);
    uvm_write(p, peb, pb, psize);
    kfree(pb);

    u64 f2 = spin_lock_irqsave(&proc_lock);
    p->pid = next_pid;
    next_pid += 4;
    p->parent_pid = current_process() ? current_process()->pid : 0;
    p->start_ms = tick_ms();
    p->next = all_procs;
    all_procs = p;
    spin_unlock_irqrestore(&proc_lock, f2);

    thread_t *t = thread_create_user(p, ulib.entry, exe.base, peb, exe.stack_reserve, suspended);
    if (!t) {
        *err = 8;
        f2 = spin_lock_irqsave(&proc_lock);
        for (process_t **q = &all_procs; *q; q = &(*q)->next) if (*q == p) { *q = p->next; break; }
        spin_unlock_irqrestore(&proc_lock, f2);
        goto fail;
    }
    if (main_thread) { kobj_ref(&t->h); *main_thread = t; }
    *err = 0;
    if (process_created_hook) process_created_hook(p->parent_pid, p->pid);    /* console sessions are inherited (win32/conhost) */
    return p;
fail:
    as_destroy(p);
    if (se_process_free) se_process_free(p);
    kfree(p);
    return NULL;
}

/* ---- ending -------------------------------------------------------------------------- */
void process_terminate(process_t *p, u32 code)
{
    u64 f = spin_lock_irqsave(&proc_lock);
    if (!p->exiting) {
        p->exiting = 1;
        p->exit_code = code;
        for (thread_t *t = p->threads; t; t = t->next_in_proc) thread_terminate(t, code);
    }
    spin_unlock_irqrestore(&proc_lock, f);
}

/* The current thread t of process p is ending (called by sched_exit_current). */
static kapi_thread_exit_fn exit_hooks[8];
static int n_exit_hooks;
int kapi_on_thread_exit(kapi_thread_exit_fn fn)
{
    if (n_exit_hooks >= 8) return -1;
    exit_hooks[n_exit_hooks++] = fn;
    return 0;
}

struct token *se_desktop_token(void) __attribute__((weak));
int se_session_none(void) __attribute__((weak));
u32 kapi_process_start(const char *cmdline)
{
    u32 err = 0;                                       /* the desktop's programs: the signed-in user's (filtered) token */
    if (se_session_none && se_session_none()) return 0;   /* nobody is signed in: the desktop starts nothing */
    process_t *p = process_create_ex(cmdline, NULL, 0, NULL, &err, se_desktop_token ? se_desktop_token() : NULL);
    if (!p) return 0;
    u32 pid = p->pid;
    kobj_unref(&p->h);
    return pid;
}

void net_process_exit(u32 pid) __attribute__((weak));      /* drivers/net */

void process_thread_exited(thread_t *t)
{
    process_t *p = t->proc;
    if (t->imp_token && se_token_drop) { se_token_drop(t->imp_token); t->imp_token = NULL; }
    if (t->create_sd) { kfree(t->create_sd); t->create_sd = NULL; t->create_sdlen = 0; }
    u64 fl = spin_lock_irqsave(&sched_lock);
    mutexes_abandon(t);
    spin_unlock_irqrestore(&sched_lock, fl);
    u64 f = spin_lock_irqsave(&proc_lock);
    for (thread_t **pp = &p->threads; *pp; pp = &(*pp)->next_in_proc)
        if (*pp == t) { *pp = t->next_in_proc; break; }
    int last = --p->n_threads == 0;
    if (last && !p->exiting) { p->exiting = 1; p->exit_code = t->exit_code; }
    if (last) for (process_t **q = &all_procs; *q; q = &(*q)->next) if (*q == p) { *q = p->next; break; }
    spin_unlock_irqrestore(&proc_lock, f);
    for (int i = 0; i < n_exit_hooks; i++) exit_hooks[i](t->tid, p->pid, last);   /* GUI: its windows go */
    if (!last) {                                       /* free this thread's stack and TEB */
        uvm_free(p, t->stack_base, 0, MEM_RELEASE);
        uvm_free(p, t->teb, 0, MEM_RELEASE);
        return;
    }
    kprintf("[portals] %s exited with code %d (0x%X)\n", p->name, (int)p->exit_code, p->exit_code);
    handles_close_all(p);
    if (net_process_exit) net_process_exit(p->pid);
    as_switch(kernel_pml4);
    t->teb = 0;
    as_destroy(p);
    fl = spin_lock_irqsave(&sched_lock);
    p->h.signaled = 1;
    kobj_signal(&p->h);
    spin_unlock_irqrestore(&sched_lock, fl);
    t->proc = NULL;                                    /* from here on a kernel thread */
    kobj_unref(&p->h);                                 /* the thread's reference */
    kobj_unref(&p->h);                                 /* "alive" */
}

/* Task managers (SYS_PROC_INFO 5): every process with its CPU time and memory. */
#include "ntdefs.h"                                    /* kproc_info */
void (*process_created_hook)(u32 creator_pid, u32 pid);
int process_snapshot(kproc_info *out, int max)
{
    int n = 0;
    u64 f = spin_lock_irqsave(&proc_lock);             /* a listed process cannot lose its address space meanwhile */
    for (process_t *p = all_procs; p; p = p->next, n++) {
        if (n >= max) continue;
        kproc_info *o = &out[n];
        memset(o, 0, sizeof *o);
        o->pid = p->pid; o->parent_pid = p->parent_pid; o->threads = (u32)p->n_threads; o->start_ms = p->start_ms;
        for (thread_t *t = p->threads; t; t = t->next_in_proc) { o->cpu_ms += t->cpu_ms; if ((u32)t->prio > o->prio) o->prio = (u32)t->prio; }
        for (int i = 0; i < MAX_HANDLES; i++) if (p->handles[i]) o->handles++;
        strncpy(o->name, p->name, sizeof o->name - 1);
        strncpy(o->path, p->path, sizeof o->path - 1);
        uvm_usage(p, &o->ws_pages, &o->commit_pages);
    }
    spin_unlock_irqrestore(&proc_lock, f);
    return n;
}

/* shell "ps" */
void process_list(void)
{
    kprintf("  PID  THREADS  CPU(ms)  UPTIME(s)  NAME\n");
    u64 f = spin_lock_irqsave(&proc_lock);
    for (process_t *p = all_procs; p; p = p->next) {
        u64 cpu = 0;
        for (thread_t *t = p->threads; t; t = t->next_in_proc) cpu += t->cpu_ms;
        kprintf("  %-4u %7d  %7llu  %9llu  %s%s\n", p->pid, p->n_threads, cpu, (tick_ms() - p->start_ms) / 1000,
                p->name, p->exiting ? " (ending)" : "");
    }
    spin_unlock_irqrestore(&proc_lock, f);
}
