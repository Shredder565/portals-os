/*
 * wow.c - what the kernel does differently for 32-bit (i386) programs.
 *
 * It is little, because the work is done elsewhere. The program's code runs in
 * 32-bit segments in a view of its own (mm.c as_create, arch.S), and it comes
 * with its own portals.dll: C:\PORTALS\SYSWOW64\portals32.dll, the same sources
 * compiled for i386. That one calls the same system calls with the same 64-bit
 * arguments and the same structures; the kernel's functions behind them cannot
 * tell the difference, and check every address as they do for a 64-bit program
 * (a 32-bit address a arrives as WOW_BASE + a, see core.h). Left for this file:
 *
 *   - the system call instruction, INT 0x2E (as on 32-bit Windows before
 *     SYSENTER). It returns with IRETQ, which has none of the differences
 *     between Intel and AMD that SYSRET and SYSEXIT have in this mode;
 *   - exceptions: the i386 EXCEPTION_RECORD and CONTEXT on the program's stack;
 *   - GetThreadContext, SetThreadContext and NtContinue;
 *   - the first stack of a thread.
 *
 * 64-bit code in a 32-bit process: a program may jump to segment 0x2B as on
 * Windows. It may even make system calls there; they mean what they mean in any
 * process. If it faults, the process ends.
 */
#include "core.h"
#include "ntdefs.h"
#include "kio_abi.h"

void crash_report(thread_t *t, u32 code, u64 rip);

void wow_syscall(intr_frame *f)
{
    thread_t *t = current_thread();
    if (!t->proc->wow || f->cs != USER_CS32) {            /* a 64-bit program has no INT 0x2E */
        f->vector = 13;
        f->error = VEC_WOW << 3 | 2;
        exception_from_user(f, 0, t->ufx);
        return;
    }
    u64 a[6];
    f->vector = VEC_SYSCALL;
    f->rsp = (u32)f->rsp;
    sti();
    u64 r = copy_from_user(a, (void *)(WOW_BASE + (u32)f->rdx), sizeof a) ? ~0ull : syscall_call((u32)f->rax, a);
    if (f->vector == VEC_SYSCALL) { f->rax = (u32)r; f->rdx = r >> 32; }      /* (not if the thread was given new registers meanwhile) */
}

/* ---- the x87 state: FXSAVE <-> FSAVE ----------------------------------------------------- */
static void fp_to_32(CONTEXT32 *c, const u8 *fx)
{
    u32 tags = 0, top = (*(const u16 *)(fx + 2) >> 11) & 7;
    for (u32 i = 0; i < 8; i++) {                         /* i: the physical register; the area has them from the top of the stack */
        const u8 *st = fx + 32 + 16 * ((i - top) & 7);
        u32 e = *(const u16 *)(st + 8) & 0x7FFF;
        u64 m = *(const u64 *)st;
        u32 tag = !(fx[4] & (1u << i)) ? 3 : e == 0x7FFF || !(m >> 63) ? (e || m ? 2 : 1) : 0;    /* empty, special, zero, valid */
        tags |= tag << (2 * i);
    }
    c->FloatSave.ControlWord = 0xFFFF0000u | *(const u16 *)fx;
    c->FloatSave.StatusWord = 0xFFFF0000u | *(const u16 *)(fx + 2);
    c->FloatSave.TagWord = 0xFFFF0000u | tags;
    c->FloatSave.ErrorOffset = *(const u32 *)(fx + 8);
    c->FloatSave.ErrorSelector = *(const u16 *)(fx + 12) | (u32)(*(const u16 *)(fx + 6) & 0x7FF) << 16;
    c->FloatSave.DataOffset = *(const u32 *)(fx + 16);
    c->FloatSave.DataSelector = *(const u16 *)(fx + 20) | 0xFFFF0000u;
    for (int i = 0; i < 8; i++) memcpy(c->FloatSave.RegisterArea + 10 * i, fx + 32 + 16 * i, 10);
}
static void fp_from_32(u8 *fx, const CONTEXT32 *c)
{
    u8 have = 0;
    for (u32 i = 0; i < 8; i++) if (((c->FloatSave.TagWord >> (2 * i)) & 3) != 3) have |= (u8)(1u << i);
    *(u16 *)fx = (u16)c->FloatSave.ControlWord;
    *(u16 *)(fx + 2) = (u16)c->FloatSave.StatusWord;
    fx[4] = have; fx[5] = 0;
    *(u16 *)(fx + 6) = (c->FloatSave.ErrorSelector >> 16) & 0x7FF;
    *(u32 *)(fx + 8) = c->FloatSave.ErrorOffset; *(u32 *)(fx + 12) = (u16)c->FloatSave.ErrorSelector;
    *(u32 *)(fx + 16) = c->FloatSave.DataOffset; *(u32 *)(fx + 20) = (u16)c->FloatSave.DataSelector;
    for (int i = 0; i < 8; i++) { memset(fx + 32 + 16 * i, 0, 16); memcpy(fx + 32 + 16 * i, c->FloatSave.RegisterArea + 10 * i, 10); }
}

/* ---- contexts -------------------------------------------------------------------------------- */
#define C_CONTROL  1
#define C_INTEGER  2
#define C_SEGMENTS 4
#define C_FLOAT    8
#define C_DEBUG    0x10
#define C_EXTENDED 0x20

static void context_get(CONTEXT32 *c, const intr_frame *f, const u8 *fx)
{
    u32 w = c->ContextFlags;
    if (w & C_CONTROL) {
        c->Ebp = (u32)f->rbp; c->Eip = (u32)f->rip; c->SegCs = USER_CS32; c->EFlags = (u32)f->rflags; c->Esp = (u32)f->rsp; c->SegSs = USER_SS;
    }
    if (w & C_INTEGER) {
        c->Edi = (u32)f->rdi; c->Esi = (u32)f->rsi; c->Ebx = (u32)f->rbx; c->Edx = (u32)f->rdx; c->Ecx = (u32)f->rcx; c->Eax = (u32)f->rax;
    }
    if (w & C_SEGMENTS) { c->SegGs = 0; c->SegFs = USER_FS32; c->SegEs = c->SegDs = USER_SS; }
    if (w & C_DEBUG) c->Dr0 = c->Dr1 = c->Dr2 = c->Dr3 = c->Dr6 = c->Dr7 = 0;
    if ((w & C_FLOAT) && fx) fp_to_32(c, fx);
    if ((w & C_EXTENDED) && fx) memcpy(c->ExtendedRegisters, fx, 512);
}

/* KIO_CONTEXT for a thread of a 32-bit process; sched_lock held, c is a kernel copy. */
void wow_context_get(thread_t *t, CONTEXT32 *c) { context_get(c, t->uframe, t->ufx ? t->ufx : t->fpu); }
void wow_context_set(thread_t *t, const CONTEXT32 *c)
{
    intr_frame *f = t->uframe;
    u8 *fx = t->ufx ? t->ufx : t->fpu;
    u32 w = c->ContextFlags;
    if (w & C_CONTROL) {                                  /* whatever the segments say: 32-bit code, ring 3 */
        f->rbp = c->Ebp; f->rip = c->Eip; f->rsp = c->Esp;
        f->rflags = (c->EFlags & 0x240DD5) | 0x202;       /* CF PF AF ZF SF TF DF OF AC ID */
        f->cs = USER_CS32; f->ss = USER_SS;
    }
    if (w & C_INTEGER) {
        f->rdi = c->Edi; f->rsi = c->Esi; f->rbx = c->Ebx; f->rdx = c->Edx; f->rcx = c->Ecx; f->rax = c->Eax;
    }
    if (w & C_EXTENDED) { u32 m = *(u32 *)(fx + 28); memcpy(fx, c->ExtendedRegisters, 512); *(u32 *)(fx + 24) &= 0xFFFF; *(u32 *)(fx + 28) = m; memset(fx + 416, 0, 96); }
    if (w & C_FLOAT) fp_from_32(fx, c);
    f->vector = VEC_SYSCALL_CTX;
}

/* ---- exceptions -------------------------------------------------------------------------------- */
void wow_exception(intr_frame *f, EXCEPTION_RECORD_ *rec, u8 *fx)
{
    thread_t *t = current_thread();
    process_t *p = t->proc;
    int ok = f->cs == USER_CS32 && p->user_exc_dispatch;
    EXC_STACK_LAYOUT32 *l = ok ? kzalloc(sizeof *l) : NULL;
    u32 sp = ((u32)f->rsp - (u32)sizeof *l) & ~15u;
    if (l && (u32)f->rsp > sizeof *l + 16) {
        l->rec.ExceptionCode = rec->ExceptionCode;
        l->rec.ExceptionAddress = (u32)f->rip;
        l->rec.NumberParameters = rec->NumberParameters;
        for (u32 i = 0; i < rec->NumberParameters && i < 15; i++) l->rec.ExceptionInformation[i] = (u32)rec->ExceptionInformation[i];
        l->ctx.ContextFlags = CONTEXT_I386_ALL;
        context_get(&l->ctx, f, fx);
        l->rec_at = sp + (u32)__builtin_offsetof(EXC_STACK_LAYOUT32, rec);
        l->ctx_at = sp + (u32)__builtin_offsetof(EXC_STACK_LAYOUT32, ctx);
        ok = copy_to_user((void *)(WOW_BASE + sp), l, sizeof *l) == 0;
    } else ok = 0;
    kfree(l);
    if (!ok) {
        if (f->cs != USER_CS32) kprintf("\n[portals] %s: a fault in 64-bit code of a 32-bit program\n", p->name);
        crash_report(t, rec->ExceptionCode, f->rip);
        process_terminate(p, rec->ExceptionCode);
        sched_exit_current();
    }
    f->rip = (u32)p->user_exc_dispatch;
    f->rsp = sp;
    f->rflags &= ~0x500ull;                               /* no single step, forward */
    __asm__ volatile("mov %w0, %%ds; mov %w0, %%es; mov %w1, %%fs" : : "r"(USER_SS), "r"(USER_FS32));   /* (the fault may be about them) */
}

/* The stack of a new thread as after "call fn(a, b)" from address 0: its ESP, 0 = no memory. */
u64 wow_stack_args(process_t *p, u64 top, u64 a, u64 b)
{
    int uvm_write(process_t *p, u64 va, const void *src, u64 n);
    u32 w[3] = { 0, (u32)a, (u32)b };
    u64 sp = ((top - 0x40) & ~15ull) - 4;                 /* (the arguments are 16-byte aligned, as GCC wants them) */
    return uvm_write(p, sp, w, sizeof w) ? 0 : (u32)sp;
}

/* ---- folders ---------------------------------------------------------------------------
 * C:\PORTALS\SYSTEM is the folder of the 32-bit DLLs and tools, C:\PORTALS\SYSWOW64, for a 32-bit program; the real one
 * is C:\PORTALS\SYSNATIVE for it. A thread can turn that off (Wow64DisableWow64FsRedirection). This is a convenience for
 * programs, not a protection: the checks of the file system come after it. path: absolute, max bytes of room. */
void wow_redirect(char *path, size_t max)
{
    static const char sys[] = "C:\\PORTALS\\SYSTEM", nat[] = "C:\\PORTALS\\SYSNATIVE", wow[] = "C:\\PORTALS\\SYSWOW64";
    const process_t *p = current_process();
    if (!p || !p->wow) return;
    for (int i = 0; i < 2; i++) {
        const char *from = i ? nat : sys, *to = i ? sys : wow;
        const size_t n = strlen(from), l = strlen(path), m = strlen(to);
        size_t k = 0;
        while (k < n && (path[k] == '/' ? '\\' : tolower_((u8)path[k])) == tolower_((u8)from[k])) k++;
        if (k < n || (path[n] && path[n] != '\\' && path[n] != '/')) continue;
        if (!i && (current_thread()->wow_raw || !strncmp(path + n, "\\drivers\\etc", 12)) ) return;
        if (l - n + m >= max) return;
        memmove(path + m, path + n, l - n + 1);
        memcpy(path, to, m);
        return;
    }
}
/* (flag) -> the old one: 1 = this thread sees the folders as they are */
static u64 sys_raw_folders(u64 on, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = current_thread();
    const u64 old = t->wow_raw;
    if (on < 2) t->wow_raw = (u8)on;
    return old;
}

/* ---- environment ----------------------------------------------------------------------- */
static const wchar *env_find(const wchar *e, const char *name)      /* its value, or NULL */
{
    for (; *e; ) {
        size_t i = 0;
        while (name[i] && tolower_((char)(e[i] < 128 ? e[i] : 1)) == tolower_(name[i])) i++;
        if (!name[i] && e[i] == '=') return e + i + 1;
        while (*e++) { }
    }
    return NULL;
}
size_t wow_env(wchar *env, size_t len, int to32)
{
    static const struct { const char *name, *from32, *from64, *v32, *v64; } var[] = {      /* what it becomes: another variable's value, or a text (NULL: gone) */
        { "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432", NULL, NULL }, { "CommonProgramFiles", "CommonProgramFiles(x86)", "CommonProgramW6432", NULL, NULL },
        { "PROCESSOR_ARCHITECTURE", NULL, NULL, "x86", "AMD64" }, { "PROCESSOR_ARCHITEW6432", NULL, NULL, "AMD64", NULL },
    };
    wchar *o = kmalloc((len + WOW_ENV_ROOM) * 2);
    if (!o) return len;
    size_t n = 0;
    for (const wchar *e = env; *e; ) {                      /* the others */
        size_t l = 0;
        int ours = 0;
        while (e[l]) l++;
        for (unsigned i = 0; i < 4 && !ours; i++) {
            const char *nm = var[i].name;
            size_t k = 0;
            while (nm[k] && tolower_((char)(e[k] < 128 ? e[k] : 1)) == tolower_(nm[k])) k++;
            ours = !nm[k] && e[k] == '=' && (var[i].v32 || env_find(env, to32 ? var[i].from32 : var[i].from64));
        }
        if (!ours) { memcpy(o + n, e, (l + 1) * 2); n += l + 1; }
        e += l + 1;
    }
    for (unsigned i = 0; i < 4; i++) {
        const char *from = to32 ? var[i].from32 : var[i].from64, *text = to32 ? var[i].v32 : var[i].v64;
        const wchar *v = from ? env_find(env, from) : NULL;
        if (!v && !text) continue;
        size_t l = 0;
        if (v) while (v[l]) l++; else l = strlen(text);
        if (n + strlen(var[i].name) + l + 3 > len + WOW_ENV_ROOM) break;
        for (const char *q = var[i].name; *q; q++) o[n++] = (u8)*q;
        o[n++] = '=';
        for (size_t k = 0; k < l; k++) o[n++] = v ? v[k] : (u8)text[k];
        o[n++] = 0;
    }
    if (!n) o[n++] = 0;
    o[n++] = 0;
    memcpy(env, o, n * 2);
    kfree(o);
    return n;
}

static int wow_init(void) { return ksyscall_register(KIO_WOW_RAW, sys_raw_folders); }
static driver_t wow_driver = { "wow64", wow_init, NULL };
KAPI_DRIVER(wow_driver);
