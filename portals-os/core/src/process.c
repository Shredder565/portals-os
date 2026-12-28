/*
 * process.c - processes: creating them from an .exe, their handle tables,
 * and ending them.
 *
 * What happens when you type "hello":
 *   1. find hello.exe (current folder, C:\PORTALS\APPS...) and check its headers
 *      (image.c; any size - its pages are read when they are touched);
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
#include "image.h"

process_t *all_procs;
static spinlock_t proc_lock = SPINLOCK_INIT;
static u32 next_pid = 100;
void mutexes_abandon(thread_t *t);
void thread_discard(thread_t *t);
int uvm_write(process_t *p, u64 va, const void *src, u64 n);

#define ULIB_BASE 0x7FF000000000ull
#define ULIB32 "C:\\PORTALS\\SYSWOW64\\portals32.dll"

/* The PEB and the process parameters: offsets in the 64-bit and in the 32-bit layout. */
typedef struct {
    u16 image, params, ncpus, major, build, platform;                                      /* PEB */
    u16 std, winflags, show, cwd, path, cmd, title, runtime, env, envsize;                 /* RTL_USER_PROCESS_PARAMETERS */
    u8  ptr;                                                                               /* size of a pointer */
} peb_layout;
static const peb_layout peb64 = { 0x10, 0x20, 0xB8, 0x118, 0x120, 0x124, 0x20, 0xA4, 0xA8, 0x38, 0x60, 0x70, 0xB0, 0xE0, 0x80, 0x3F0, 8 };
static const peb_layout peb32 = { 0x08, 0x10, 0x64, 0xA4, 0xAC, 0xB0, 0x18, 0x68, 0x6C, 0x24, 0x38, 0x40, 0x70, 0x88, 0x48, 0x290, 4 };
static void put_ptr(const peb_layout *l, u8 *at, u64 v) { if (l->ptr == 8) *(u64 *)at = v; else *(u32 *)at = (u32)v; }     /* (a 32-bit address is the lower half of ours) */

/* ---- handles ------------------------------------------------------------------
 * Values 0x400, 0x404, ... (0x100..0x108 are the console's pseudo handles).
 * The table grows in chunks that never move. */
#define HANDLE_BASE 0x400
static u64 hval(process_t *p, u64 h) { return p->wow ? (u64)(s64)(s32)h : h; }         /* handles of a 32-bit process have 32 bits; -1 is -1 */
static hent *hent_of(process_t *p, u64 h)                       /* p->lock held, or the entry is ours */
{
    h = hval(p, h);
    u64 i = (h - HANDLE_BASE) / 4;
    if (h < HANDLE_BASE || (h & 3) || i >= HANDLES_PER_CHUNK * HANDLE_CHUNKS || !p->hchunk[i / HANDLES_PER_CHUNK]) return NULL;
    return &p->hchunk[i / HANDLES_PER_CHUNK][i % HANDLES_PER_CHUNK];
}
static int hchunk_make(process_t *p, u32 c)
{
    if (c >= HANDLE_CHUNKS) return -1;
    if (p->hchunk[c]) return 0;
    hent *n = kzalloc(HANDLES_PER_CHUNK * sizeof *n);
    if (!n) return -1;
    u64 f = spin_lock_irqsave(&p->lock);
    if (!p->hchunk[c]) { p->hchunk[c] = n; n = NULL; }
    spin_unlock_irqrestore(&p->lock, f);
    kfree(n);
    return 0;
}

u64 handle_add_access(process_t *p, kobj *o, u32 access)
{
    for (;;) {
        u64 f = spin_lock_irqsave(&p->lock), h = 0;
        u32 i = p->hfree, need = HANDLE_CHUNKS;
        for (; i < HANDLES_PER_CHUNK * HANDLE_CHUNKS; i++) {
            hent *c = p->hchunk[i / HANDLES_PER_CHUNK];
            if (!c) { need = i / HANDLES_PER_CHUNK; break; }
            hent *e = &c[i % HANDLES_PER_CHUNK];
            if (e->o) continue;
            e->o = o; e->access = access; e->flags = 0;
            kobj_ref(o);
            p->n_handles++;
            p->hfree = i + 1;
            h = HANDLE_BASE + 4 * (u64)i;
            break;
        }
        spin_unlock_irqrestore(&p->lock, f);
        if (h || need >= HANDLE_CHUNKS || hchunk_make(p, need)) return h;
    }
}
u64 handle_add(process_t *p, kobj *o) { return handle_add_access(p, o, 0x1FFFFFFF); }

int handle_dup_at(process_t *p, u64 h, kobj *o, u32 access, u32 flags)
{
    h = hval(p, h);
    if (h < HANDLE_BASE || (h & 3) || hchunk_make(p, (u32)((h - HANDLE_BASE) / 4 / HANDLES_PER_CHUNK))) return -1;
    u64 f = spin_lock_irqsave(&p->lock);
    hent *e = hent_of(p, h);
    int r = e && !e->o ? 0 : -1;
    if (!r) { e->o = o; e->access = access; e->flags = flags; kobj_ref(o); p->n_handles++; }
    spin_unlock_irqrestore(&p->lock, f);
    return r;
}

u32 handle_access(process_t *p, u64 h)
{
    hent *e = hent_of(p, h);
    return e ? e->access : 0x1FFFFFFF;
}

int handle_flags(process_t *p, u64 h, u32 mask, u32 set, u32 *old)
{
    u64 f = spin_lock_irqsave(&p->lock);
    hent *e = hent_of(p, h);
    int r = e && e->o ? 0 : -1;
    if (!r) { if (old) *old = e->flags; e->flags = (e->flags & ~mask) | (set & mask); }
    spin_unlock_irqrestore(&p->lock, f);
    return r;
}

/* Returns the object with a reference added (kobj_unref when done), or NULL. */
kobj *handle_get(process_t *p, u64 h, int type)
{
    kobj *o = NULL;
    h = hval(p, h);
    if (h == ~0ull) o = &p->h;                                   /* GetCurrentProcess() */
    else if (h == ~1ull) o = &current_thread()->h;               /* GetCurrentThread() */
    else {
        u64 f = spin_lock_irqsave(&p->lock);
        hent *e = hent_of(p, h);
        o = e ? e->o : NULL;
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
    h = hval(p, h);
    u64 f = spin_lock_irqsave(&p->lock);
    hent *e = hent_of(p, h);
    kobj *o = e && !(e->flags & HF_PROTECT) ? e->o : NULL;
    if (o) {
        e->o = NULL; e->flags = 0;
        p->n_handles--;
        u32 i = (u32)((h - HANDLE_BASE) / 4);
        if (i < p->hfree) p->hfree = i;
    }
    spin_unlock_irqrestore(&p->lock, f);
    if (!o) return -1;
    kobj_unref(o);
    return 0;
}

void handles_close_all(process_t *p)
{
    for (int c = 0; c < HANDLE_CHUNKS; c++)
        for (int i = 0; p->hchunk[c] && i < HANDLES_PER_CHUNK; i++) {
            u64 f = spin_lock_irqsave(&p->lock);
            kobj *o = p->hchunk[c][i].o;
            p->hchunk[c][i].o = NULL;
            spin_unlock_irqrestore(&p->lock, f);
            if (o) kobj_unref(o);
        }
    p->n_handles = 0;
}

/* CreateProcess: the child gets the creator's inheritable handles, at the same values (all of
 * them, or those in the list). */
static int handles_inherit(process_t *child, process_t *from, const u64 *list, u32 nlist)
{
    for (u32 c = 0; c < HANDLE_CHUNKS; c++) {
        if (!from->hchunk[c]) continue;
        for (u32 i = 0; i < HANDLES_PER_CHUNK; i++) {
            u64 h = HANDLE_BASE + 4 * (u64)(c * HANDLES_PER_CHUNK + i);
            u64 f = spin_lock_irqsave(&from->lock);
            hent e = from->hchunk[c][i];
            if (e.o && (e.flags & HF_INHERIT)) kobj_ref(e.o); else e.o = NULL;
            spin_unlock_irqrestore(&from->lock, f);
            if (!e.o) continue;
            int want = !list;
            for (u32 k = 0; k < nlist && !want; k++) want = list[k] == h;
            int r = want ? handle_dup_at(child, h, e.o, e.access, e.flags) : 0;
            kobj_unref(e.o);
            if (r) return -1;
        }
    }
    return 0;
}

void se_process_free(process_t *p) __attribute__((weak));
void process_free(process_t *p)
{
    if (se_process_free) se_process_free(p);
    for (int c = 0; c < HANDLE_CHUNKS; c++) kfree(p->hchunk[c]);
    kfree(p);
}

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

/* ---- mapping DLL files (SYS_MAP_IMAGE, used by portals.dll's loader) --------------
 * The file is mapped through the VFS (core/fs) when it is linked in and has
 * a C: drive, else from the RAM disk (\PORTALS\APPS...): see image.c. */
/* fs/win32: the full path of a file and whether the caller may execute it: 0, or a Win32 error
 * (3 = there are no drives). */
int winfile_image_path(const char *path, char *full, u32 fullsize) __attribute__((weak));

static int ram_image(const char *full, image_t **im)             /* "C:\PORTALS\APPS\x.dll" -> "\PORTALS\APPS\x.dll" */
{
    const char *rp = full;
    if (((rp[0] | 0x20) == 'c') && rp[1] == ':') rp += 2;
    const rd_file *rf = fs_find(rp);
    if (!rf) return 2;                                           /* ERROR_FILE_NOT_FOUND */
    if (!rf->data) return 8;                                     /* listed, but only its disk has it */
    return image_open(rf->name, rf->data, rf->size, im);
}

int process_map_image(process_t *p, const char *path, int any_kind, u64 *base, u64 *size)
{
    char *full = kmalloc(1024);
    if (!full) return 8;
    image_t *im = NULL;
    int r = winfile_image_path ? winfile_image_path(path, full, 1024) : 3;
    if (!r) r = image_open(full, NULL, 0, &im);
    if (r == 2 || r == 3 || r == 15) r = ram_image(path, &im);
    kfree(full);
    if (r) return r;
    image_info ii;
    r = image_map(p, im, any_kind ? IMAGE_ANY_KIND : 0, &ii);
    image_close(im);                                             /* (the mapping keeps it) */
    if (r) return r;
    *base = ii.base;
    *size = ii.size;
    return 0;
}

/* ---- threads of a process ------------------------------------------------------ */
#define TEB_SIZE 0x2000
#define TEB_TLS_ARRAY 0x1A00          /* our ThreadLocalStoragePointer array (in the TEB) */
#define TEB32_SIZE 0x2000             /* the page Windows has, and one of ours */
#define TEB32_TLS_ARRAY 0x1100

u32 process_parent_pid(process_t *p) { return p->parent_pid; }
thread_t *thread_create_user(process_t *p, u64 rip, u64 rcx, u64 rdx, u64 stack_reserve, int suspended);
int process_ctrl_event(process_t *p, u32 event)
{
    if (p->user_ctrl_event && p->user_thread_start && !p->exiting) {
        thread_t *t = thread_create_user(p, p->user_thread_start, p->user_ctrl_event, event, 1024 * 1024, 0);
        if (t) return 1;                                   /* (its one reference is the running thread's own) */
    }
    process_terminate(p, 0xC000013A);                      /* STATUS_CONTROL_C_EXIT */
    return 0;
}

thread_t *thread_create_user(process_t *p, u64 rip, u64 rcx, u64 rdx, u64 stack_reserve, int suspended)
{
    if (stack_reserve < 256 * 1024) stack_reserve = 256 * 1024;
    if (stack_reserve > 256 * 1024 * 1024) stack_reserve = 256 * 1024 * 1024;     /* address space only: pages are charged as they are touched */
    stack_reserve = (stack_reserve + 0xFFFF) & ~0xFFFFull;
    char nm[24];
    fmt_snprintf(nm, sizeof nm, "%s", p->name);
    thread_t *t = thread_alloc(nm, p);
    if (!t) return NULL;
    kobj_ref(&p->h);                                   /* the thread keeps its process alive */
    /* stack: [hard guard (reserved)][3 guard pages][stack ... top] */
    u64 sb = uvm_alloc(p, 0, stack_reserve, MEM_RESERVE, 0x04, MEM_PRIVATE);
    u64 teb_size = p->wow ? TEB32_OFF + TEB32_SIZE : TEB_SIZE;
    u64 teb = uvm_alloc(p, 0, teb_size, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_PRIVATE);
    if (!sb || !teb || !uvm_alloc(p, sb + 0x4000, stack_reserve - 0x4000, MEM_COMMIT, 0x04, MEM_STACK_) ||
        !uvm_alloc(p, sb + 0x1000, 0x3000, MEM_COMMIT, 0x104, MEM_STACK_)) {
        if (sb) uvm_free(p, sb, 0, MEM_RELEASE);
        if (teb) uvm_free(p, teb, 0, MEM_RELEASE);
        kobj_unref(&p->h);
        thread_discard(t);
        return NULL;
    }
    u64 top = sb + stack_reserve;
    u8 *tb = kzalloc(teb_size);
    if (tb && p->wow) {
        *(u64 *)(tb + 0x30) = (u32)teb;                /* the 64-bit TEB (GS): only what tells who and where one is */
        *(u64 *)(tb + 0x40) = p->pid;
        *(u64 *)(tb + 0x48) = t->tid;
        u8 *t3 = tb + TEB32_OFF;
        *(u32 *)(t3 + 0x00) = 0xFFFFFFFF;              /* ExceptionList: the end of the chain */
        *(u32 *)(t3 + 0x04) = (u32)top;                /* StackBase */
        *(u32 *)(t3 + 0x08) = (u32)sb + 0x4000;        /* StackLimit */
        *(u32 *)(t3 + 0x18) = (u32)teb + TEB32_OFF;    /* Self */
        *(u32 *)(t3 + 0x20) = p->pid;
        *(u32 *)(t3 + 0x24) = t->tid;
        *(u32 *)(t3 + 0x2C) = (u32)teb + TEB32_OFF + TEB32_TLS_ARRAY;
        *(u32 *)(t3 + 0x30) = (u32)p->peb;
        *(u32 *)(t3 + 0xE0C) = (u32)sb;                /* DeallocationStack */
    } else if (tb) {
        *(u64 *)(tb + 0x08) = top;                     /* StackBase */
        *(u64 *)(tb + 0x10) = sb + 0x4000;             /* StackLimit */
        *(u64 *)(tb + 0x30) = teb;                     /* Self */
        *(u64 *)(tb + 0x40) = p->pid;                  /* ClientId.UniqueProcess */
        *(u64 *)(tb + 0x48) = t->tid;                  /* ClientId.UniqueThread */
        *(u64 *)(tb + 0x58) = teb + TEB_TLS_ARRAY;     /* ThreadLocalStoragePointer */
        *(u64 *)(tb + 0x60) = p->peb;                  /* ProcessEnvironmentBlock */
        *(u64 *)(tb + 0x1478) = sb;                    /* DeallocationStack */
    }
    if (tb) { uvm_write(p, teb, tb, teb_size); kfree(tb); }
    t->teb = teb;
    t->stack_base = sb;
    t->stack_size = stack_reserve;
    t->user_start = rip;
    t->user_arg = rcx;
    t->user_rdx = rdx;
    t->user_rsp = top - 0x38;                          /* as after a call: [rsp] = return address 0 */
    t->suspend = suspended ? 1 : 0;
    intr_frame *uf = (intr_frame *)(t->kstack_top - sizeof(intr_frame));     /* its first registers (SetThreadContext may change them before it runs) */
    memset(uf, 0, sizeof *uf);
    uf->rip = rip; uf->rsp = t->user_rsp; uf->rcx = rcx; uf->rdx = rdx;
    uf->cs = USER_CS; uf->ss = USER_SS; uf->rflags = 0x202;
    if (p->wow) {
        uf->rip = (u32)rip; uf->rsp = wow_stack_args(p, top, rcx, rdx); uf->cs = USER_CS32;     /* (no memory: it faults at once) */
        uf->rcx = uf->rdx = 0;
    }
    t->uframe = uf;
    t->start_ms = tick_ms();
    t->at_boundary = suspended;
    u64 f = spin_lock_irqsave(&proc_lock);
    int gone = p->exiting;                             /* it ends (Ctrl+C from outside can come at any time): no new threads */
    if (!gone) {
        t->next_in_proc = p->threads;
        p->threads = t;
        p->n_threads++;
    }
    spin_unlock_irqrestore(&proc_lock, f);
    if (gone) {
        uvm_free(p, sb, 0, MEM_RELEASE);
        uvm_free(p, teb, 0, MEM_RELEASE);
        kobj_unref(&p->h);
        thread_discard(t);
        return NULL;
    }
    u64 fl = spin_lock_irqsave(&sched_lock);
    sched_ready(t);
    spin_unlock_irqrestore(&sched_lock, fl);
    return t;
}

/* ---- creating a process ----------------------------------------------------------- */
static const char default_env[] =
    "OS=Portals\0PATH=C:\\PORTALS\\APPS\0PORTALS_VERSION=" PORTALS_VERSION "\0"
    "PROCESSOR_ARCHITECTURE=AMD64\0COMSPEC=C:\\PORTALS\\APPS\\cmd.exe\0"
    "PATHEXT=.COM;.EXE;.BAT;.CMD\0PROCESSOR_IDENTIFIER=AMD64\0TEMP=C:\\TEMP\0TMP=C:\\TEMP\0"
    /* the user's folders and the system root (the registry, src/cm.c, has the same) */
    "SystemRoot=C:\\PORTALS\0windir=C:\\PORTALS\0SystemDrive=C:\0USERNAME=User\0USERDOMAIN=PORTALS\0"
    "COMPUTERNAME=PORTALS\0USERPROFILE=C:\\Users\\User\0HOMEDRIVE=C:\0HOMEPATH=\\Users\\User\0"
    "APPDATA=C:\\Users\\User\\AppData\\Roaming\0LOCALAPPDATA=C:\\Users\\User\\AppData\\Local\0"
    "ProgramFiles=C:\\Program Files\0CommonProgramFiles=C:\\Program Files\\Common Files\0"
    "ProgramFiles(x86)=C:\\Program Files (x86)\0CommonProgramFiles(x86)=C:\\Program Files (x86)\\Common Files\0"
    "ProgramW6432=C:\\Program Files\0CommonProgramW6432=C:\\Program Files\\Common Files\0"
    "ProgramData=C:\\ProgramData\0ALLUSERSPROFILE=C:\\ProgramData\0PUBLIC=C:\\Users\\Public\0";

/* "set NAME=VALUE" in the kernel's shell: variables of the programs it starts. value "" removes one. */
static char shell_env[512];
void shell_setenv(const char *nv)
{
    const char *eq = strchr(nv, '=');
    if (!eq || eq == nv) { for (const char *v = shell_env; *v; v += strlen(v) + 1) kprintf("%s\n", v); return; }
    size_t nl = (size_t)(eq - nv) + 1, o = 0, len = strlen(nv) + 1;
    char *t = kzalloc(sizeof shell_env);
    if (!t) return;
    for (const char *v = shell_env; *v; v += strlen(v) + 1) if (strncmp(v, nv, nl)) { memcpy(t + o, v, strlen(v) + 1); o += strlen(v) + 1; }
    if (eq[1] && o + len + 1 < sizeof shell_env) memcpy(t + o, nv, len);
    memcpy(shell_env, t, sizeof shell_env);
    kfree(t);
}

/* fs/win32 (if linked in): programs from the disks, and current directories. */
int winfile_find_program(const char *cwd, const char *prog, char *full, u32 fullsize) __attribute__((weak));
const char *winfile_shell_cwd(void) __attribute__((weak));

/* se.c: the token of a new process (tok or a copy of the creator's), its security descriptor,
 * and the manifest check; 0 or a Windows error. */
u32 se_process_setup(process_t *p, struct token *tok, const u8 *manifest, u64 size, int old_setup) __attribute__((weak));

/* Windows' installer detection: a 32-bit program called "...setup...", "...install..." or "...update..." is taken for a
 * setup program from before UAC. se.c asks for an administrator if its manifest does not say which rights it wants. */
static int setup_name(const char *n)
{
    static const char *const w[] = { "setup", "install", "update" };
    for (; *n; n++) for (int i = 0; i < 3; i++) {
        int k = 0;
        while (w[i][k] && (n[k] | 0x20) == w[i][k]) k++;
        if (!w[i][k]) return 1;
    }
    return 0;
}
void se_token_drop(struct token *t) __attribute__((weak));
u32 se_user_env(struct token *tok, char *out, u32 max) __attribute__((weak));   /* "USERNAME=x\0USERPROFILE=...\0": bytes written */
process_t *process_create(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err)
{
    return process_create_ex(cmdline, env, suspended, main_thread, err, NULL);
}
process_t *process_create_ex(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err, struct token *tok)
{
    size_t el = 0;
    if (env) { while (el < 32767 && (env[el] || env[el + 1])) el++; el += 2; }
    proc_args a = { .cmdline = cmdline, .env = env, .env_len = el, .suspended = suspended, .tok = tok };
    return process_create_full(&a, main_thread, err);
}

static size_t put_w(wchar *dst, size_t max, const char *s)       /* UTF-8 -> UTF-16 with a final 0; length */
{
    size_t n = utf8_to_utf16(s, strlen(s), dst, max - 1);
    if (n > max - 1) n = max - 1;
    dst[n] = 0;
    return n;
}

/* The three standard handles of a new process. Its creator's, if CreateProcess did not name
 * any: console handles as they are, others duplicated into the child if it did not inherit them. */
static void std_handles(process_t *p, const proc_args *a, u64 out[3])
{
    static const u64 con[3] = { 0x100, 0x104, 0x108 };
    for (int i = 0; i < 3; i++) out[i] = a->use_std || a->creator ? a->std[i] : con[i];
    if (a->use_std || !a->creator) return;
    for (int i = 0; i < 3; i++) {
        if (out[i] < HANDLE_BASE) continue;
        kobj *o = handle_get(a->creator, out[i], 0);
        if (!o) { out[i] = 0; continue; }
        kobj *have = handle_get(p, out[i], 0);
        if (have != o) {
            u64 h = handle_add_access(p, o, handle_access(a->creator, out[i]));
            if (h) handle_flags(p, h, HF_INHERIT, HF_INHERIT, NULL);
            out[i] = h;
        }
        if (have) kobj_unref(have);
        kobj_unref(o);
    }
}

process_t *process_create_full(const proc_args *a, thread_t **main_thread, u32 *err)
{
    struct token *tok = a->tok;
    char name[64];
    int n = 0;
    const char *cmdline = a->cmdline, *s = a->app ? a->app : cmdline;
    *err = 2;                                          /* ERROR_FILE_NOT_FOUND */
    if (main_thread) *main_thread = NULL;
    while (*s == ' ' && !a->app) s++;
    /* the program name: first word (or quoted), without any folder */
    const char *ns = s, *ne;
    if (a->app) ne = s + strlen(s);
    else if (*s == '"') { ns = ++s; while (*s && *s != '"') s++; ne = s; if (*s) s++; }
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
    if (has_dir) wow_redirect(prog, sizeof prog);
    const char *cwd = a->cwd ? a->cwd : parent && parent->cwd[0] ? parent->cwd : winfile_shell_cwd ? winfile_shell_cwd() : "C:\\";
    /* The program: through the file systems (current directory, then
     * C:\PORTALS\APPS, or the path given), else from the RAM disk boot.c filled. */
    char path[260];
    image_t *im = NULL;
    int found = winfile_find_program ? winfile_find_program(parent && parent->cwd[0] ? parent->cwd : cwd, prog, path, sizeof path) : 2, e;
    if (found == 5) { *err = 5; if (tok && se_token_drop) se_token_drop(tok); return NULL; }   /* no execute access to the file */
    if (found == 0) {                                  /* the process is named like the file on the disk */
        const char *b = path;
        for (const char *q = path; *q; q++) if (*q == '\\') b = q + 1;
        if (strlen(b) < sizeof name) strcpy(name, b);
        e = image_open(path, NULL, 0, &im);
    } else {
        fmt_snprintf(path, sizeof path, "C:\\PORTALS\\APPS\\%s", name);
        e = has_dir ? 2 : ram_image(path, &im);
        if (e == 2) kprintf("[portals] %s: not found in \\PORTALS\\APPS\n", has_dir ? prog : name);
        else if (e == 8 && !im) kprintf("[portals] %s: too big for the RAM disk, and there is no disk to run it from\n", name);
    }
    if (e) { *err = (u32)e; if (tok && se_token_drop) se_token_drop(tok); return NULL; }

    process_t *p = kzalloc(sizeof *p);
    if (!p) { image_close(im); *err = 8; if (tok && se_token_drop) se_token_drop(tok); return NULL; }
    if (se_process_setup) {                            /* takes tok over */
        u32 ml, se;
        u8 *manifest = image_manifest(im, &ml);
        se = se_process_setup(p, tok, manifest, ml, image_is32(im) && setup_name(name));
        kfree(manifest);
        if (se) { image_close(im); kfree(p); *err = se; return NULL; }
    }
    obj_init(&p->h, OBJ_PROCESS);                      /* refs = 1: "alive" */
    kobj_ref(&p->h);                                   /* the caller's reference */
    strcpy(p->name, name);
    strcpy(p->path, path);
    strncpy(p->cwd, cwd, sizeof p->cwd - 1);
    image_info exe, ulib;
    image_t *ul = NULL;
    p->wow = image_is32(im);
    p->va_min = p->wow ? WOW_BASE + 0x10000 : user_min;
    p->va_max = p->wow ? WOW_BASE + 0x7FFF0000ull : USER_TOP;
    p->pml4 = as_create(p->wow, &p->pml4_user);
    e = p->pml4 ? image_map(p, im, IMAGE_IS_EXE, &exe) : 8;
    image_close(im);
    if (!e && p->wow) {                                /* our half of a 32-bit program is a file: only those who start one pay for it */
        if (exe.large) p->va_max = WOW_BASE + 0xFFFF0000ull;       /* IMAGE_FILE_LARGE_ADDRESS_AWARE */
        e = image_open(ULIB32, NULL, 0, &ul);
        if (e) kprintf("[portals] %s: a 32-bit program, and " ULIB32 " is missing or damaged (error %d)\n", p->name, e);
        else if (!image_is32(ul)) e = 193;
        if (!e && as_map_kuser(p)) e = 8;
    } else if (!e) e = image_open("portals.dll", ulib_image, (u64)(ulib_image_end - ulib_image), &ul);
    if (!e) e = image_map(p, ul, IMAGE_FIXED, &ulib);
    image_close(ul);
    if (!e && a->inherit && a->creator && handles_inherit(p, a->creator, a->hlist, a->n_hlist)) e = 8;
    *err = (u32)e;
    if (e) goto fail;
    p->image_base = exe.base;
    p->image_size = exe.size;
    p->entry = exe.entry;
    p->ulib_base = ulib.base;

    /* PEB, process parameters, command line, image path, environment */
    size_t envlen = a->env_len;
    char *kenv = NULL;                                 /* no block from the creator: the defaults, with the user's own folders (se.c) */
    if (!a->env) {
        envlen = sizeof default_env;
        char *uenv = se_user_env ? kmalloc(2048 + sizeof shell_env) : NULL;
        u32 sl_ = 0;
        if (uenv && !a->creator) { while (shell_env[sl_]) sl_ += (u32)strlen(shell_env + sl_) + 1; memcpy(uenv, shell_env, sl_); }     /* the shell's "set" */
        u32 ul_ = uenv ? se_user_env(p->token, uenv + sl_, 2048) : 0;
        if (ul_) ul_ += sl_;
        if (ul_ && (kenv = kmalloc(sizeof default_env + ul_ + 2))) {
            size_t o = 0;
            for (const char *v = default_env; *v; v += strlen(v) + 1) {       /* the defaults the user part does not replace */
                const char *eq = strchr(v, '=');
                size_t nl = eq ? (size_t)(eq - v) + 1 : strlen(v);
                int replaced = 0;
                for (const char *u = uenv; *u; u += strlen(u) + 1) if (strlen(u) >= nl && !memcmp(u, v, nl)) { replaced = 1; break; }
                if (!replaced) { memcpy(kenv + o, v, strlen(v) + 1); o += strlen(v) + 1; }
            }
            memcpy(kenv + o, uenv, ul_); o += ul_;
            kenv[o++] = 0;
            envlen = o;
        }
        kfree(uenv);
    }
    size_t clen = a->wcmd ? a->wcmd_len : strlen(cmdline);
    u64 psize = 0x1000 + 0x400 + (clen + 1) * 2 + (strlen(p->cwd) + strlen(p->path) + a->title_len + 8) * 2 + a->crt_len + (envlen + WOW_ENV_ROOM) * 2 + 128;
    psize = (psize + 4095) & ~4095ull;
    u64 peb = uvm_alloc(p, 0, psize, MEM_RESERVE | MEM_COMMIT, 0x04, MEM_PRIVATE);
    u8 *pb = peb ? kzalloc(psize) : NULL;
    if (!pb) { kfree(kenv); *err = 8; goto fail; }
    p->peb = peb;
    const peb_layout *lay = p->wow ? &peb32 : &peb64;
    put_ptr(lay, pb + lay->image, exe.base);           /* ImageBaseAddress */
    put_ptr(lay, pb + lay->params, peb + 0x1000);      /* ProcessParameters */
    *(u32 *)(pb + lay->ncpus) = (u32)n_cpus;           /* NumberOfProcessors */
    *(u32 *)(pb + lay->major) = 10;                    /* OSMajorVersion (OSMinorVersion 0 follows) */
    *(u16 *)(pb + lay->build) = 22631;                 /* OSBuildNumber: Windows 11 23H2 */
    *(u32 *)(pb + lay->platform) = 2;                  /* OSPlatformId: VER_PLATFORM_WIN32_NT */
    u8 *pp = pb + 0x1000;
    *(u32 *)(pp + 0x00) = 0x400;
    *(u32 *)(pp + 0x04) = 0x400;
    *(u32 *)(pp + 0x08) = 1;                           /* normalized */
    u64 std[3];
    std_handles(p, a, std);
    for (int i = 0; i < 3; i++) put_ptr(lay, pp + lay->std + i * lay->ptr, std[i]);
    *(u32 *)(pp + lay->winflags) = a->si_flags;        /* WindowFlags = STARTUPINFO.dwFlags */
    *(u32 *)(pp + lay->show) = a->show;                /* ShowWindowFlags */
    wchar *w = (wchar *)(pp + 0x400);
    u64 wva = peb + 0x1400;
#define USTR(off, len) do { size_t l_ = (len); *(u16 *)(pp + (off)) = (u16)(l_ * 2); \
        *(u16 *)(pp + (off) + 2) = (u16)(l_ * 2 + 2); put_ptr(lay, pp + (off) + lay->ptr, wva); w += l_ + 1; wva += (l_ + 1) * 2; } while (0)
    size_t cl = put_w(w, 262, p->cwd);
    if (!cl || w[cl - 1] != '\\') { w[cl++] = '\\'; w[cl] = 0; }
    USTR(lay->cwd, cl);                                   /* CurrentDirectory (with the final \) */
    USTR(lay->path, put_w(w, 261, p->path));               /* ImagePathName */
    if (a->wcmd) { memcpy(w, a->wcmd, clen * 2); w[clen] = 0; } else clen = put_w(w, clen + 1, cmdline);
    USTR(lay->cmd, clen);                                 /* CommandLine */
    if (a->title) { memcpy(w, a->title, a->title_len * 2); USTR(lay->title, a->title_len); }     /* WindowTitle */
    wva = (wva + 15) & ~15ull;
    if (a->crt_len) {                                  /* RuntimeData (GetStartupInfo: lpReserved2) */
        memcpy(pb + (wva - peb), a->crt, a->crt_len);
        *(u16 *)(pp + lay->runtime) = *(u16 *)(pp + lay->runtime + 2) = (u16)a->crt_len;
        put_ptr(lay, pp + lay->runtime + lay->ptr, wva);
        wva = (wva + a->crt_len + 15) & ~15ull;
    }
    w = (wchar *)(pb + (wva - peb));
    put_ptr(lay, pp + lay->env, wva);                  /* Environment */
    if (a->env) memcpy(w, a->env, envlen * 2);
    else for (size_t i = 0; i < envlen; i++) w[i] = (u8)(kenv ? kenv[i] : default_env[i]);
    if (p->wow != (a->creator && a->creator->wow)) envlen = wow_env(w, envlen, p->wow);
    put_ptr(lay, pp + lay->envsize, envlen * 2);       /* EnvironmentSize */
    kfree(kenv);
    e = uvm_write(p, peb, pb, psize);
    kfree(pb);
    if (e) { *err = 8; goto fail; }

    u64 f2 = spin_lock_irqsave(&proc_lock);
    p->pid = next_pid;
    next_pid += 4;
    p->parent_pid = a->creator ? a->creator->pid : current_process() ? current_process()->pid : 0;
    p->start_ms = tick_ms();
    p->next = all_procs;
    all_procs = p;
    spin_unlock_irqrestore(&proc_lock, f2);

    struct job_core *job = a->job ? a->job : a->creator && !(a->create_flags & 0x01000000) ? a->creator->job : NULL;   /* CREATE_BREAKAWAY_FROM_JOB */
    if (job) job_add_process(job, p);
    p->stack_reserve = exe.stack_reserve;
    thread_t *t = thread_create_user(p, ulib.entry, exe.base, peb, exe.stack_reserve, a->suspended);
    if (!t) {
        *err = 8;
        f2 = spin_lock_irqsave(&proc_lock);
        for (process_t **q = &all_procs; *q; q = &(*q)->next) if (*q == p) { *q = p->next; break; }
        spin_unlock_irqrestore(&proc_lock, f2);
        job_process_exit(p, 0);
        goto fail;
    }
    if (main_thread) { kobj_ref(&t->h); *main_thread = t; }
    *err = 0;
    if (process_created_hook) process_created_hook(p->parent_pid, p->pid);    /* console sessions are inherited (win32/conhost) */
    return p;
fail:
    handles_close_all(p);
    as_destroy(p);
    process_free(p);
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
    t->end_ms = tick_ms();
    p->cpu_ms += t->cpu_ms;
    int last = --p->n_threads == 0;
    if (last) p->end_ms = t->end_ms;
    else __atomic_add_fetch(&p->leaving, 1, __ATOMIC_SEQ_CST);
    if (last && !p->exiting) { p->exiting = 1; p->exit_code = t->exit_code; }
    if (last) for (process_t **q = &all_procs; *q; q = &(*q)->next) if (*q == p) { *q = p->next; break; }
    spin_unlock_irqrestore(&proc_lock, f);
    /* The clean-up below may sleep (klock). The other ending threads are off the list but may still be
     * in it, in this address space: the last thread waits for them before it takes the space away. */
    if (last) {
        fl = spin_lock_irqsave(&sched_lock);
        p->last_waits = t;
        while (__atomic_load_n(&p->leaving, __ATOMIC_SEQ_CST)) { t->state = T_BLOCKED; schedule(); }
        p->last_waits = NULL;
        spin_unlock_irqrestore(&sched_lock, fl);
    }
    for (int i = 0; i < n_exit_hooks; i++) exit_hooks[i](t->tid, p->pid, last);   /* GUI: its windows go */
    if (!last) {                                       /* free this thread's stack and TEB */
        kio_thread_exit(t, 0);
        uvm_free(p, t->stack_base, 0, MEM_RELEASE);
        uvm_free(p, t->teb, 0, MEM_RELEASE);
        fl = spin_lock_irqsave(&sched_lock);           /* from here on it does not touch the address space */
        t->as_left = 1;
        t->teb = 0;
        as_switch(kernel_pml4);
        if (!__atomic_sub_fetch(&p->leaving, 1, __ATOMIC_SEQ_CST) && p->last_waits && p->last_waits->state == T_BLOCKED) sched_ready(p->last_waits);
        spin_unlock_irqrestore(&sched_lock, fl);
        return;
    }
    kprintf("[portals] %s exited with code %d (0x%X)\n", p->name, (int)p->exit_code, p->exit_code);
    kio_thread_exit(t, 1);
    job_process_exit(p, p->exit_code);
    handles_close_all(p);
    if (net_process_exit) net_process_exit(p->pid);
    fl = spin_lock_irqsave(&sched_lock);
    t->as_left = 1;
    t->teb = 0;
    as_switch(kernel_pml4);
    spin_unlock_irqrestore(&sched_lock, fl);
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
        o->cpu_ms = p->cpu_ms;
        for (thread_t *t = p->threads; t; t = t->next_in_proc) { o->cpu_ms += t->cpu_ms; if ((u32)t->prio > o->prio) o->prio = (u32)t->prio; }
        o->handles = p->n_handles;
        o->wow = (u32)p->wow;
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
        kprintf("  %-4u %7d  %7llu  %9llu  %s%s%s\n", p->pid, p->n_threads, cpu, (tick_ms() - p->start_ms) / 1000,
                p->name, p->wow ? " (32 bit)" : "", p->exiting ? " (ending)" : "");
    }
    spin_unlock_irqrestore(&proc_lock, f);
}
