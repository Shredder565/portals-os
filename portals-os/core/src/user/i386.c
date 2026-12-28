/*
 * i386.c - what portals.dll does differently for 32-bit programs (nothing of
 * it is in the 64-bit one):
 *
 *   - structured exception handling: 32-bit code has no unwind tables. Every
 *     function that wants to hear of exceptions puts a registration (the next
 *     one, a handler) on its stack and into the chain at fs:[0]. The dispatcher
 *     asks one after the other; RtlUnwind tells those below the one that took it;
 *   - _except_handler3 and _except_handler4_common, the handlers Microsoft's compiler
 *     names for __try, and _setjmp3 / longjmp, which know about them;
 *   - the helpers that compilers call for 64-bit numbers and floating point
 *     (sys32.S), under the names of ntdll and the C runtime;
 *   - system calls that return addresses.
 */
#ifdef __i386__
#define CRT_SOURCE
#include "user.h"
#include "../kio_abi.h"

/* ---- system calls ------------------------------------------------------------- */
u64 sys_vm_query(u64 addr, void *mbi)
{
    u64 r = KCALLNR(SYS_VM_QUERY, addr, mbi);
    if (r != ~0ull) for (int i = 0; i < 2; i++) ((u64 *)mbi)[i] = ((u32 *)mbi)[2 * i];              /* BaseAddress, AllocationBase */
    return r;
}
u64 sys_map_image(const char *path, u64 *out2, u64 any_kind)
{
    u64 r = KCALLNR(SYS_MAP_IMAGE, path, out2, any_kind);
    out2[0] = (u32)out2[0];
    return r;
}

/* Continue at ctx: the kernel loads all registers at once. */
void STDCALL RtlRestoreContext(CONTEXT_ *ctx, EXCEPTION_RECORD_ *rec)
{
    (void)rec;
    KCALLNR(KIO_CONTEXT, (khandle)-2, 1 | 2, ctx);
    sys_exit_process(0xC0000005);                         /* (a bad address) */
}

/* ---- the chain of handlers ------------------------------------------------------ */
typedef struct reg { struct reg *next; void *handler; } reg;
#define CHAIN_END ((reg *)-1)
static inline reg *chain(void) { reg *r; __asm__ volatile("movl %%fs:0, %0" : "=r"(r)); return r; }
static inline void set_chain(reg *r) { __asm__ volatile("movl %0, %%fs:0" : : "r"(r) : "memory"); }
enum { D_CONTINUE_EXECUTION, D_CONTINUE_SEARCH, D_NESTED, D_COLLIDED };
#define F_UNWIND (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)
int exc_call_handler(EXCEPTION_RECORD_ *rec, reg *frame, CONTEXT_ *ctx, reg **disp, void *handler, void *guard);    /* sys32.S */
u32 call_with_ebp(const void *fn, void *ebp);
void jump_with_ebp(const void *fn, void *ebp, void *esp) __attribute__((noreturn));
void unhandled(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx);
int  dispatch_exception(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx);
void ldr_trace_fault(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx);
extern int ldr_tracing;                                    /* PORTALS_TRACE (ldr.c) */

static int frame_ok(const reg *r)
{
    u8 *t = teb();
    return !((uptr)r & 3) && (uptr)r >= TEB_DEALLOC(t) && (uptr)r + sizeof *r <= TEB_STACK_BASE(t) && (uptr)r->handler >= 0x10000 &&
           !((uptr)r->handler >= TEB_DEALLOC(t) && (uptr)r->handler < TEB_STACK_BASE(t));       /* (a handler on the stack is somebody's attack) */
}

/* The registration exc_call_handler makes while a handler runs: frame[2] is the one being served. */
static int guard_exception(EXCEPTION_RECORD_ *rec, reg *me, CONTEXT_ *ctx, reg **disp)
{
    (void)ctx;
    if (rec->ExceptionFlags & F_UNWIND) return D_CONTINUE_SEARCH;
    *disp = ((reg **)me)[2];
    return D_NESTED;
}
static int guard_unwind(EXCEPTION_RECORD_ *rec, reg *me, CONTEXT_ *ctx, reg **disp)
{
    (void)ctx;
    if (!(rec->ExceptionFlags & F_UNWIND)) return D_CONTINUE_SEARCH;
    *disp = ((reg **)me)[2];
    return D_COLLIDED;
}

static void __attribute__((noreturn)) bad_exception(u32 code, EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    EXCEPTION_RECORD_ r;
    memset(&r, 0, sizeof r);
    r.ExceptionCode = code; r.ExceptionFlags = EXCEPTION_NONCONTINUABLE; r.ExceptionRecord = rec;
    r.ExceptionAddress = ctx->Eip;
    sys_fatal(&r, ctx);
}

/* First pass: 1 = a handler wants to go on where it happened. A handler that takes the exception does not return. */
int dispatch_frames(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx)
{
    reg *nested = NULL, *disp;
    int guard = 0;
    if (ldr_tracing && rec->ExceptionCode != 0xE06D7363u) ldr_trace_fault(rec, ctx);
    for (reg *f = chain(); f != CHAIN_END; f = f->next) {
        if (!frame_ok(f) || ++guard > 100000) { rec->ExceptionFlags |= EXCEPTION_STACK_INVALID; break; }
        disp = NULL;
        int r = exc_call_handler(rec, f, ctx, &disp, f->handler, guard_exception);
        if (f == nested) { nested = NULL; rec->ExceptionFlags &= ~EXCEPTION_NESTED_CALL; }
        if (r == D_CONTINUE_EXECUTION) {
            if (rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE) bad_exception(STATUS_NONCONTINUABLE_EXCEPTION, rec, ctx);
            return 1;
        }
        if (r == D_NESTED) { rec->ExceptionFlags |= EXCEPTION_NESTED_CALL; if (disp > nested) nested = disp; }
        else if (r != D_CONTINUE_SEARCH) bad_exception(STATUS_INVALID_DISPOSITION, rec, ctx);
    }
    return 0;
}

/* Second pass: every handler below `end` (NULL: all) hears of it and leaves the chain. Returns to its caller (the target
 * address is always the next instruction in 32-bit code), with retval in eax. */
u32 STDCALL RtlUnwind(void *end, void *target, EXCEPTION_RECORD_ *rec, void *retval)
{
    (void)target;
    EXCEPTION_RECORD_ mine;
    CONTEXT_ ctx;
    RtlCaptureContext(&ctx);
    if (!rec) {
        memset(&mine, 0, sizeof mine);
        mine.ExceptionCode = STATUS_UNWIND;
        mine.ExceptionAddress = (u32)__builtin_return_address(0);
        rec = &mine;
    }
    rec->ExceptionFlags |= EXCEPTION_UNWINDING | (end ? 0 : EXCEPTION_EXIT_UNWIND);
    reg *f = chain();
    while (f != CHAIN_END && f != end) {
        if (end && (void *)f > end) bad_exception(STATUS_INVALID_UNWIND_TARGET, rec, &ctx);
        if (!frame_ok(f)) bad_exception(0xC0000028u, rec, &ctx);                                 /* STATUS_BAD_STACK */
        reg *disp = NULL;
        int r = exc_call_handler(rec, f, &ctx, &disp, f->handler, guard_unwind);
        if (r == D_COLLIDED) f = disp;
        else if (r != D_CONTINUE_SEARCH) bad_exception(STATUS_INVALID_DISPOSITION, rec, &ctx);
        f = f->next;
        set_chain(f);
    }
    return (u32)retval;
}

/* RaiseException and RtlRaiseException (sys32.S) come here with a context that goes on behind the call. */
void raise_record32(CONTEXT_ *ctx, EXCEPTION_RECORD_ **args)
{
    EXCEPTION_RECORD_ *rec = args[0];
    rec->ExceptionAddress = ctx->Eip;
    if (dispatch_exception(rec, ctx)) RtlRestoreContext(ctx, rec);
    unhandled(rec, ctx);
}
void raise_exception32(CONTEXT_ *ctx, const u32 *a)                 /* a: code, flags, n, arguments */
{
    EXCEPTION_RECORD_ rec, *r = &rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = a[0];
    rec.ExceptionFlags = a[1] & EXCEPTION_NONCONTINUABLE;
    u32 n = a[2] > 15 ? 15 : a[2];
    const u32 *p = (const u32 *)a[3];
    rec.NumberParameters = p ? n : 0;
    for (u32 i = 0; p && i < n; i++) rec.ExceptionInformation[i] = p[i];
    raise_record32(ctx, &r);
}

/* ---- __try / __except / __finally of Microsoft's compiler ----------------------------- */
typedef struct { s32 enclosing; const void *filter, *handler; } scope;
typedef struct { reg r; uptr table; s32 level; } seh_frame;         /* ebp of the function is right behind it; before it: esp, EXCEPTION_POINTERS * */
#define EBP_OF(f) ((void *)((f) + 1))
#define XPOINTERS(f) (((void **)(f))[-1])

static void local_unwind(seh_frame *f, const scope *t, s32 stop, s32 none)
{
    while (f->level != none && (stop == none || f->level > stop)) {
        const scope *s = &t[f->level];
        f->level = s->enclosing;
        if (!s->filter) call_with_ebp(s->handler, EBP_OF(f));       /* a __finally block */
    }
}
static int except_handler(EXCEPTION_RECORD_ *rec, seh_frame *f, CONTEXT_ *ctx, const scope *t, s32 none)
{
    if (rec->ExceptionFlags & F_UNWIND) { local_unwind(f, t, none, none); return D_CONTINUE_SEARCH; }
    struct { EXCEPTION_RECORD_ *r; CONTEXT_ *c; } ep = { rec, ctx };
    XPOINTERS(f) = &ep;
    for (s32 l = f->level; l != none; l = t[l].enclosing) {
        if (!t[l].filter) continue;
        s32 r = (s32)call_with_ebp(t[l].filter, EBP_OF(f));
        if (r < 0) return D_CONTINUE_EXECUTION;
        if (!r) continue;
        RtlUnwind(f, NULL, rec, NULL);
        local_unwind(f, t, l, none);
        f->level = t[l].enclosing;
        jump_with_ebp(t[l].handler, EBP_OF(f), NULL);               /* it takes its esp from the frame */
    }
    return D_CONTINUE_SEARCH;
}
static int CRTAPI crt__except_handler3(EXCEPTION_RECORD_ *rec, seh_frame *f, CONTEXT_ *ctx, void *disp)
{
    (void)disp;
    return except_handler(rec, f, ctx, (const scope *)f->table, -1);
}
/* The table is xored with the program's security cookie; in front of it is where the function keeps its own checks. */
u32 call_thiscall(const void *fn, void *this_, uptr arg, int n);     /* sys32.S */
typedef struct { s32 gs_off, gs_xor, eh_off, eh_xor; } eh4_head;
static int CRTAPI crt__except_handler4_common(const u32 *cookie, const void *check, EXCEPTION_RECORD_ *rec, seh_frame *f, CONTEXT_ *ctx, void *disp)
{
    (void)disp;
    const eh4_head *h = (const eh4_head *)(f->table ^ *cookie);
    u8 *ebp = EBP_OF(f);
    if (h->gs_off != -2) call_thiscall(check, (void *)(*(u32 *)(ebp + h->gs_off) ^ (u32)(ebp + h->gs_xor)), 0, 0);
    call_thiscall(check, (void *)(*(u32 *)(ebp + h->eh_off) ^ (u32)(ebp + h->eh_xor)), 0, 0);
    return except_handler(rec, f, ctx, (const scope *)(h + 1), -2);
}
static void CRTAPI crt__global_unwind2(void *f) { RtlUnwind(f, NULL, NULL, NULL); }
static void CRTAPI crt__local_unwind2(seh_frame *f, s32 stop) { local_unwind(f, (const scope *)f->table, stop, -1); }
static void CRTAPI crt__local_unwind4(const u32 *cookie, seh_frame *f, s32 stop) { local_unwind(f, (const scope *)((f->table ^ *cookie) + sizeof(eh4_head)), stop, -2); }
static int CRTAPI crt__abnormal_termination(void) { return 0; }

/* ---- longjmp ------------------------------------------------------------------------------ */
int CRTAPI crt__setjmp3(u32 *buf, int count, ...);                   /* sys32.S */
void jump_buf(const u32 *buf, int v) __attribute__((noreturn));
static void CRTAPI crt_longjmp(u32 *b, int v)
{
    reg *to = (reg *)b[6];
    if (to && chain() != to) RtlUnwind(to == CHAIN_END ? NULL : to, NULL, NULL, NULL);
    if (to && to != CHAIN_END) {
        if (b[8] == 0x56433230 && b[9]) ((void (STDCALL *)(u32 *))b[9])(b);      /* the function's own way (_seh_longjmp_unwind) */
        else crt__local_unwind2((seh_frame *)to, (s32)b[7]);
    }
    if (to) set_chain(to);
    jump_buf(b, v ? v : 1);
}
static void STDCALL crt__seh_longjmp_unwind(u32 *b) { crt__local_unwind2((seh_frame *)b[6], (s32)b[7]); }
static void STDCALL crt__seh_longjmp_unwind4(u32 *b) { crt__local_unwind4((const u32 *)b[10], (seh_frame *)b[6], (s32)b[7]); }

/* ---- stubs for functions that ignore their arguments ---------------------------------------------
 * stubs32.inc: S(name, bytes the caller pushes, bytes our function takes). tests/wow64/abi.py --stubs writes it. */
#define S(n, need, have) __asm__(".text\n_stub_" #n ":\n" \
    " .set i, " #have " / 4\n .rept " #have " / 4\n .set i, i - 1\n .if i * 4 < " #need "\n push " #have "(%esp)\n .else\n push $0\n .endif\n .endr\n" \
    " call *_stubto_" #n "\n ret $" #need "\n .bss\n .balign 4\n_stubto_" #n ": .long 0\n .text");
#include "stubs32.inc"
#undef S
#define S(n, need, have) extern void *stubto_##n; void stub_##n(void);
#include "stubs32.inc"
#undef S
#define S(n, need, have) { #n, (void *)stub_##n, &stubto_##n },
static const struct { const char *name; void *code, **to; } stubs[] = {
#include "stubs32.inc"
    { NULL, NULL, NULL }
};
#undef S
void *export_addr(const export_t *e)
{
    int lo = 0, hi = (int)(sizeof stubs / sizeof stubs[0]) - 1;     /* sorted */
    while (lo < hi) {
        const int m = (lo + hi) / 2, c = strcmp(e->name, stubs[m].name);
        if (!c) { *stubs[m].to = e->addr; return stubs[m].code; }
        if (c < 0) hi = m; else lo = m + 1;
    }
    return e->addr;
}

/* ---- exports -------------------------------------------------------------------------------- */
#define A(n) void n(void)
A(ll_mul); A(ll_div); A(ll_udiv); A(ll_rem); A(ll_urem); A(ll_dvrm); A(ll_udvrm); A(ll_shl); A(ll_shr); A(ll_sar); A(crt__ftol); A(probe_stack);
A(ci_acos); A(ci_asin); A(ci_atan); A(ci_atan2); A(ci_cos); A(ci_cosh); A(ci_exp); A(ci_fmod); A(ci_log); A(ci_log10); A(ci_pow);
A(ci_sin); A(ci_sinh); A(ci_sqrt); A(ci_tan); A(ci_tanh);
#define X(n, f) { n, (void *)f }
#define C(f) { #f, (void *)crt_##f }
static const export_t nt32_exports[] = {
    X("_allmul", ll_mul), X("_alldiv", ll_div), X("_aulldiv", ll_udiv), X("_allrem", ll_rem), X("_aullrem", ll_urem), X("_alldvrm", ll_dvrm),
    X("_aulldvrm", ll_udvrm), X("_allshl", ll_shl), X("_allshr", ll_sar), X("_aullshr", ll_shr), X("_ftol", crt__ftol), X("_chkstk", probe_stack),
    X("_alloca_probe", probe_stack), C(_except_handler4_common), C(_global_unwind2), C(_local_unwind4),
    { NULL, NULL }
};
static const export_t crt32_exports[] = {
    C(_except_handler3), C(_except_handler4_common), C(_global_unwind2), C(_local_unwind2), C(_local_unwind4), C(_abnormal_termination),
    C(_setjmp3), C(longjmp), C(_seh_longjmp_unwind), C(_seh_longjmp_unwind4), X("_ftol", crt__ftol), X("_ftol2", crt__ftol), X("_ftol2_sse", crt__ftol), X("_chkstk", probe_stack),
    X("_CIacos", ci_acos), X("_CIasin", ci_asin), X("_CIatan", ci_atan), X("_CIatan2", ci_atan2), X("_CIcos", ci_cos), X("_CIcosh", ci_cosh),
    X("_CIexp", ci_exp), X("_CIfmod", ci_fmod), X("_CIlog", ci_log), X("_CIlog10", ci_log10), X("_CIpow", ci_pow), X("_CIsin", ci_sin),
    X("_CIsinh", ci_sinh), X("_CIsqrt", ci_sqrt), X("_CItan", ci_tan), X("_CItanh", ci_tanh),
    { NULL, NULL }
};
USER_DLL(nt32, "ntdll.dll", nt32_exports);
USER_DLL(crt32m, "msvcrt.dll", crt32_exports);
USER_DLL(crt32u, "ucrtbase.dll", crt32_exports);
USER_DLL(crt32v, "vcruntime140.dll", crt32_exports);
#endif
