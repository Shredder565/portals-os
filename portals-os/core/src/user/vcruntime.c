/*
 * vcruntime.c - Portals' own vcruntime140.dll and vcruntime140_1.dll: C++
 * exceptions of programs compiled with Microsoft's compiler (throw, catch, the
 * destructors on the way), dynamic_cast and typeid, and the few helpers around them.
 *
 * Programs that bring Microsoft's redistributable DLLs in their folder use
 * those (ldr.c looks there first); this one is for the others.
 *
 * How a throw works on x64: _CxxThrowException raises exception 0xE06D7363
 * with the object and its ThrowInfo. Every function with try blocks or
 * destructors names __CxxFrameHandler3 (tables of plain structures) or
 * __CxxFrameHandler4 (the same tables, packed) in its unwind information. The
 * handler maps the instruction pointer to a state number; a try block covers a
 * range of states, and the unwind map says which destructor brings a state
 * to the one before it. In the first pass the handler looks for a catch block that
 * matches the type; then it unwinds the stack to its own frame with
 * STATUS_UNWIND_CONSOLIDATE (sys.S, consolidate_frames), which calls
 * run_catch() here: the catch block is a small function of its own that
 * returns the address where the function goes on.
 */
#include "user.h"

typedef struct { u32 begin, end, unwind; } rt_func;
typedef struct { u64 ControlPc, ImageBase; rt_func *FunctionEntry; u64 EstablisherFrame, TargetIp; CONTEXT_ *ContextRecord;
                 void *LanguageHandler; void *HandlerData; void *HistoryTable; u32 ScopeIndex, Fill0; } dispatch_ctx;
void WINAPI RtlUnwindEx(u64 end_frame, u64 target_ip, EXCEPTION_RECORD_ *rec, u64 retval, CONTEXT_ *context, void *table);
extern int ldr_tracing;                                    /* PORTALS_TRACE (ldr.c) */
u64 cxx_call_catch(u64 handler, u64 frame, void *rec);                        /* sys.S */

#define CXX_CODE 0xE06D7363u
#define CONSOLIDATE 0x80000029u
#define F_UNWINDING 2
#define F_EXIT 4
#define F_TARGET 0x20
#define CONTINUE_SEARCH 1

/* what a throw expression says about its object (image relative addresses) */
typedef struct { u32 attributes; s32 unwind, compat, types; } throw_info;
typedef struct { u32 props; s32 type; s32 mdisp, pdisp, vdisp; s32 size; s32 copy; } catchable;
typedef struct { const void *vftable; char *undecorated; char name[1]; } type_desc;
#define CT_SIMPLE 1
#define CT_REFONLY 2
#define CT_VBASE 4
#define HT_CONST 1
#define HT_VOLATILE 2
#define HT_UNALIGNED 4
#define HT_REF 8

/* one catch block that is running (on the stack of run_catch), innermost first */
typedef struct catch_rec { struct catch_rec *prev; u64 frame; int low, high, catch_high; EXCEPTION_RECORD_ rec; CONTEXT_ *ctx; EXCEPTION_RECORD_ *cur; } catch_rec;
typedef struct { catch_rec *top; u64 left_frame; int left_low, left_high, left_chigh; int throwing; void *translator; EXCEPTION_RECORD_ *cur; CONTEXT_ *cur_ctx; } eh_thread;
#define EHT ((eh_thread *)(teb() + 0x1980))                                    /* a free place in our TEB */
_Static_assert(sizeof(eh_thread) <= 0x80, "eh_thread");

static void WINAPI cxx_terminate(void) __attribute__((noreturn));
static void WINAPI cxx_terminate(void)
{
    void (WINAPI *t)(void) = (void (WINAPI *)(void))find_export(find_dll("ucrtbase.dll"), "terminate");
    if (t) t();
    sys_exit_process(3);
}

/* ==== the tables, in one form ================================================= */
typedef struct { int low, high, catch_high, n; const u8 *handlers; } try_block;
typedef struct { u32 adj; s32 type; u32 obj; u32 code; u32 frame; int n_cont; u64 cont[2]; } catch_type;
typedef struct {
    int v4;
    u64 base;
    int max_state, n_try, n_ip, flags;                     /* flags: 1 /EHs, 4 noexcept */
    const u8 *unwind, *trys, *ips;
    u32 frame_disp;                                        /* FH4 funclets */
    u32 func;                                              /* start of the function (part) the ips are relative to (FH4) */
} fn_info;

static u32 rd_u(const u8 **pp)                             /* FH4: 1 to 5 bytes, the length in the low bits */
{
    const u8 *p = *pp;
    u32 b = p[0];
    if (!(b & 1)) { *pp = p + 1; return b >> 1; }
    if (!(b & 2)) { *pp = p + 2; return (b | (u32)p[1] << 8) >> 2; }
    if (!(b & 4)) { *pp = p + 3; return (b | (u32)p[1] << 8 | (u32)p[2] << 16) >> 3; }
    if (!(b & 8)) { *pp = p + 4; return (b | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24) >> 4; }
    *pp = p + 5;
    u32 v;
    memcpy(&v, p + 1, 4);
    return v;
}
static s32 rd_i(const u8 **pp) { s32 v; memcpy(&v, *pp, 4); *pp += 4; return v; }

static int load3(fn_info *f, const dispatch_ctx *d)
{
    const u32 *i = (const u32 *)(d->ImageBase + *(const u32 *)d->HandlerData);
    u32 magic = i[0] & 0x1FFFFFFF;
    if (magic < 0x19930520 || magic > 0x19930522) return 0;
    memset(f, 0, sizeof *f);
    f->base = d->ImageBase;
    f->max_state = (int)i[1]; f->unwind = (const u8 *)(f->base + i[2]);
    f->n_try = (int)i[3]; f->trys = (const u8 *)(f->base + i[4]);
    f->n_ip = (int)i[5]; f->ips = (const u8 *)(f->base + i[6]);
    if (magic >= 0x19930522) f->flags = (int)i[9];
    return 1;
}
static int load4(fn_info *f, const dispatch_ctx *d)
{
    const u8 *p = (const u8 *)(d->ImageBase + *(const u32 *)d->HandlerData);
    memset(f, 0, sizeof *f);
    f->v4 = 1;
    f->base = d->ImageBase;
    f->func = d->FunctionEntry->begin;
    u8 h = *p++;                                           /* 1 catch, 2 separated, 4 BBT, 8 unwind map, 0x10 try map, 0x20 EHs, 0x40 noexcept */
    if (h & 4) rd_u(&p);
    if (h & 8) { f->unwind = (const u8 *)(f->base + (u32)rd_i(&p)); f->max_state = (int)rd_u(&f->unwind); }
    if (h & 16) { f->trys = (const u8 *)(f->base + (u32)rd_i(&p)); f->n_try = (int)rd_u(&f->trys); }
    u32 ip = (u32)rd_i(&p);
    if (h & 2) {                                           /* parts of the function apart from each other: a table of (start, map) */
        const u8 *s = (const u8 *)(f->base + ip);
        u32 n = rd_u(&s);
        ip = 0;
        for (u32 i = 0; i < n; i++) { u32 at = (u32)rd_i(&s), m = (u32)rd_i(&s); if (at == f->func) { ip = m; break; } }
    }
    if (ip) { f->ips = (const u8 *)(f->base + ip); f->n_ip = (int)rd_u(&f->ips); }
    if (h & 1) f->frame_disp = rd_u(&p);
    f->flags = (h & 0x20 ? 1 : 0) | (h & 0x40 ? 4 : 0);
    return 1;
}
static int state_of(const fn_info *f, u64 pc)
{
    u32 rva = (u32)(pc - f->base);
    int st = -1;
    if (f->v4) {
        const u8 *p = f->ips;
        u32 at = f->func;
        for (int i = 0; i < f->n_ip; i++) { at += rd_u(&p); int s = (int)rd_u(&p) - 1; if (rva < at) break; st = s; }
    } else {
        const s32 *t = (const s32 *)f->ips;
        int lo = 0, hi = f->n_ip;
        while (lo < hi) { int m = (lo + hi) / 2; if ((u32)t[m * 2] <= rva) lo = m + 1; else hi = m; }
        if (lo) st = t[lo * 2 - 1];
    }
    return st;
}
/* the action that ends state s, and the state after it */
typedef struct { int to; int type; u32 action, obj; } uw_entry;                /* type: 0 none, 1 destructor(object), 2 destructor(*object), 3 function(frame) */
static uw_entry unwind_of(const fn_info *f, int s)
{
    uw_entry e = { -1, 0, 0, 0 };
    if (s < 0 || s >= f->max_state) return e;
    if (!f->v4) { const s32 *u = (const s32 *)f->unwind + s * 2; e.to = u[0]; e.action = (u32)u[1]; e.type = u[1] ? 3 : 0; return e; }
    const u8 *p = f->unwind, *start = p;
    u32 back = 0;
    for (int i = 0; i <= s; i++) {
        start = p;
        u32 v = rd_u(&p);
        e.type = (int)(v & 3); back = v >> 2;
        e.action = e.type ? (u32)rd_i(&p) : 0;
        e.obj = e.type == 1 || e.type == 2 ? rd_u(&p) : 0;
    }
    if (!back || start - f->unwind < (s64)back) return e;  /* to -1 */
    const u8 *want = start - back, *q = f->unwind;
    for (int i = 0; i < s; i++) {
        if (q == want) { e.to = i; break; }
        u32 v = rd_u(&q);
        if (v & 3) rd_i(&q);
        if ((v & 3) == 1 || (v & 3) == 2) rd_u(&q);
    }
    return e;
}
static const u8 *next_try(const fn_info *f, const u8 *p, try_block *t)
{
    if (f->v4) {
        t->low = (int)rd_u(&p); t->high = (int)rd_u(&p); t->catch_high = (int)rd_u(&p);
        t->handlers = (const u8 *)(f->base + (u32)rd_i(&p));
        t->n = (int)rd_u(&t->handlers);
        return p;
    }
    const s32 *i = (const s32 *)p;
    t->low = i[0]; t->high = i[1]; t->catch_high = i[2]; t->n = i[3]; t->handlers = (const u8 *)(f->base + (u32)i[4]);
    return p + 20;
}
static const u8 *next_catch(const fn_info *f, const u8 *p, catch_type *c)
{
    memset(c, 0, sizeof *c);
    if (f->v4) {
        u8 h = *p++;                                       /* 1 adjectives, 2 type, 4 object, 8 continuations are RVAs, 0x30 how many */
        if (h & 1) c->adj = rd_u(&p);
        if (h & 2) c->type = rd_i(&p);
        if (h & 4) c->obj = rd_u(&p);
        c->code = (u32)rd_i(&p);
        c->n_cont = (h >> 4) & 3;
        for (int i = 0; i < c->n_cont && i < 2; i++) c->cont[i] = f->base + (h & 8 ? (u32)rd_i(&p) : f->func + rd_u(&p));
        return p;
    }
    const u32 *i = (const u32 *)p;
    c->adj = i[0]; c->type = (s32)i[1]; c->obj = i[2]; c->code = i[3]; c->frame = i[4];
    return p + 20;
}

/* ==== destructors ============================================================== */
static void unwind_to(const fn_info *f, u64 frame, int s, int target)
{
    while (s >= 0 && s > target) {
        uw_entry e = unwind_of(f, s);
        s = e.to;
        u64 fn = f->base + e.action;
        if (e.type == 3) ((void (WINAPI *)(u64, u64))fn)(0, frame);
        else if (e.type == 1) ((void (WINAPI *)(u64))fn)(frame + e.obj);
        else if (e.type == 2) ((void (WINAPI *)(u64))fn)(*(u64 *)(frame + e.obj));
    }
}
static void destroy_object(const EXCEPTION_RECORD_ *r)     /* a caught object, at the end of its catch block */
{
    if (r->ExceptionCode != CXX_CODE || !r->ExceptionInformation[1]) return;
    for (catch_rec *c = EHT->top; c; c = c->prev) if (c->rec.ExceptionCode == CXX_CODE && c->rec.ExceptionInformation[1] == r->ExceptionInformation[1]) return;     /* rethrown: an outer block still has it */
    const throw_info *ti = (const throw_info *)r->ExceptionInformation[2];
    if (ti && ti->unwind) ((void (WINAPI *)(u64))(r->ExceptionInformation[3] + (u32)ti->unwind))(r->ExceptionInformation[1]);
}

/* ==== catching ================================================================= */
static u64 adjust(u64 obj, const catchable *c)
{
    u64 r = obj + (s64)c->mdisp;
    if (c->pdisp >= 0) r += (u64)c->pdisp + (u64)(s64)*(s32 *)(*(u64 *)(obj + (u64)c->pdisp) + (u64)c->vdisp);
    return r;
}
static const catchable *match(const fn_info *f, const catch_type *ct, const EXCEPTION_RECORD_ *r)
{
    const throw_info *ti = (const throw_info *)r->ExceptionInformation[2];
    u64 tb = r->ExceptionInformation[3];
    const type_desc *want = (const type_desc *)(f->base + (u32)ct->type);
    if (((ti->attributes & 1) && !(ct->adj & HT_CONST)) || ((ti->attributes & 2) && !(ct->adj & HT_VOLATILE)) || ((ti->attributes & 4) && !(ct->adj & HT_UNALIGNED))) return NULL;
    const s32 *arr = (const s32 *)(tb + (u32)ti->types);
    for (s32 i = 0; i < arr[0]; i++) {
        const catchable *c = (const catchable *)(tb + (u32)arr[1 + i]);
        const type_desc *have = (const type_desc *)(tb + (u32)c->type);
        if (have != want && strcmp(have->name, want->name)) continue;
        if ((c->props & CT_REFONLY) && !(ct->adj & HT_REF)) continue;
        return c;
    }
    return NULL;
}
static void build_object(const catch_type *ct, const catchable *c, const EXCEPTION_RECORD_ *r, u64 frame)
{
    u64 obj = r->ExceptionInformation[1], dst = frame + ct->obj;
    if (!ct->obj || !c) return;
    if (ct->adj & HT_REF) *(u64 *)dst = adjust(obj, c);
    else if (c->props & CT_SIMPLE) {
        memmove((void *)dst, (void *)obj, (size_t)c->size);
        if (c->size == 8 && *(u64 *)dst) *(u64 *)dst = adjust(*(u64 *)dst, c);
    } else if (!c->copy) memmove((void *)dst, (void *)adjust(obj, c), (size_t)c->size);
    else {
        u64 fn = r->ExceptionInformation[3] + (u32)c->copy;
        if (c->props & CT_VBASE) ((void (WINAPI *)(u64, u64, int))fn)(dst, adjust(obj, c), 1);
        else ((void (WINAPI *)(u64, u64))fn)(dst, adjust(obj, c));
    }
}

typedef struct { EXCEPTION_RECORD_ rec; CONTEXT_ *ctx; u64 frame; int low, high, catch_high; u64 code; int n_cont; u64 cont[2]; } found;

/* consolidate_frames calls this once the stack is unwound to the function: run the catch block */
static u64 WINAPI run_catch(EXCEPTION_RECORD_ *r)
{
    found *f = (found *)r->ExceptionInformation[1];
    eh_thread *t = EHT;
    catch_rec c;
    memset(&c, 0, sizeof c);
    c.prev = t->top; c.frame = f->frame; c.low = f->low; c.high = f->high; c.catch_high = f->catch_high;
    c.rec = f->rec; c.ctx = f->ctx;
    t->top = &c;
    t->left_frame = 0;
    if (t->throwing > 0 && f->rec.ExceptionCode == CXX_CODE) t->throwing--;
    t->cur = &c.rec; t->cur_ctx = c.ctx;
    u64 to = cxx_call_catch(f->code, f->frame, &c);
    t->top = c.prev;
    t->cur = c.prev ? &c.prev->rec : NULL; t->cur_ctx = c.prev ? c.prev->ctx : NULL;
    destroy_object(&c.rec);
    if (f->n_cont && to < 2) to = f->cont[to];             /* FH4: the block returns which of its continuations it means */
    return to;
}
/* the exception handler of cxx_call_catch: an exception leaves a catch block */
int WINAPI cxx_catch_left(EXCEPTION_RECORD_ *rec, u64 frame, CONTEXT_ *ctx, dispatch_ctx *d)
{
    (void)ctx; (void)d;
    if (!(rec->ExceptionFlags & (F_UNWINDING | F_EXIT))) return CONTINUE_SEARCH;
    catch_rec *c = *(catch_rec **)(frame + 0x28);
    eh_thread *t = EHT;
    t->top = c->prev;
    t->left_frame = c->frame; t->left_low = c->low; t->left_high = c->high; t->left_chigh = c->catch_high;
    t->cur = c->prev ? &c->prev->rec : NULL; t->cur_ctx = c->prev ? c->prev->ctx : NULL;
    u64 flying = 0;
    if (rec->ExceptionCode == CXX_CODE) flying = rec->ExceptionInformation[1];
    else if (rec->ExceptionCode == CONSOLIDATE && rec->ExceptionInformation[0] == (u64)run_catch) flying = ((found *)rec->ExceptionInformation[1])->rec.ExceptionInformation[1];
    if (flying != c->rec.ExceptionInformation[1]) destroy_object(&c->rec);
    return CONTINUE_SEARCH;
}

static int frame_handler(EXCEPTION_RECORD_ *rec, u64 est, CONTEXT_ *ctx, dispatch_ctx *d, fn_info *f)
{
    eh_thread *t = EHT;
    u64 frame = est;                                       /* the function's own frame; for a catch block, that of the function it belongs to */
    try_block own, tb;
    int funclet = 0;
    const u8 *p = f->trys;
    own.low = own.high = own.catch_high = -1;
    for (int i = 0; i < f->n_try && !funclet; i++) {
        p = next_try(f, p, &tb);
        const u8 *q = tb.handlers;
        for (int k = 0; k < tb.n; k++) {
            catch_type c;
            q = next_catch(f, q, &c);
            if (c.code == d->FunctionEntry->begin) { funclet = 1; own = tb; frame = *(u64 *)(est + (f->v4 ? f->frame_disp : c.frame)); break; }
        }
    }
    /* a function whose catch block the exception came out of: it is still at the call in its try block, but the block is over */
    int inside = 0, low = 0, high = 0, chigh = 0;
    if (!funclet) {
        for (catch_rec *c = t->top; c; c = c->prev) if (c->frame == est) { inside = 1; low = c->low; high = c->high; chigh = c->catch_high; break; }
        if (!inside && t->left_frame == est) { inside = 1; low = t->left_low; high = t->left_high; chigh = t->left_chigh; }
    }
    (void)high;
    int st = state_of(f, d->ControlPc);

    if (rec->ExceptionFlags & (F_UNWINDING | F_EXIT)) {
        if (inside) { uw_entry e = unwind_of(f, low); st = e.to; t->left_frame = 0; }
        int target = funclet ? own.high : -1;
        if (rec->ExceptionFlags & F_TARGET) {
            if (rec->ExceptionCode == CONSOLIDATE && rec->NumberParameters >= 2 && rec->ExceptionInformation[0] == (u64)run_catch) target = ((found *)rec->ExceptionInformation[1])->low;
            else target = state_of(f, d->TargetIp);
        }
        unwind_to(f, frame, st, target);
        return CONTINUE_SEARCH;
    }

    if (!f->n_try && !(f->flags & 4)) return CONTINUE_SEARCH;
    EXCEPTION_RECORD_ cur = *rec;
    int cxx = rec->ExceptionCode == CXX_CODE && rec->NumberParameters >= 4 && rec->ExceptionInformation[0] >= 0x19930520 && rec->ExceptionInformation[0] <= 0x19930522;
    if (cxx && !rec->ExceptionInformation[2]) {            /* throw; - the exception that is being handled */
        if (!t->top) cxx_terminate();
        cur = t->top->rec;
        cxx = cur.ExceptionCode == CXX_CODE;
    }
    if (!cxx && cur.ExceptionCode == 0x80000003u) return CONTINUE_SEARCH;       /* a breakpoint */
    if (!cxx && t->translator && f->n_try && cur.ExceptionCode != CXX_CODE) {   /* _set_se_translator: it throws */
        struct { EXCEPTION_RECORD_ *r; CONTEXT_ *c; } ep = { rec, ctx };
        void (WINAPI *tr)(u32, void *) = (void (WINAPI *)(u32, void *))t->translator;
        tr(rec->ExceptionCode, &ep);
    }
    p = f->trys;
    for (int i = 0; i < f->n_try; i++) {
        p = next_try(f, p, &tb);
        if (inside ? !(tb.low <= low && tb.high >= chigh) : !(st >= tb.low && st <= tb.high)) continue;
        if (funclet && !(tb.low > own.high && tb.high <= own.catch_high)) continue;      /* blocks around the whole try are the function's own business */
        const u8 *q = tb.handlers;
        for (int k = 0; k < tb.n; k++) {
            catch_type c;
            q = next_catch(f, q, &c);
            const catchable *how = NULL;
            int any = !c.type || !((const type_desc *)(f->base + (u32)c.type))->name[0];
            if (any) { if (!cxx && ((f->flags & 1) || (c.adj & 0x40))) continue; }        /* catch (...) takes other exceptions only with /EHa */
            else if (!cxx || !(how = match(f, &c, &cur))) continue;
            if (ldr_tracing) kprintf("[trace] catch (%s) in the function at %llx: states %d..%d, now %d, code %x%s%s\n", any ? "..." : ((const type_desc *)(f->base + (u32)c.type))->name,
                                     f->base + d->FunctionEntry->begin, tb.low, tb.high, st, c.code, funclet ? ", in a catch block" : "", inside ? ", after a catch block" : "");
            if (how) build_object(&c, how, &cur, frame);
            found fd;
            memset(&fd, 0, sizeof fd);
            fd.rec = cur; fd.ctx = ctx; fd.frame = frame; fd.low = tb.low; fd.high = tb.high; fd.catch_high = tb.catch_high;
            fd.code = f->base + c.code; fd.n_cont = c.n_cont; fd.cont[0] = c.cont[0]; fd.cont[1] = c.cont[1];
            EXCEPTION_RECORD_ r;
            CONTEXT_ uc;
            memset(&r, 0, sizeof r);
            r.ExceptionCode = CONSOLIDATE; r.ExceptionFlags = 1; r.NumberParameters = 2;
            r.ExceptionInformation[0] = (u64)run_catch; r.ExceptionInformation[1] = (u64)&fd;
            RtlUnwindEx(est, d->ControlPc, &r, 0, &uc, d->HistoryTable);       /* does not return */
            return CONTINUE_SEARCH;
        }
    }
    if ((f->flags & 4) && cxx) cxx_terminate();            /* it would leave a noexcept function */
    return CONTINUE_SEARCH;
}
static int WINAPI __CxxFrameHandler3(EXCEPTION_RECORD_ *rec, u64 frame, CONTEXT_ *ctx, dispatch_ctx *d) { fn_info f; return load3(&f, d) ? frame_handler(rec, frame, ctx, d, &f) : CONTINUE_SEARCH; }
static int WINAPI __CxxFrameHandler4(EXCEPTION_RECORD_ *rec, u64 frame, CONTEXT_ *ctx, dispatch_ctx *d) { fn_info f; return load4(&f, d) ? frame_handler(rec, frame, ctx, d, &f) : CONTINUE_SEARCH; }

u64 ldr_image_of(u64 pc);
static void WINAPI _CxxThrowException(void *obj, throw_info *ti)
{
    u64 a[4] = { 0x19930520, (u64)obj, (u64)ti, ti ? ldr_image_of((u64)ti) : 0 };
    if (ldr_tracing) {
        const s32 *arr = ti ? (const s32 *)(a[3] + (u32)ti->types) : NULL;
        kprintf("[trace] throw %s from %p\n", arr ? ((const type_desc *)(a[3] + (u32)((const catchable *)(a[3] + (u32)arr[1]))->type))->name : "(again)", __builtin_return_address(0));
    }
    if (ti) EHT->throwing++;
    if (ti && (ti->attributes & 0x10)) a[0] = 0x01994000;
    if (!ti && !EHT->top) cxx_terminate();
    RaiseException(CXX_CODE, 1, 4, a);
}
static EXCEPTION_RECORD_ **WINAPI __current_exception(void) { return &EHT->cur; }
static CONTEXT_ **WINAPI __current_exception_context(void) { return &EHT->cur_ctx; }
static int *WINAPI __processing_throw(void) { return &EHT->throwing; }
static int WINAPI __uncaught_exceptions(void) { return EHT->throwing; }
static u8 WINAPI __uncaught_exception(void) { return EHT->throwing > 0; }
static void *WINAPI _set_se_translator(void *f) { void *o = EHT->translator; EHT->translator = f; return o; }
static void *WINAPI __AdjustPointer(void *p, const s32 *pmd) { catchable c = { 0, 0, pmd[0], pmd[1], pmd[2], 0, 0 }; return (void *)adjust((u64)p, &c); }
static void WINAPI __DestructExceptionObject(EXCEPTION_RECORD_ *r, u8 nothrow) { (void)nothrow; if (r) destroy_object(r); }
static int WINAPI _is_exception_typeof(const type_desc *t, void **ep)
{
    const EXCEPTION_RECORD_ *r = ep ? (const EXCEPTION_RECORD_ *)ep[0] : NULL;
    if (!t || !r || r->ExceptionCode != CXX_CODE || !r->ExceptionInformation[2]) return 0;
    u64 tb = r->ExceptionInformation[3];
    const s32 *arr = (const s32 *)(tb + (u32)((const throw_info *)r->ExceptionInformation[2])->types);
    for (s32 i = 0; i < arr[0]; i++) if (!strcmp(((const type_desc *)(tb + (u32)((const catchable *)(tb + (u32)arr[1 + i]))->type))->name, t->name)) return 1;
    return 0;
}

/* ==== std::exception, type_info ================================================= */
typedef struct { char *what; u8 own; } exc_data;
static void WINAPI __std_exception_copy(const exc_data *a, exc_data *b)
{
    if (a->own && a->what) { b->what = proc_alloc(strlen(a->what) + 1); if (b->what) strcpy(b->what, a->what); b->own = b->what != NULL; }
    else { b->what = a->what; b->own = 0; }
}
static void WINAPI __std_exception_destroy(exc_data *d) { if (d->own) proc_free(d->what); d->what = NULL; d->own = 0; }
typedef struct { char *undecorated; char decorated[1]; } ti_data;
static int WINAPI __std_type_info_compare(const ti_data *a, const ti_data *b) { return a == b ? 0 : strcmp(a->decorated + 1, b->decorated + 1); }
static u64 WINAPI __std_type_info_hash(const ti_data *a) { u64 h = 14695981039346656037ull; for (const char *p = a->decorated + 1; *p; p++) h = (h ^ (u8)*p) * 1099511628211ull; return h ^ h >> 32; }
/* ".?AVname@space@@" -> "class space::name"; basic types; other names stay as they are */
static void undecorate(const char *d, char *o, size_t n)
{
    static const char *const basic[] = { "C", "signed char", "D", "char", "E", "unsigned char", "F", "short", "G", "unsigned short", "H", "int", "I", "unsigned int",
        "J", "long", "K", "unsigned long", "M", "float", "N", "double", "O", "long double", "X", "void", "_N", "bool", "_J", "__int64", "_K", "unsigned __int64", "_W", "wchar_t", NULL };
    if (*d == '.') d++;
    for (int i = 0; basic[i]; i += 2) if (!strcmp(d, basic[i])) { fmt_snprintf(o, n, "%s", basic[i + 1]); return; }
    size_t l = strlen(d);
    int kind = d[0] == '?' && d[1] == 'A' ? d[2] : d[0] == 'P' && d[1] == 'E' && d[2] == 'A' ? 1 : 0;
    if (kind == 1) { char t[400]; undecorate(d + 3, t, sizeof t); if (strcmp(t, d + 3)) { fmt_snprintf(o, n, "%s * __ptr64", t); return; } }
    const char *pre = kind == 'V' ? "class " : kind == 'U' ? "struct " : kind == 'T' ? "union " : kind == 'W' && d[3] == '4' ? "enum " : NULL;
    const char *s = d + 3 + (kind == 'W');
    if (!pre || l < 6 || strcmp(d + l - 2, "@@") || strchr(s, '?') || strchr(s, '$')) { fmt_snprintf(o, n, "%s", d); return; }
    const char *part[32];
    int k = 0;
    for (const char *p = s; *p && *p != '@' && k < 32; ) { part[k++] = p; while (*p && *p != '@') p++; if (*p) p++; }
    size_t at = (size_t)fmt_snprintf(o, n, "%s", pre);
    while (k-- && at < n) { size_t w = 0; while (part[k][w] != '@') w++; at += (size_t)fmt_snprintf(o + at, n - at, "%.*s%s", (int)w, part[k], k ? "::" : ""); }
}
static const char *WINAPI __std_type_info_name(ti_data *d, void *list)
{
    (void)list;
    if (!d->undecorated) {
        char b[600];
        undecorate(d->decorated, b, sizeof b);
        char *s = proc_alloc(strlen(b) + 1);
        if (!s) return d->decorated;
        strcpy(s, b);
        char *none = NULL;
        if (!__atomic_compare_exchange_n(&d->undecorated, &none, s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) proc_free(s);
    }
    return d->undecorated;
}
static void WINAPI __std_type_info_destroy_list(void *l) { (void)l; }
static char *WINAPI __unDName(char *o, const char *name, int n, void *al, void *fr, u16 fl)
{
    (void)al; (void)fr; (void)fl;
    char b[600];
    undecorate(name, b, sizeof b);
    int l = (int)strlen(b) + 1;
    if (!o) { o = proc_alloc((size_t)l); n = l; }
    if (!o || n < 1) return NULL;
    fmt_snprintf(o, (size_t)n, "%s", b);
    return o;
}

/* ==== dynamic_cast, typeid (run-time type information) ============================ */
typedef struct { u32 sig, offset, cd_offset; s32 type, hier, self; } obj_locator;
typedef struct { u32 sig, attr, n; s32 bases; } hierarchy;
typedef struct { s32 type; u32 contained; s32 mdisp, pdisp, vdisp; u32 attr; s32 hier; } base_desc;
/* std::bad_cast and std::bad_typeid, thrown from here: tables like the compiler's, relative to portals.dll */
typedef struct { const void *vf; exc_data d; } std_exc;
static const char *WINAPI exc_what(std_exc *e) { return e->d.what ? e->d.what : "Unknown exception"; }
static void *WINAPI exc_dtor(std_exc *e, u32 del) { __std_exception_destroy(&e->d); if (del & 1) proc_free(e); return e; }
static void WINAPI exc_dtor0(std_exc *e) { __std_exception_destroy(&e->d); }
static std_exc *WINAPI exc_copy(std_exc *a, const std_exc *b);
static const void *const exc_vft[2] = { (const void *)exc_dtor, (const void *)exc_what };
static std_exc *WINAPI exc_copy(std_exc *a, const std_exc *b) { a->vf = exc_vft; a->d.what = NULL; a->d.own = 0; __std_exception_copy(&b->d, &a->d); return a; }
static struct eh_static { throw_info ti; s32 arr[3]; catchable ct[2]; struct { const void *vf; char *und; char name[32]; } td[2]; } st_cast, st_typeid;
static void throw_std(struct eh_static *s, const char *cls, const char *msg)
{
    u64 b = ldr_image_of((u64)s);
#define RV(p) ((s32)((u64)(p) - b))
    if (!s->ti.types) {
        strcpy(s->td[0].name, cls); strcpy(s->td[1].name, ".?AVexception@std@@");
        for (int i = 0; i < 2; i++) { s->ct[i] = (catchable){ 0, RV(&s->td[i]), 0, -1, 0, sizeof(std_exc), RV(exc_copy) }; s->arr[1 + i] = RV(&s->ct[i]); }
        s->arr[0] = 2;
        s->ti.unwind = RV(exc_dtor0);
        s->ti.types = RV(s->arr);
    }
    std_exc e = { exc_vft, { (char *)msg, 0 } };
    _CxxThrowException(&e, &s->ti);
}
static const obj_locator *locator(void *obj, u64 *base)
{
    const obj_locator *l = (*(const obj_locator ***)obj)[-1];
    *base = l->sig ? (u64)l - (u32)l->self : ldr_image_of((u64)l);
    return l;
}
static u8 *whole(void *obj, const obj_locator *l) { u8 *p = (u8 *)obj - l->offset; if (l->cd_offset) p -= *(s32 *)((u8 *)obj - l->cd_offset); return p; }
static void *WINAPI __RTCastToVoid(void *obj) { u64 b; return obj ? whole(obj, locator(obj, &b)) : NULL; }
static void *WINAPI __RTtypeid(void *obj)
{
    if (!obj) { throw_std(&st_typeid, ".?AVbad_typeid@std@@", "Attempted a typeid of nullptr pointer!"); return NULL; }
    u64 b;
    const obj_locator *l = locator(obj, &b);
    return (void *)(b + (u32)l->type);
}
static void *WINAPI __RTDynamicCast(void *obj, s32 vfd, const type_desc *src, const type_desc *dst, int is_ref)
{
    if (!obj) return NULL;
    u64 b;
    const obj_locator *l = locator(obj, &b);
    const hierarchy *h = (const hierarchy *)(b + (u32)l->hier);
    const s32 *bases = (const s32 *)(b + (u32)h->bases);
    u8 *top = whole(obj, l), *hit = NULL;
    s64 src_at = (u8 *)obj - vfd - top;                    /* where the source object is inside the complete one */
    int n_hit = 0, src_in_hit = 0, src_public = 0;
#define NAME_EQ(t) ((const type_desc *)(b + (u32)(t)) == cmp || !strcmp(((const type_desc *)(b + (u32)(t)))->name, cmp->name))
#define AT(d) ((d)->mdisp + ((d)->pdisp >= 0 ? (s64)(d)->pdisp + *(s32 *)(*(u64 *)(top + (d)->pdisp) + (u64)(d)->vdisp) : 0))
    for (u32 i = 0; i < h->n; i++) {
        const base_desc *d = (const base_desc *)(b + (u32)bases[i]);
        const type_desc *cmp = src;
        if (NAME_EQ(d->type) && AT(d) == src_at && !(d->attr & 5)) src_public = 1;       /* not a private or protected base of the complete object */
        cmp = dst;
        if (!NAME_EQ(d->type)) continue;
        u8 *at = top + AT(d);
        /* a down cast: the source is a base of this one */
        for (u32 k = 1; k <= d->contained && i + k < h->n; k++) {
            const base_desc *e = (const base_desc *)(b + (u32)bases[i + k]);
            cmp = src;
            if (NAME_EQ(e->type) && AT(e) == src_at && !(e->attr & 1)) { if (!src_in_hit || hit != at) { hit = at; src_in_hit++; } break; }
        }
        if (src_in_hit == 1 && hit == at) continue;
        if (!src_in_hit && !(d->attr & 5)) { if (hit != at) n_hit++; hit = at; }
    }
    if (src_in_hit == 1 || (!src_in_hit && n_hit == 1 && src_public)) return hit;
    if (is_ref) throw_std(&st_cast, ".?AVbad_cast@std@@", "Bad dynamic_cast!");
    return NULL;
}

/* ==== the rest =================================================================== */
static void *purecall_handler;
static void WINAPI _purecall(void)
{
    if (purecall_handler) ((void (WINAPI *)(void))purecall_handler)();
    kprintf("[portals] %s: pure virtual function call\n", cur->name);
    sys_exit_process(3);
}
static void *WINAPI _set_purecall_handler(void *f) { void *o = purecall_handler; purecall_handler = f; return o; }
static void *WINAPI _get_purecall_handler(void) { return purecall_handler; }
static void *WINAPI ret_null(void) { return NULL; }
static void WINAPI __report_gsfailure(u64 cookie) { (void)cookie; sys_exit_process(0xC0000409); }
static void *WINAPI __vcrt_GetModuleHandleW(const wchar *n) { return ((void *(WINAPI *)(const wchar *))find_export(find_dll("kernel32.dll"), "GetModuleHandleW"))(n); }
static u32 WINAPI __vcrt_GetModuleFileNameW(void *m, wchar *b, u32 n) { return ((u32 (WINAPI *)(void *, wchar *, u32))find_export(find_dll("kernel32.dll"), "GetModuleFileNameW"))(m, b, n); }
static void *WINAPI __vcrt_LoadLibraryExW(const wchar *n, void *f, u32 fl) { return ((void *(WINAPI *)(const wchar *, void *, u32))find_export(find_dll("kernel32.dll"), "LoadLibraryExW"))(n, f, fl); }
static int WINAPI __vcrt_InitializeCriticalSectionEx(void *c, u32 s, u32 f) { return ((int (WINAPI *)(void *, u32, u32))find_export(find_dll("kernel32.dll"), "InitializeCriticalSectionEx"))(c, s, f); }

#define E(f) { #f, (void *)f }
static const export_t vcruntime_exports[] = {
    E(_CxxThrowException), E(__CxxFrameHandler3), { "__CxxFrameHandler", (void *)__CxxFrameHandler3 }, { "__CxxFrameHandler2", (void *)__CxxFrameHandler3 },
    E(__current_exception), E(__current_exception_context), E(__processing_throw), E(__uncaught_exceptions), E(__uncaught_exception), E(_set_se_translator),
    E(__AdjustPointer), E(__DestructExceptionObject), E(_is_exception_typeof), E(__std_exception_copy), E(__std_exception_destroy),
    E(__std_type_info_compare), E(__std_type_info_hash), E(__std_type_info_name), E(__std_type_info_destroy_list), E(__unDName), E(__RTCastToVoid),
    E(__RTtypeid), E(__RTDynamicCast), { "__std_terminate", (void *)cxx_terminate }, E(_purecall), E(_set_purecall_handler), E(_get_purecall_handler),
    { "__GetPlatformExceptionInfo", (void *)ret_null }, { "_SetWinRTOutOfMemoryExceptionCallback", (void *)ret_null }, E(__report_gsfailure),
    { "_get_unexpected", (void *)ret_null }, { "__telemetry_main_invoke_trigger", (void *)ret_null }, { "__telemetry_main_return_trigger", (void *)ret_null },
    E(__vcrt_GetModuleHandleW), E(__vcrt_GetModuleFileNameW), E(__vcrt_LoadLibraryExW), E(__vcrt_InitializeCriticalSectionEx),
    { NULL, NULL }
};
static const export_t vcruntime1_exports[] = { E(__CxxFrameHandler4), { NULL, NULL } };
USER_DLL(vcruntime140, "vcruntime140.dll", vcruntime_exports);
USER_DLL(vcruntime140_1, "vcruntime140_1.dll", vcruntime1_exports);
